#include "RHI/Cubemap.h"
#include "RHI/RenderQueue.h"
#include "Platform/Web/Package.h"
#include "AssetRegistry/Shader/ShaderCompiler.h"
#include "Platform/Web/Assets.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Material/MaterialUniforms.h"
#include "ECS/StaticMeshRendererECS.h"
#include "ECS/AnimationECS.h"
#include "ECS/TransformECS.h"
#include "Components/AnimatorComponent.h"
#include "ECS/ReflectionsECS.h"
#include "Engine/GameObject.h"
#include "FrameGraph/ParticlesNode.h"
#include "GraphicsDriver/WebGPU/WebGPUGraphicsDriver.h"
#include "RHI/Renderer.h"
#include "RHI/RenderTarget.h"
#include <bit>
#include <emscripten.h>

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::Web;

namespace
{
	struct Vertex
	{
		glm::vec3 position, normal;
		glm::vec2 uv;
		glm::vec4 color;
		glm::vec3 tangent, bitangent;
	};
	struct Skin
	{
		glm::u16vec4 ids;
		glm::vec4 weights;
	};
	static_assert(sizeof(Vertex) == 72 && sizeof(Skin) == 24);

	template<typename T>
	RHIBufferPtr UploadVertices(const uint8_t* vertices, const uint8_t* skin)
	{
		const size_t count = (skin - vertices) / sizeof(Vertex);
		TVector<T> packed;
		packed.Resize(count);
		for (size_t i = 0; i < count; ++i)
		{
			const auto& v = reinterpret_cast<const Vertex*>(vertices)[i];
			auto& p = packed[i];
			p.m_position = v.position;
			p.m_normal = v.normal;
			p.m_texcoord = v.uv;
			p.m_color = v.color;
			p.m_tangent = v.tangent;
			p.m_bitangent = v.bitangent;
			if constexpr (std::is_same_v<T, VertexP3N3T3B3UV2C4I4W4>)
			{
				const auto& bones = reinterpret_cast<const Skin*>(skin)[i];
				p.m_boneIds = bones.ids;
				p.m_boneWeights = bones.weights;
			}
		}
		return Renderer::GetDriver()->CreateBuffer_Immediate(packed.GetData(), count * sizeof(T), VertexBuffer_Bit);
	}

	const std::string& Text(const Json& object, const char* key)
	{
		return object.at(key).get_ref<const std::string&>();
	}
}

void Package::BindSampler(Material& material, const ShaderLayoutBinding& field, uint32_t slot, TexturePtr target)
{
	auto bindings = material.rhi->GetBindings();
	auto& driver = Renderer::GetDriver();
	auto texture = driver->GetDefaultTexture();
	if (slot && slot <= m_images.Num() && !m_images[slot - 1].levels.IsEmpty())
	{
		auto& image = m_images[slot - 1];
		if (image.texture)
		{
			texture = image.texture;
		}
		image.users.Add({ bindings, field.m_name });
		material.metadata.m_textureSamplers.Add(slot);
	}
	else if (target)
	{
		texture = target->GetRHI();
		material.targets.Add(std::move(target));
	}
	if (field.m_name == "baseColorSampler"_h || field.m_name == "albedoSampler"_h)
	{
		material.metadata.m_baseColorSampler = slot;
	}
	driver->AddSamplerToShaderBindings(bindings, field.m_name, texture, field.m_binding);
}

