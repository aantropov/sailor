#include "RHI/Cubemap.h"
#include "Platform/Web/Package.h"
#include "AssetRegistry/Shader/ShaderCompiler.h"
#include "Platform/Web/Assets.h"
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

void Package::LoadMaterial(const Json& entry, const Json& catalog)
{
	auto& driver = Renderer::GetDriver();
	const auto shader = ShaderCompiler::Source::Get().GetProgram(StringHash::Runtime(Text(entry, "program")));
	const RenderState state(entry.at("depthTest"), entry.at("depthWrite"), 0, entry.at("depth"),
		magic_enum::enum_cast<ECullMode>(Text(entry, "cull")).value(),
		magic_enum::enum_cast<EBlendMode>(Text(entry, "blend")).value(),
		EFillMode::Fill, size_t(HashString(Text(entry, "queue"))));
	auto description = entry.at("skinned").get<bool>() ? driver->GetOrAddVertexDescription<VertexP3N3T3B3UV2C4I4W4>() :
		driver->GetOrAddVertexDescription<VertexP3N3T3B3UV2C4>();
	Material material;
	material.rhi = driver->CreateMaterial(description, EPrimitiveTopology::TriangleList, state, shader);
	auto bindings = material.rhi->GetBindings();
	const auto layout = bindings->GetLayoutBindings();
	const auto& uniforms = entry.at("uniforms");
	const auto& textures = entry.at("textures");
	material.hasBaseColor = textures.contains("baseColorSampler");
	for (const auto& field : layout)
	{
		if (field.m_type == EShaderBindingType::CombinedImageSampler)
		{
			auto texture = driver->GetDefaultTexture();
			auto found = textures.find(field.m_name.ToString());
			if (found != textures.end())
			{
				if (found->at("target").get<bool>())
				{
					const FileId id(Text(*found, "fileId"));
					auto target = App::GetSubmodule<AssetRegistry>()->LoadAssetFromFile<Texture>(id);
					if (!target || !target->GetRHI())
					{
						throw std::runtime_error("Missing render texture " + id.ToString());
					}
					texture = target->GetRHI();
					material.targets.Add(std::move(target));
				}
				else
				{
					const auto id = RegisterImage(*found, catalog, false);
					material.images.Add(id);
					m_images[id].users.Add({ bindings, field.m_name });
				}
			}
			driver->AddSamplerToShaderBindings(bindings, field.m_name, texture, field.m_binding);
		}
		else if (field.m_type == EShaderBindingType::StorageBuffer || field.m_type == EShaderBindingType::UniformBuffer)
		{
			TVector<uint8_t> bytes;
			bytes.Resize(field.m_paddedSize);
			memset(bytes.GetData(), 0, bytes.Num());
			for (const auto& member : field.m_members)
			{
				if (member.m_type == EShaderBindingMemberType::Int && textures.contains(member.m_name.ToString()))
				{
					// Material-local texture slots still use zero as "no texture" in GLSL.
					const uint32_t present = 1;
					memcpy(bytes.GetData() + member.m_absoluteOffset, &present, sizeof(present));
					continue;
				}
				const auto value = uniforms.find(member.m_name.ToString());
				if (value == uniforms.end())
				{
					continue;
				}
				for (size_t i = 0; i < value->size() && i < member.m_size / 4; ++i)
				{
					const auto number = value->at(i).get<float>();
					const auto word = member.m_type == EShaderBindingMemberType::Int ?
						uint32_t(number) : std::bit_cast<uint32_t>(number);
					memcpy(bytes.GetData() + member.m_absoluteOffset + i * 4, &word, 4);
					if (member.m_name == "baseColorFactor"_h && i < 4)
					{
						material.color[i] = number;
					}
					if (member.m_name == "alphaCutoff"_h)
					{
						material.cutoff = number;
					}
				}
			}
			driver->AddBufferToShaderBindings(bindings, field.m_name, bytes.Num(), field.m_binding, field.m_type);
			driver->UpdateShaderBinding_Immediate(bindings, field.m_name, bytes.GetData(), bytes.Num());
		}
	}
	bindings->RecalculateCompatibility();
	if (const auto& id = Text(entry, "fileId"); !id.empty())
	{
		AssetRegistry::Source::Get().RegisterMaterial(FileId(id), material.rhi);
	}
	m_materials.Add(std::move(material));
}

