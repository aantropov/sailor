#include "RHI/Cubemap.h"
#include "RHI/RenderQueue.h"
#include "Platform/Web/Package.h"
#include "AssetRegistry/Model/ModelLodGeneration.h"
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

void Package::Geometry::SetUploadFailed(bool failed)
{
	state = failed ? MeshState::Failed : MeshState::Unloaded;
	auto model = AssetRegistry::Source::Get().m_entries[fileId].cached.DynamicCast<Sailor::Model>();
	for (auto& mesh : model->GetMeshes())
	{
		mesh->SetUploadFailed(failed);
	}
}

void Package::Geometry::Upload()
{
	auto model = AssetRegistry::Source::Get().m_entries[fileId].cached.DynamicCast<Sailor::Model>();
	const auto* info = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<ModelAssetInfoPtr>(fileId);
	TVector<ModelImporter::MeshContext> meshes;
	if (!model || !info || !ModelImporter::ImportGeometry("/Cache/" + file, info->GetUnitScale(),
		info->ShouldBatchByMaterial(), info->ShouldFlipTexcoordY(), *model, meshes) || meshes.Num() != parts.Num())
	{
		throw std::runtime_error("Invalid model " + file);
	}

	// One GPU allocation per asset. Offsets are local to this upload and never part of the scene.
	static_assert(offsetof(VertexP3N3T3B3UV2C4I4W4, m_boneIds) == sizeof(VertexP3N3T3B3UV2C4));
	const auto levels = info->ShouldGenerateLods() ? (std::min)(8u, info->GetNumGeneratedLods()) : 0u;
	const auto factor = (std::clamp)(info->GetLodReductionFactor(), 0.05f, 0.95f);
	auto& driver = Renderer::GetDriver();
	TVector<uint8_t> bytes;
	for (size_t i = 0; i < meshes.Num(); ++i)
	{
		auto& data = meshes[i];
		const auto& part = parts[i];
		if (!data.HasGeometry() || data.sourceMeshIndex != static_cast<int32_t>(part.meshIndex) || data.materialSlot != part.slot)
		{
			throw std::runtime_error("Mismatched primitive in " + file);
		}
		auto& base = model->GetMeshes()[i];
		base->m_bounds = data.bounds;
		base->m_vertexDescription = part.skinned ? driver->GetOrAddVertexDescription<VertexP3N3T3B3UV2C4I4W4>() :
			driver->GetOrAddVertexDescription<VertexP3N3T3B3UV2C4>();
		const auto stride = base->m_vertexDescription->GetVertexStride();
		const auto vertices = [&](RHIMeshPtr& mesh, const auto& source)
		{
			mesh->m_vertexOffset = (bytes.Num() + stride - 1) / stride;
			size_t offset = mesh->m_vertexOffset * stride;
			bytes.Resize(offset + stride * source.Num());
			for (const auto& vertex : source)
			{
				std::memcpy(bytes.GetData() + offset, &vertex, stride);
				offset += stride;
			}
		};
		vertices(base, data.outVertices);
		const auto append = [&](RHIMeshPtr& mesh, const TVector<uint32_t>& indices)
		{
			mesh->m_firstIndex = bytes.Num() / sizeof(uint32_t);
			mesh->m_indexCount = static_cast<uint32_t>(indices.Num());
			bytes.AddRange(reinterpret_cast<const uint8_t*>(indices.GetData()), sizeof(uint32_t) * indices.Num());
		};
		append(base, data.outIndices);
		auto previous = base;
		const size_t count = data.lods.IsEmpty() ? levels : data.lods.Num();
		for (size_t level = 0; level < count; ++level)
		{
			auto lod = RHIMeshPtr::Make();
			lod->m_vertexOffset = base->m_vertexOffset;
			lod->m_vertexDescription = base->m_vertexDescription;
			lod->m_materialIndex = base->m_materialIndex;
			lod->m_bounds = base->m_bounds;
			if (!data.lods.IsEmpty())
			{
				const auto& authored = data.lods[level];
				lod->m_indexCount = 0;
				if (!authored.m_bHidden)
				{
					vertices(lod, authored.m_vertices);
					append(lod, authored.m_indices);
				}
			}
			else
			{
				const auto indices = ModelLodGeneration::Simplify(data, std::pow(factor, static_cast<float>(level + 1)));
				if (!indices.IsEmpty() && indices.Num() < previous->m_indexCount)
				{
					append(lod, indices);
				}
				else
				{
					lod->m_firstIndex = previous->m_firstIndex;
					lod->m_indexCount = previous->m_indexCount;
				}
			}
			previous = lod;
			base->m_lods.Add(std::move(lod));
		}
		if (info->ShouldKeepCpuBuffers())
		{
			model->GetCpuMeshes().Add({ std::move(data.outVertices), std::move(data.outIndices), data.bounds,
				static_cast<int32_t>(part.slot) });
		}
	}
	const auto storage = driver->CreateBuffer_Immediate(bytes.GetData(), bytes.Num(), VertexBuffer_Bit | IndexBuffer_Bit);
	driver->SetDebugName(storage, file);
	for (auto& mesh : model->GetMeshes())
	{
		mesh->m_vertexBuffer = mesh->m_indexBuffer = storage;
		for (auto& lod : mesh->m_lods)
		{
			lod->m_vertexBuffer = lod->m_indexBuffer = storage;
		}
	}
	model->Flush();
	state = MeshState::Resident;
}