void Package::LoadMaterial(const Json& entry, const Json& catalog)
{
	auto& driver = Renderer::GetDriver();
	const auto shader = ShaderCompiler::Source::Get().GetProgram(StringHash::Runtime(Text(entry, "program")));
	const auto& id = Text(entry, "fileId");
	const auto source = id.empty() ? TSharedPtr<MaterialAsset>{} :
		App::GetSubmodule<MaterialImporter>()->LoadMaterialAsset(FileId(id));
	if (!id.empty() && !source)
	{
		throw std::runtime_error("Missing material " + id);
	}
	const auto state = source ? source->GetRenderState() : RenderState(true, true, 0, false,
		ECullMode::Back, EBlendMode::None, EFillMode::Fill, RenderQueue::Opaque);
	auto description = entry.at("skinned").get<bool>() ? driver->GetOrAddVertexDescription<VertexP3N3T3B3UV2C4I4W4>() :
		driver->GetOrAddVertexDescription<VertexP3N3T3B3UV2C4>();
	Material material;
	material.rhi = driver->CreateMaterial(description, EPrimitiveTopology::TriangleList, state, shader);
	auto bindings = material.rhi->GetBindings();
	const auto layout = bindings->GetLayoutBindings();
	const auto defaults = App::GetSubmodule<ShaderCompiler>()->LoadShaderAsset(shader->GetFileId());
	auto& metadata = material.metadata;
	metadata.m_renderQueueTag = state.GetTag();
	metadata.m_shader = shader;
	// WebGPU resolves the shadow permutation through its source material.
	metadata.m_bRequiresCustomDepthShader = true;
	MaterialUniforms uniforms(bindings);
	auto apply = [&](const auto& values)
	{
		for (const auto& value : values)
		{
			const auto name = StringHash::Runtime(value.m_first);
			uniforms.Set(name, *value.m_second);
			if (name == "material.baseColorFactor"_h || name == "material.albedo"_h)
			{
				metadata.m_baseColorFactor = glm::vec4(*value.m_second);
			}
			if (name == "material.alphaCutoff"_h)
			{
				metadata.m_alphaCutoff = glm::vec4(*value.m_second).x;
			}
		}
	};
	const auto& textures = entry.at("textures");
	// The importer also loads samplers referenced by a material but optimized
	// out of this program. They need a slot before a chunk can become ready.
	for (const auto& texture : textures)
	{
		if (!texture.at("target").get<bool>())
		{
			RegisterImage(texture, catalog, false);
		}
	}
	auto* importer = App::GetSubmodule<TextureImporter>();
	for (const auto& field : layout)
	{
		if (field.m_type == EShaderBindingType::CombinedImageSampler)
		{
			TexturePtr target;
			uint32_t slot = 0;
			if (auto found = textures.find(field.m_name.ToString()); found != textures.end())
			{
				const FileId uid(Text(*found, "fileId"));
				if (found->at("target").get<bool>())
				{
					target = App::GetSubmodule<AssetRegistry>()->LoadAssetFromFile<Texture>(uid);
					if (!target || !target->GetRHI())
					{
						throw std::runtime_error("Missing render texture " + uid.ToString());
					}
				}
				slot = static_cast<uint32_t>(importer->GetTextureIndex(uid));
			}
			BindSampler(material, field, slot, std::move(target));
		}
		else if (field.m_type == EShaderBindingType::StorageBuffer || field.m_type == EShaderBindingType::UniformBuffer)
		{
			driver->AddBufferToShaderBindings(bindings, field.m_name, field.m_paddedSize, field.m_binding, field.m_type);
		}
	}
	apply(defaults->GetDefaultUniformsFloat());
	apply(defaults->GetDefaultUniformsVec4());
	if (source)
	{
		apply(source->GetUniformsFloat());
		apply(source->GetUniformsVec4());
	}
	for (const auto& [name, image] : textures.items())
	{
		const auto slot = importer->GetTextureIndex(FileId(Text(image, "fileId")));
		uniforms.SetSampler(StringHash::Runtime(name), static_cast<uint32_t>(slot));
	}
	uniforms.Upload();
	bindings->RecalculateCompatibility();
	const auto index = static_cast<uint32_t>(m_materials.Num());
	m_materials.Add(std::move(material));
	if (!id.empty())
	{
		const FileId uid(id);
		m_materialsById[uid].Add(index);
		if (auto loaded = App::GetSubmodule<MaterialImporter>()->GetLoadedMaterial(uid))
		{
			loaded->UpdateRHIResource();
		}
	}
}