void Package::Upload(Model& model, const uint8_t* bytes, size_t size, const TerrainMesh* terrain)
{
	auto& driver = Renderer::GetDriver();
	RHISceneViewProxy proxy;
	auto shadow = TSharedPtr<RHIShadowCasterProxy>::Make();
	proxy.m_lodPolicy.m_bEnabled = true;
	model.bounds = {};
	for (const auto& draw : model.draws)
	{
		const auto& material = m_materials[draw.material];
		const bool skinned = draw.indices != draw.skin;
		if (draw.vertices >= draw.skin || draw.skin > draw.indices || draw.indices >= size ||
			(draw.skin - draw.vertices) % sizeof(Vertex) ||
			(skinned && (draw.indices - draw.skin) != (draw.skin - draw.vertices) / sizeof(Vertex) * sizeof(Skin)))
		{
			throw std::runtime_error("Invalid packaged vertex range.");
		}
		auto vertices = skinned ? UploadVertices<VertexP3N3T3B3UV2C4I4W4>(bytes + draw.vertices, bytes + draw.skin) :
			UploadVertices<VertexP3N3T3B3UV2C4>(bytes + draw.vertices, bytes + draw.skin);
		if (!model.file.empty())
		{
			driver->SetDebugName(vertices, model.file);
		}
		else if (model.revision)
		{
			driver->SetDebugName(vertices, "Landscape"_h);
		}
		const Math::AABB bounds(draw.bounds.m_center, glm::vec3(draw.bounds.m_radius));
		RHIMeshPtr base;
		for (auto range : draw.lods)
		{
			if (range.x > size || !range.y || range.y > (size - range.x) / sizeof(uint32_t))
			{
				throw std::runtime_error("Invalid packaged index range.");
			}
			auto mesh = RHIMeshPtr::Make();
			mesh->m_bounds = bounds;
			mesh->m_vertexBuffer = vertices;
			mesh->m_vertexDescription = skinned ? driver->GetOrAddVertexDescription<VertexP3N3T3B3UV2C4I4W4>() :
				driver->GetOrAddVertexDescription<VertexP3N3T3B3UV2C4>();
			mesh->m_indexCount = range.y;
			mesh->m_firstIndex = mesh->m_vertexOffset = 0;
			if (!base || range != draw.lods[0])
			{
				mesh->m_indexBuffer = driver->CreateBuffer_Immediate(bytes + range.x, range.y * sizeof(uint32_t), IndexBuffer_Bit);
			}
			else
			{
				mesh->m_indexBuffer = base->m_indexBuffer;
			}
			if (base)
			{
				base->m_lods.Add(mesh);
			}
			else
			{
				base = mesh;
			}
		}
		model.bounds.Extend(bounds);
		const auto tag = material.rhi->GetRenderState().GetTag();
		proxy.m_meshes.Add(base);
		proxy.m_meshModelMatrices.Add(glm::mat4(1.0f));
		proxy.m_overrideMaterials.Add(material.rhi);
		proxy.m_renderQueueTags.Add(tag);
		proxy.m_baseColorFactors.Add(material.color);
		proxy.m_alphaCutoffs.Add(material.cutoff);
		const auto sampler = material.hasBaseColor ? 1u : 0u;
		proxy.m_baseColorSamplers.Add(sampler);
		if (tag != size_t("Transparent"_h.GetHash()))
		{
			RHIShadowMeshProxy caster;
			caster.m_mesh = base;
			caster.m_renderQueueTag = tag;
			caster.m_baseColorFactor = material.color;
			caster.m_alphaCutoff = material.cutoff;
			caster.m_baseColorSampler = sampler;
			caster.m_customDepthMaterial = material.rhi;
			caster.m_customDepthShader = material.rhi->GetSourceShader();
			shadow->m_meshes.Add(std::move(caster));
		}
	}
	if (!shadow->m_meshes.IsEmpty())
	{
		proxy.m_shadowCaster = shadow;
	}
	if (terrain)
	{
		model.bounds = terrain->bounds;
		proxy.m_lodPolicy.SetDistanceLods(*terrain->distances, terrain->levels);
	}
	model.topology = TRefPtr<RHISceneProxyResource>::Make(std::move(proxy));
	model.pending = false;
}