void Package::Bind(Model& model, const TerrainMesh* terrain)
{
	RHISceneViewProxy proxy;
	auto shadow = TSharedPtr<RHIShadowCasterProxy>::Make();
	proxy.m_lodPolicy.m_bEnabled = true;
	const auto add = [&](const RHIMeshPtr& mesh, const glm::mat4& transform, size_t part)
	{
		const auto& material = m_materials[model.materials[part]];
		proxy.m_meshes.Add(mesh);
		proxy.m_meshModelMatrices.Add(transform);
		material.metadata.AppendTo(proxy, material.rhi);
		material.metadata.AppendShadowMesh(*shadow, mesh, transform, material.rhi);
	};
	if (terrain)
	{
		auto& driver = Renderer::GetDriver();
		const auto& chunk = *terrain->chunk;
		auto base = RHIMeshPtr::Make();
		const auto vertices = driver->CreateBuffer_Immediate(chunk.vertices.GetData(),
			chunk.vertices.Num() * sizeof(VertexP3N3T3B3UV2C4), VertexBuffer_Bit);
		const auto indices = driver->CreateBuffer_Immediate(chunk.indices.GetData(),
			chunk.indices.Num() * sizeof(uint32_t), IndexBuffer_Bit);
		driver->SetDebugName(vertices, "Landscape"_h);
		for (size_t level = 0; level < chunk.first.Num(); ++level)
		{
			auto mesh = level ? RHIMeshPtr::Make() : base;
			mesh->m_vertexDescription = driver->GetOrAddVertexDescription<VertexP3N3T3B3UV2C4>();
			mesh->m_vertexBuffer = vertices;
			mesh->m_indexBuffer = indices;
			mesh->m_firstIndex = chunk.first[level];
			mesh->m_indexCount = chunk.counts[level];
			mesh->m_bounds = terrain->bounds;
			mesh->m_materialIndex = 0;
			if (level)
			{
				base->m_lods.Add(std::move(mesh));
			}
		}
		add(base, glm::mat4(1.0f), 0);
		model.bounds = terrain->bounds;
		proxy.m_lodPolicy.SetDistanceLods(*terrain->distances, static_cast<uint32_t>(chunk.first.Num()));
	}
	else
	{
		const auto id = m_geometry[model.geometry].fileId;
		const auto asset = AssetRegistry::Source::Get().m_entries[id].cached.DynamicCast<Sailor::Model>();
		model.bounds = asset->GetBoundsAABB(model.meshIndex);
		if (model.meshIndex == Sailor::Model::AllMeshes)
		{
			for (const auto& instance : asset->GetRenderInstances())
			{
				const auto part = instance.m_renderMeshIndex;
				add(asset->GetMeshes()[part], instance.m_modelMatrix, part);
			}
		}
		else
		{
			for (const auto part : asset->GetSourceMeshes()[model.meshIndex].m_renderMeshIndices)
			{
				add(asset->GetMeshes()[part], glm::mat4(1.0f), part);
			}
		}
	}
	if (!shadow->m_meshes.IsEmpty())
	{
		proxy.m_shadowCaster = shadow;
	}
	model.topology = TRefPtr<RHISceneProxyResource>::Make(std::move(proxy));
}