void Package::RefreshMaterial(uint32_t index, const Sailor::Material& source)
{
	auto& material = m_materials[index];
	auto& metadata = material.metadata;
	const auto& next = source.GetRenderMetadata();
	if (material.revision == source.GetRenderMetadataRevision() && metadata.m_baseColorFactor == next.m_baseColorFactor)
	{
		return;
	}
	material.revision = source.GetRenderMetadataRevision();
	const auto oldBaseColor = metadata.m_baseColorSampler;
	auto previous = std::move(metadata.m_textureSamplers);
	auto bindings = material.rhi->GetBindings();
	for (const auto slot : previous)
	{
		m_images[slot - 1].users.RemoveAll([&](const auto& user) { return user.m_first == bindings; });
	}
	material.targets.Clear(false);
	auto* importer = App::GetSubmodule<TextureImporter>();
	const auto layout = bindings->GetLayoutBindings();
	for (const auto& field : layout)
	{
		if (field.m_type == EShaderBindingType::CombinedImageSampler)
		{
			const TexturePtr* sampler = nullptr;
			const bool found = source.GetSamplers().Find(field.m_name, sampler) && *sampler;
			const auto slot = found ? static_cast<uint32_t>(importer->GetTextureIndex((*sampler)->GetFileId())) : 0u;
			BindSampler(material, field, slot, found ? *sampler : TexturePtr{});
		}
	}
	if (metadata.m_baseColorFactor == next.m_baseColorFactor && metadata.m_alphaCutoff == next.m_alphaCutoff &&
		metadata.m_baseColorSampler == oldBaseColor && metadata.m_textureSamplers == previous)
	{
		return;
	}
	metadata.m_baseColorFactor = next.m_baseColorFactor;
	metadata.m_alphaCutoff = next.m_alphaCutoff;
	for (auto& model : m_models)
	{
		if (model.materials.Contains(index))
		{
			model.topology.Clear();
		}
	}
	for (auto& item : m_active)
	{
		if (item.source < m_models.Num() && !m_models[item.source].topology)
		{
			item.overrideLods.Clear();
		}
	}
}

RHIMeshPtr& Package::Draw::GetMesh()
{
	if (!mesh)
	{
		mesh = RHIMeshPtr::Make();
		mesh->m_bounds = bounds;
		mesh->m_materialIndex = slot;
	}
	return mesh;
}

void Package::Upload(Geometry& geometry, const uint8_t* bytes, size_t size)
{
	auto& driver = Renderer::GetDriver();
	for (auto& draw : geometry.draws)
	{
		const bool skinned = draw.indices != draw.skin;
		if (draw.vertices >= draw.skin || draw.skin > draw.indices || draw.indices >= size ||
			(draw.skin - draw.vertices) % sizeof(Vertex) ||
			(skinned && (draw.indices - draw.skin) != (draw.skin - draw.vertices) / sizeof(Vertex) * sizeof(Skin)))
		{
			throw std::runtime_error("Invalid packaged vertex range.");
		}
		auto vertices = skinned ? UploadVertices<VertexP3N3T3B3UV2C4I4W4>(bytes + draw.vertices, bytes + draw.skin) :
			UploadVertices<VertexP3N3T3B3UV2C4>(bytes + draw.vertices, bytes + draw.skin);
		if (!geometry.file.empty())
		{
			driver->SetDebugName(vertices, geometry.file);
		}
		else if (geometry.revision)
		{
			driver->SetDebugName(vertices, "Landscape"_h);
		}
		auto& base = draw.GetMesh();
		for (size_t i = 0; i < draw.lods.Num(); ++i)
		{
			const auto range = draw.lods[i];
			if (range.x > size || !range.y || range.y > (size - range.x) / sizeof(uint32_t))
			{
				throw std::runtime_error("Invalid packaged index range.");
			}
			auto mesh = i == 0 ? base : RHIMeshPtr::Make();
			mesh->m_bounds = draw.bounds;
			mesh->m_materialIndex = draw.slot;
			mesh->m_vertexBuffer = vertices;
			mesh->m_vertexDescription = skinned ? driver->GetOrAddVertexDescription<VertexP3N3T3B3UV2C4I4W4>() :
				driver->GetOrAddVertexDescription<VertexP3N3T3B3UV2C4>();
			mesh->m_indexCount = range.y;
			mesh->m_firstIndex = mesh->m_vertexOffset = 0;
			if (i == 0 || range != draw.lods[0])
			{
				mesh->m_indexBuffer = driver->CreateBuffer_Immediate(bytes + range.x, range.y * sizeof(uint32_t), IndexBuffer_Bit);
			}
			else
			{
				mesh->m_indexBuffer = base->m_indexBuffer;
			}
			if (i)
			{
				base->m_lods.Add(mesh);
			}
		}
	}
	geometry.pending = false;
	geometry.resident = true;
}