void Package::Load(const Json& manifest, const uint8_t* geometry, size_t length, const uint8_t* noise, size_t noiseLength)
{
	m_budget = uint64_t(manifest.at("textureBudgetMiB").get<double>() * 1048576.0);
	m_hysteresis = uint64_t(manifest.at("textureHysteresisMiB").get<double>() * 1048576.0);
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
	const auto& sources = manifest.at("meshes");
	m_sourceCount = sources.size();
	m_models.Resize(m_sourceCount);
	for (const auto& entry : manifest.at("draws"))
	{
		const auto& b = entry.at("bounds");
		Draw draw{ entry.at("material"), entry.at("vertexOffset"), entry.at("skinOffset"), entry.at("indexOffset") };
		draw.bounds = { { b[0], b[1], b[2] }, b[3] };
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
		m_models[entry.at("source").get<size_t>()].draws.Add(std::move(draw));
	}
	for (uint32_t i = 0; i < m_sourceCount; ++i)
	{
		const auto& file = sources[i].at("file");
		if (file.is_null())
		{
			Upload(m_models[i], geometry, length);
			Request(i);
		}
		else
		{
			m_models[i].file = file.get<std::string>();
		}
	}
	for (const auto& pass : manifest.at("particles"))
	{
		m_particles[Text(pass, "renderer")].Add({ StringHash::Runtime(Text(pass, "tag")), pass.at("source"), pass.at("shadow") });
	}
	for (const auto& material : manifest.at("terrainMaterials"))
	{
		for (const auto image : m_materials[material.get<size_t>()].images)
		{
			Fetch(image, m_budget ? m_images[image].levels.Num() - 1 : 0);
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
		if (!node || !model.topology || model.draws.IsEmpty())
		{
			throw std::runtime_error("Missing particle model " + pass.tag.ToString());
		}
		const auto& proxy = model.topology->m_proxy;
		node->SetResources(proxy.m_meshes[0], proxy.m_overrideMaterials[0], m_materials[pass.shadow].rhi);
	}
}

bool Package::Request(uint32_t source)
{
	if (source >= m_models.Num())
	{
		throw std::runtime_error("Unknown packaged mesh.");
	}
	auto& model = m_models[source];
	model.used = m_frame;
	if (!model.topology && !model.pending)
	{
		model.pending = true;
		++m_pending;
		EM_ASM({ Module.requestMesh($0, UTF8ToString($1)); }, source, model.file.c_str());
	}
	bool ready = bool(model.topology);
	for (const auto& draw : model.draws)
	{
		for (const uint32_t id : m_materials[draw.material].images)
		{
			auto& image = m_images[id];
			image.held = m_frame;
			if (!image.texture)
			{
				Fetch(id, m_budget ? image.levels.Num() - 1 : 0);
				ready = false;
			}
		}
	}
	return ready;
}

void Package::MeshReady(uint32_t source, const uint8_t* bytes, size_t size)
{
	Upload(m_models[source], bytes, size);
	--m_pending;
}

void Package::Publish(const Frame& frame)
{
	auto* meshes = frame.world.GetECS<StaticMeshRendererECS>();
	m_models.Resize(m_sourceCount + frame.terrain.Num());
	for (size_t i = 0; i < frame.terrain.Num(); ++i)
	{
		const auto& terrain = frame.terrain[i];
		auto& model = m_models[m_sourceCount + i];
		if (model.topology && model.revision == terrain.revision)
		{
			continue;
		}
		model.revision = terrain.revision;
		Draw draw{ terrain.material, 0, terrain.vertexBytes, terrain.vertexBytes };
		draw.bounds = { terrain.bounds.GetCenter(), glm::length(terrain.bounds.GetExtents()) };
		for (uint32_t level = 0; level < terrain.levels; ++level)
		{
			draw.lods.Add({ terrain.vertexBytes + terrain.first[level] * 4, terrain.counts[level] });
		}
		model.draws.Clear(false);
		model.draws.Add(std::move(draw));
		Upload(model, terrain.bytes, terrain.length, &terrain);
	}

	const auto reflections = frame.world.GetECS<ReflectionsECS>()->GetSpatialSnapshot();
	const auto& cameras = frame.world.GetECS<CameraECS>()->GetActiveCameras();
	auto viewport = App::GetMainWindow()->GetRenderArea();
	const auto extent = App::GetActiveGraphicsSettings().GetRenderExtent({ uint32_t(viewport.x), uint32_t(viewport.y) });
	const float pixels = float(extent.m_height) * std::exp2(-App::GetActiveGraphicsSettings().m_lodBias);
	TVector<Math::Frustum> frustums;
	const auto now = emscripten_get_now();
	const bool sample = m_budget && now >= m_nextSample;
	if (sample)
	{
		for (const auto& camera : cameras)
		{
			frustums.Emplace(camera.GetProjectionMatrix() * camera.GetViewMatrix());
		}
	}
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
		const PackagedModel::Variant* variant = nullptr;
		if (owner && component->GetModel())
		{
			if (const auto* model = dynamic_cast<const PackagedModel*>(component->GetModel().GetRawPtr()))
			{
				variant = model->FindVariant(component->GetMeshIndex(), component->GetMaterials());
			}
		}
		const uint32_t code = variant ? variant->source : terrain < frame.sources.Num() ? frame.sources[terrain] : UINT32_MAX;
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
		record.m_worldBounds = variant && source == variant->source ? variant->bounds : model.bounds;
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

		if (!sample)
		{
			continue;
		}

		// A chunk can contain both a road under the camera and distant walls.
		// Project each draw before clipping to preserve detail on long atlases.
		const auto& world = record.m_worldMatrix;
		float scale = (std::max)({ glm::length(glm::vec3(world[0])), glm::length(glm::vec3(world[1])),
			glm::length(glm::vec3(world[2])) });
		if (record.m_skeletonOffset != UINT32_MAX)
		{
			// Animated vertices can extend beyond bind-pose bounds.
			scale *= 2.0f;
		}
		for (const auto& draw : model.draws)
		{
			const auto& images = m_materials[draw.material].images;
			if (images.IsEmpty())
			{
				continue;
			}
			const Math::Sphere sphere(world * glm::vec4(draw.bounds.m_center, 1.0f), draw.bounds.m_radius * scale);
			for (size_t c = 0; c < cameras.Num(); ++c)
			{
				if (!frustums[c].OverlapsSphere(sphere))
				{
					continue;
				}
				const auto& camera = cameras[c];
				const auto& projection = camera.GetProjectionMatrix();
				const auto clip = projection * (camera.GetViewMatrix() * glm::vec4(sphere.m_center, 1.0f));
				const float edge = pixels * std::abs(projection[1][1]) * sphere.m_radius / (std::max)(clip.w, 0.01f);
				for (uint32_t id : images)
				{
					auto& image = m_images[id];
					image.pixels = (std::max)(image.seen == m_frame ? image.pixels : 0.0f, edge);
					image.seen = m_frame;
				}
			}
		}
	}
	m_active.Resize(count);
	for (auto& model : m_models)
	{
		if (!model.file.empty() && model.used != m_frame)
		{
			model.topology.Clear();
		}
	}
	if (sample)
	{
		Stream(now);
	}
	++m_frame;
}