// Read the layout before any component resolves a FileId. The headless
// validator and the player build the same model objects without a device.
void Package::Prepare(Json manifest)
{
	const auto& meshes = manifest.at("meshes");
	m_geometry.Resize(meshes.size());
	for (uint32_t i = 0; i < meshes.size(); ++i)
	{
		const auto& entry = meshes.at(i);
		auto& geometry = m_geometry[i];
		geometry.fileId = FileId(Text(entry, "fileId"));
		geometry.file = Text(entry, "file");
		if (!geometry.fileId || m_geometryById.ContainsKey(geometry.fileId) || entry.at("parts").empty())
		{
			throw std::runtime_error("Invalid model catalog.");
		}
		m_geometryById.Add(geometry.fileId, i);
		for (const auto& part : entry.at("parts"))
		{
			geometry.parts.Add({ part.at("meshIndex"), part.at("slot"), part.at("skinned") });
		}
	}
	for (const auto& entry : manifest.at("models"))
	{
		Model model{ entry.at("geometry"), entry.at("meshIndex") };
		if (model.geometry >= m_geometry.Num() || entry.at("materials").size() != m_geometry[model.geometry].parts.Num())
		{
			throw std::runtime_error("Invalid model layout.");
		}
		for (const auto& material : entry.at("materials"))
		{
			const auto index = material.get<int32_t>();
			const auto& part = m_geometry[model.geometry].parts[model.materials.Num()];
			const bool selected = model.meshIndex == Sailor::Model::AllMeshes || model.meshIndex == static_cast<int32_t>(part.meshIndex);
			if (selected ? (index < 0 || static_cast<size_t>(index) >= manifest.at("materials").size()) : index != -1)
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

void Package::Load(const uint8_t* noise, size_t noiseLength)
{
	const auto manifest = std::move(m_manifest);
	m_streaming = AssetRegistry::Source::Get().InitializeTextures();
	const auto& catalog = manifest.at("images");
	for (const auto& [key, bindings] : manifest.at("graphSamplers").items())
	{
		auto& samplers = m_samplers[FileId(key)];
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
	for (uint32_t i = 0; i < m_geometry.Num(); ++i)
	{
		const auto& mesh = m_geometry[i];
		if (AssetRegistry::Source::Get().m_entries[mesh.fileId].cached.GetNumRetainedReferences() > 1)
		{
			RequestGeometry(i);
			for (const auto source : mesh.variants)
			{
				Request(source);
			}
		}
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

void Package::BindSamplers(const FileId& id, RHIFrameGraph& graph)
{
	auto& driver = Renderer::GetDriver();
	auto black = driver->CreateCubemap({ 1, 1 }, 1, EFormat::R16G16B16A16_SFLOAT);
	graph.SetSampler("g_envCubemap"_h, black);
	graph.SetSampler("g_sheenEnvCubemap"_h, black);
	graph.SetSampler("g_rawEnvCubemap"_h, black);
	graph.SetSampler("g_irradianceCubemap"_h, black);
	graph.SetSampler("g_brdfSampler"_h, driver->GetDefaultTexture());
	for (const auto& pair : m_samplers[id])
	{
		graph.SetSampler(pair.m_first, m_images[pair.m_second].texture);
	}
	if (m_sky != UINT32_MAX)
	{
		graph.SetSampler("PerlinWorleyCloudsNoiseLow"_h, m_clouds[0]);
		graph.SetSampler("PerlinWorleyCloudsNoiseHigh"_h, m_clouds[1]);
		graph.SetSampler("CloudsMap"_h, m_images[m_sky].texture);
	}
}

uint32_t Package::FindModel(FileId id, int32_t mesh, const TVector<MaterialPtr>& materials) const
{
	const uint32_t* index = nullptr;
	if (!m_geometryById.Find(id, index))
	{
		return UINT32_MAX;
	}
	uint32_t best = UINT32_MAX;
	size_t bestMatch = 0;
	for (const auto source : m_geometry[*index].variants)
	{
		const auto& overrides = m_models[source].overrides;
		if (m_models[source].meshIndex != mesh)
		{
			if (best == UINT32_MAX && m_models[source].meshIndex == Sailor::Model::AllMeshes && overrides.IsEmpty())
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
	return best;
}

bool Package::RequestGeometry(uint32_t index, bool retry)
{
	auto& mesh = m_geometry[index];
	mesh.used = m_frame;
	// The streamer retries through the model factory. A draw must not retry every frame.
	if (retry && mesh.state == MeshState::Failed)
	{
		mesh.SetUploadFailed(false);
	}
	if (mesh.state == MeshState::Unloaded)
	{
		mesh.state = MeshState::Pending;
		++m_pending;
		EM_ASM({ Module.requestModel($0, UTF8ToString($1)); }, index, mesh.file.c_str());
	}
	return mesh.state == MeshState::Resident;
}

bool Package::Request(uint32_t source)
{
	if (source >= m_models.Num())
	{
		throw std::runtime_error("Unknown packaged mesh.");
	}
	auto& model = m_models[source];
	bool ready = true;
	if (source < m_sourceCount)
	{
		const auto id = m_geometry[model.geometry].fileId;
		if (!AssetRegistry::Source::Get().m_entries[id].cached)
		{
			// Vegetation can be selected directly by the landscape, without a component.
			App::GetSubmodule<AssetRegistry>()->LoadAssetFromFile<Sailor::Model>(id);
		}
		ready = RequestGeometry(model.geometry);
		if (ready && !model.topology)
		{
			Bind(model);
		}
	}
	for (const auto material : model.materials)
	{
		if (material < 0)
		{
			continue;
		}
		for (const uint32_t slot : m_materials[material].metadata.m_textureSamplers)
		{
			ready &= RequestImage(slot);
		}
	}
	return ready;
}

void Package::ModelReady(uint32_t index, bool loaded)
{
	if (index >= m_geometry.Num() || m_geometry[index].state != MeshState::Pending)
	{
		throw std::runtime_error("Unexpected model upload.");
	}
	auto& mesh = m_geometry[index];
	--m_pending;
	if (!loaded)
	{
		mesh.SetUploadFailed(true);
		return;
	}
	mesh.Upload();
}

void Package::ReleaseGeometry(FileId id)
{
	const uint32_t* index = nullptr;
	if (!m_geometryById.Find(id, index))
	{
		return;
	}
	auto& mesh = m_geometry[*index];
	if (mesh.state == MeshState::Pending)
	{
		EM_ASM({ Module.cancelModel($0); }, *index);
		--m_pending;
	}
	else if (mesh.state == MeshState::Resident)
	{
		EM_ASM({ Module.releaseModel(UTF8ToString($0)); }, mesh.file.c_str());
	}
	for (auto source : mesh.variants)
	{
		m_models[source].topology.Clear();
	}
	mesh.state = MeshState::Unloaded;
}

void Package::Publish(const Frame& frame)
{
	auto* meshes = frame.world.GetECS<StaticMeshRendererECS>();
	m_models.Resize(m_sourceCount + frame.terrain.Num());
	for (size_t i = 0; i < frame.terrain.Num(); ++i)
	{
		const auto& terrain = frame.terrain[i];
		const auto& chunk = *terrain.chunk;
		auto& model = m_models[m_sourceCount + i];
		if (model.topology && model.revision == chunk.revision)
		{
			continue;
		}
		model.revision = chunk.revision;
		model.materials.Clear(false);
		model.materials.Add(static_cast<int32_t>(terrain.material));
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
				live = { identity, source, {}, component ? component->GetModel() : ModelPtr{} };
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
		record.m_worldBounds = model.bounds;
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
	for (const auto& mesh : m_geometry)
	{
		if (mesh.state == MeshState::Unloaded || mesh.used == m_frame)
		{
			continue;
		}
		const auto& cached = AssetRegistry::Source::Get().m_entries[mesh.fileId].cached;
		if (cached.GetNumRetainedReferences() == 1)
		{
			App::GetSubmodule<ModelImporter>()->UnloadAsset(mesh.fileId);
		}
	}
	++m_frame;
}