void Package::Bind(Model& model, const TerrainMesh* terrain)
{
	RHISceneViewProxy proxy;
	auto shadow = TSharedPtr<RHIShadowCasterProxy>::Make();
	proxy.m_lodPolicy.m_bEnabled = true;
	const auto& draws = m_geometry[model.geometry].draws;
	for (size_t i = 0; i < draws.Num(); ++i)
	{
		const auto& base = draws[i].mesh;
		const auto& material = m_materials[model.materials[i]];
		const glm::mat4 transform(1.0f);
		proxy.m_meshes.Add(base);
		proxy.m_meshModelMatrices.Add(transform);
		material.metadata.AppendTo(proxy, material.rhi);
		material.metadata.AppendShadowMesh(*shadow, base, transform, material.rhi);
	}
	if (!shadow->m_meshes.IsEmpty())
	{
		proxy.m_shadowCaster = shadow;
	}
	if (terrain)
	{
		proxy.m_lodPolicy.SetDistanceLods(*terrain->distances, terrain->levels);
	}
	model.topology = TRefPtr<RHISceneProxyResource>::Make(std::move(proxy));
}

// Read the layout before any component resolves a FileId. The headless
// validator and the player build the same model objects without a device.
void Package::Prepare(Json manifest)
{
	const auto& meshes = manifest.at("meshes");
	m_geometryCount = meshes.size();
	m_geometry.Resize(m_geometryCount);
	for (uint32_t i = 0; i < m_geometryCount; ++i)
	{
		const auto& entry = meshes.at(i);
		auto& geometry = m_geometry[i];
		geometry.fileId = FileId(Text(entry, "fileId"));
		geometry.meshIndex = entry.at("meshIndex");
		if (!entry.at("file").is_null())
		{
			geometry.file = Text(entry, "file");
		}
		auto& indices = m_geometryById[geometry.fileId];
		indices.Add(i);
		if (geometry.meshIndex == Sailor::Model::AllMeshes)
		{
			std::swap(indices[0], indices[indices.Num() - 1]);
		}
	}
	for (const auto& entry : manifest.at("draws"))
	{
		const auto& b = entry.at("bounds");
		const auto index = entry.at("source").get<uint32_t>();
		Draw draw{ entry.at("slot"), entry.at("meshIndex"), entry.at("vertexOffset"), entry.at("skinOffset"), entry.at("indexOffset") };
		draw.bounds = Math::AABB({ b.at(0), b.at(1), b.at(2) }, { b.at(3), b.at(4), b.at(5) });
		if (index >= m_geometryCount || !draw.bounds.IsValid() || draw.meshIndex == UINT32_MAX)
		{
			throw std::runtime_error("Invalid mesh layout.");
		}
		if (entry.contains("lods"))
		{
			for (const auto& level : entry.at("lods"))
			{
				draw.lods.Add({ level.at("offset"), level.at("count") });
			}
		}
		if (draw.lods.IsEmpty())
		{
			draw.lods.Add({ draw.indices, entry.at("count") });
		}
		m_geometry[index].bounds.Extend(draw.bounds);
		m_geometry[index].draws.Add(std::move(draw));
	}
	for (const auto& entry : manifest.at("models"))
	{
		Model model{ entry.at("geometry") };
		if (model.geometry >= m_geometryCount || entry.at("materials").size() != m_geometry[model.geometry].draws.Num())
		{
			throw std::runtime_error("Invalid model layout.");
		}
		for (const auto& material : entry.at("materials"))
		{
			const auto index = material.get<uint32_t>();
			if (index >= manifest.at("materials").size())
			{
				throw std::runtime_error("Invalid material binding.");
			}
			model.materials.Add(index);
		}
		for (const auto& id : entry.at("overrides"))
		{
			model.overrides.Add(FileId(id.get_ref<const std::string&>()));
		}
		m_geometry[model.geometry].variants.Add(static_cast<uint32_t>(m_models.Num()));
		m_models.Add(std::move(model));
	}
	m_sourceCount = static_cast<uint32_t>(m_models.Num());
	m_manifest = std::move(manifest);
}

void Package::Load(const uint8_t* geometry, size_t length, const uint8_t* noise, size_t noiseLength)
{
	const auto manifest = std::move(m_manifest);
	m_streaming = AssetRegistry::Source::Get().InitializeTextures();
	const auto& catalog = manifest.at("images");
	for (const auto& [key, bindings] : manifest.at("graphSamplers").items())
	{
		auto& samplers = m_samplers[key];
		for (const auto& [name, texture] : bindings.items())
		{
			samplers.Add({ StringHash::Runtime(name), RegisterImage(texture, catalog, true) });
		}
	}
	if (!manifest.at("sky").is_null())
	{
		m_sky = RegisterImage(manifest.at("sky"), catalog, true);
		LoadClouds(noise, noiseLength);
	}
	for (const auto& entry : manifest.at("materials"))
	{
		LoadMaterial(entry, catalog);
	}
	m_files.Clear();
	for (uint32_t i = 0; i < m_geometryCount; ++i)
	{
		auto& mesh = m_geometry[i];
		if (mesh.file.empty())
		{
			Upload(mesh, geometry, length);
			for (auto source : mesh.variants)
			{
				Request(source);
			}
		}
		else if (AssetRegistry::Source::Get().m_entries[mesh.fileId].cached.GetNumRetainedReferences() > 1)
		{
			RequestGeometry(i);
		}
	}
	for (const auto& pass : manifest.at("particles"))
	{
		m_particles[Text(pass, "renderer")].Add({ StringHash::Runtime(Text(pass, "tag")), pass.at("source"), pass.at("shadow") });
	}
	for (const auto& material : manifest.at("terrainMaterials"))
	{
		for (const auto slot : m_materials[material.get<size_t>()].metadata.m_textureSamplers)
		{
			RequestImage(slot);
		}
	}
}

void Package::LoadClouds(const uint8_t* noise, size_t length)
{
	auto& driver = Renderer::GetDriver();
	auto& web = *static_cast<GraphicsDriver::WebGPU::WebGPUGraphicsDriver*>(driver.GetRawPtr());
	for (auto& volume : m_clouds)
	{
		if (!length || !std::has_single_bit(*noise) || *noise < 2)
		{
			throw std::runtime_error("Missing cooked cloud volume.");
		}
		const uint32_t side = *noise++;
		--length;
		volume = driver->CreateTexture(nullptr, 0, glm::ivec3(side), std::bit_width(side) - 1,
			ETextureType::Texture3D, EFormat::R8_UNORM, ETextureFiltration::Linear, ETextureClamping::Repeat);
		wgpu::TexelCopyTextureInfo dst;
		dst.texture = volume->m_webgpu.m_image;
		for (uint32_t n = side; n > 1; n >>= 1)
		{
			const size_t count = n * n * n;
			if (count > length)
			{
				throw std::runtime_error("Truncated cooked cloud volume.");
			}
			wgpu::TexelCopyBufferLayout layout;
			layout.bytesPerRow = layout.rowsPerImage = n;
			const wgpu::Extent3D extent{ n, n, n };
			web.Queue().WriteTexture(&dst, noise, count, &layout, &extent);
			++dst.mipLevel;
			noise += count;
			length -= count;
		}
	}
}

void Package::BuildGraph(RHIFrameGraph& graph, const FrameGraphAsset& asset, const std::string& key)
{
	auto& driver = Renderer::GetDriver();
	auto black = driver->CreateCubemap({ 1, 1 }, 1, EFormat::R16G16B16A16_SFLOAT);
	graph.SetSampler("g_envCubemap"_h, black);
	graph.SetSampler("g_sheenEnvCubemap"_h, black);
	graph.SetSampler("g_rawEnvCubemap"_h, black);
	graph.SetSampler("g_irradianceCubemap"_h, black);
	graph.SetSampler("g_brdfSampler"_h, driver->GetDefaultTexture());
	for (const auto& pair : m_samplers[key])
	{
		graph.SetSampler(pair.m_first, m_images[pair.m_second].texture);
	}
	if (m_sky != UINT32_MAX)
	{
		graph.SetSampler("PerlinWorleyCloudsNoiseLow"_h, m_clouds[0]);
		graph.SetSampler("PerlinWorleyCloudsNoiseHigh"_h, m_clouds[1]);
		graph.SetSampler("CloudsMap"_h, m_images[m_sky].texture);
	}
	if (!graph.Build(asset))
	{
		throw std::runtime_error("Cannot build camera renderer " + key);
	}
	for (const auto& pass : m_particles[key])
	{
		auto node = graph.GetGraphNode(pass.tag).DynamicCast<Framegraph::Experimental::ParticlesNode>();
		const auto& model = m_models[pass.source];
		if (!node || !model.topology || model.materials.IsEmpty())
		{
			throw std::runtime_error("Missing particle model " + pass.tag.ToString());
		}
		const auto& proxy = model.topology->m_proxy;
		node->SetResources(proxy.m_meshes[0], proxy.m_overrideMaterials[0], m_materials[pass.shadow].rhi);
	}
}

uint32_t Package::FindModel(FileId id, int32_t mesh, const TVector<MaterialPtr>& materials) const
{
	const TVector<uint32_t>* indices = nullptr;
	if (!m_geometryById.Find(id, indices))
	{
		return UINT32_MAX;
	}
	uint32_t best = UINT32_MAX;
	size_t bestMatch = 0;
	for (const auto index : *indices)
	{
		const auto& geometry = m_geometry[index];
		for (const auto source : geometry.variants)
		{
			const auto& overrides = m_models[source].overrides;
			if (geometry.meshIndex != mesh)
			{
				if (best == UINT32_MAX && geometry.meshIndex == Sailor::Model::AllMeshes && overrides.IsEmpty())
				{
					best = source;
				}
				continue;
			}
			// A partial override can match several permutations. Prefer the most specific.
			size_t match = 1;
			for (size_t i = 0; i < overrides.Num(); ++i)
			{
				if (!overrides[i])
				{
					continue;
				}
				if (i >= materials.Num() || !materials[i] || materials[i]->GetFileId() != overrides[i])
				{
					match = 0;
					break;
				}
				++match;
			}
			if (match > bestMatch)
			{
				bestMatch = match;
				best = source;
			}
		}
	}
	return best;
}

bool Package::RequestGeometry(uint32_t index)
{
	auto& mesh = m_geometry[index];
	mesh.used = m_frame;
	if (!mesh.resident && !mesh.pending && !mesh.file.empty())
	{
		mesh.pending = true;
		++m_pending;
		EM_ASM({ Module.requestMesh($0, UTF8ToString($1)); }, index, mesh.file.c_str());
	}
	return mesh.resident;
}

bool Package::Request(uint32_t source)
{
	if (source >= m_models.Num())
	{
		throw std::runtime_error("Unknown packaged mesh.");
	}
	auto& model = m_models[source];
	bool ready = RequestGeometry(model.geometry);
	if (ready && !model.topology)
	{
		Bind(model);
	}
	for (const auto material : model.materials)
	{
		for (const uint32_t slot : m_materials[material].metadata.m_textureSamplers)
		{
			ready &= RequestImage(slot);
		}
	}
	return ready;
}

void Package::MeshReady(uint32_t source, const uint8_t* bytes, size_t size)
{
	if (source >= m_geometryCount || !m_geometry[source].pending)
	{
		throw std::runtime_error("Unexpected mesh upload.");
	}
	Upload(m_geometry[source], bytes, size);
	--m_pending;
}

void Package::Publish(const Frame& frame)
{
	auto* meshes = frame.world.GetECS<StaticMeshRendererECS>();
	m_models.Resize(m_sourceCount + frame.terrain.Num());
	m_geometry.Resize(m_geometryCount + frame.terrain.Num());
	for (size_t i = 0; i < frame.terrain.Num(); ++i)
	{
		const auto& terrain = frame.terrain[i];
		auto& model = m_models[m_sourceCount + i];
		model.geometry = m_geometryCount + i;
		auto& mesh = m_geometry[model.geometry];
		if (model.topology && mesh.revision == terrain.revision)
		{
			continue;
		}
		mesh.revision = terrain.revision;
		mesh.bounds = terrain.bounds;
		Draw draw{ 0, 0, 0, terrain.vertexBytes, terrain.vertexBytes };
		draw.bounds = terrain.bounds;
		for (uint32_t level = 0; level < terrain.levels; ++level)
		{
			draw.lods.Add({ terrain.vertexBytes + terrain.first[level] * 4, terrain.counts[level] });
		}
		mesh.draws.Clear(false);
		mesh.draws.Add(std::move(draw));
		model.materials.Clear(false);
		model.materials.Add(terrain.material);
		Upload(mesh, terrain.bytes, terrain.length);
		Bind(model, &terrain);
	}

	const auto reflections = frame.world.GetECS<ReflectionsECS>()->GetSpatialSnapshot();
	// A renderer's slot belongs to the ECS. Scene order and queued media do not
	// define its identity, including when a streaming cell replaces its occupants.
	const auto& components = meshes->GetMeshes();
	const bool animated = !frame.world.GetECS<AnimationECS>()->GetBoneMatrices().IsEmpty();
	const size_t count = components.Num() + frame.sources.Num();
	m_active.Resize((std::max)(m_active.Num(), count));
	for (size_t i = 0; i < m_active.Num(); ++i)
	{
		const size_t terrain = i < components.Num() ? SIZE_MAX : i - components.Num();
		const auto* component = i < components.Num() ? &components[i] : nullptr;
		auto* owner = component && component->GetOwner() ? static_cast<GameObject*>(component->GetOwner().GetRawPtr()) : nullptr;
		const uint32_t code = owner && component->GetModel() ?
			FindModel(component->GetModel()->GetFileId(), component->GetMeshIndex(), component->GetMaterials()) :
			terrain < frame.sources.Num() ? frame.sources[terrain] : UINT32_MAX;
		const auto identity = owner ? owner->GetInstanceId().GetHash() : i;
		auto& live = m_active[i];
		uint32_t source = code & 0x3fffffffu;
		if (code == UINT32_MAX)
		{
			live = {};
			meshes->SetPackagedInstance(i, nullptr);
			continue;
		}
		if (Request(source))
		{
			if (live.identity != identity || live.source != source)
			{
				live = { identity, source, {} };
			}
		}
		else if (live.identity == identity && live.source < m_sourceCount && Request(live.source))
		{
			// Keep the current model and its mip floor until a replacement is drawable.
			source = live.source;
		}
		else
		{
			live = {};
			meshes->SetPackagedInstance(i, nullptr);
			continue;
		}
		const auto& model = m_models[source];
		RHISceneInstanceRecord record;
		record.m_producerKey = identity;
		auto topology = model.topology;
		// Instances sharing the same geometry can have different authoring limits.
		if (component && model.topology->m_bHasLods && component->GetLodPolicy() != model.topology->m_proxy.m_lodPolicy)
		{
			if (!live.overrideLods || live.overrideLods->m_proxy.m_lodPolicy != component->GetLodPolicy())
			{
				auto proxy = model.topology->m_proxy;
				proxy.m_lodPolicy = component->GetLodPolicy();
				live.overrideLods = TRefPtr<RHISceneProxyResource>::Make(std::move(proxy));
			}
			topology = live.overrideLods;
		}
		record.m_topologyRevision = topology->m_geometryRevision;
		record.m_materialRevision = topology->m_mainRevision;
		record.m_shadowRevision = topology->m_shadowRevision;
		record.m_topology = std::move(topology);
		record.m_worldMatrix = owner ? owner->GetTransformComponent().GetCachedWorldMatrix() : frame.transforms[terrain];
		record.m_worldBounds = m_geometry[model.geometry].bounds;
		record.m_worldBounds.Apply(record.m_worldMatrix);
		record.m_reflectionProbeIndex = reflections->FindNearest(record.m_worldBounds.GetCenter());
		record.m_mobility = owner ? owner->GetMobilityType() :
			(code & 0x40000000u) ? EMobilityType::Dynamic : EMobilityType::Static;
		record.m_renderFlags = (code & 0x80000000u) ? 0u : 1u;
		if (animated && owner)
		{
			if (const auto animator = owner->GetComponent<AnimatorComponent>())
			{
				record.m_skeletonOffset = animator->GetSkeletonOffset();
			}
		}
		meshes->SetPackagedInstance(i, &record);
	}
	m_active.Resize(count);
	for (auto& mesh : m_geometry)
	{
		if (mesh.file.empty() || !mesh.resident || mesh.used == m_frame)
		{
			continue;
		}
		// A game may keep a model even when it has no visible renderer. Collect
		// the cache handle before detaching the shared buffers from the package.
		const auto& cached = AssetRegistry::Source::Get().m_entries[mesh.fileId].cached;
		if (cached)
		{
			if (cached.GetNumRetainedReferences() == 1)
			{
				App::GetSubmodule<ModelImporter>()->UnloadAsset(mesh.fileId);
			}
			continue;
		}
		for (auto source : mesh.variants)
		{
			m_models[source].topology.Clear();
		}
		for (auto& draw : mesh.draws)
		{
			draw.mesh.Clear();
		}
		mesh.resident = false;
	}
	++m_frame;
}
