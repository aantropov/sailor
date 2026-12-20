#include "RHI/Cubemap.h"
#include "RHI/RenderQueue.h"
#include "Platform/Web/Package.h"
#include "AssetRegistry/Model/ModelLodGeneration.h"
#include "AssetRegistry/FrameGraph/FrameGraphImporter.h"
#include "AssetRegistry/Shader/ShaderCompiler.h"
#include "Platform/Web/Assets.h"
#include "AssetRegistry/Material/MaterialImporter.h"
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
		image.users.Add({ material.rhi, field.m_name });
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
		m_images[slot - 1].users.RemoveAll([&](const auto& user) { return user.m_first == material.rhi; });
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
		info->ShouldBatchByMaterial(), info->ShouldFlipTexcoordY(), *model, meshes) || meshes.Num() != model->GetMeshes().Num())
	{
		throw std::runtime_error("Invalid model " + file);
	}

	skinned.Clear();
	// One GPU allocation per asset. Offsets are local to this upload and never part of the scene.
	static_assert(offsetof(VertexP3N3T3B3UV2C4I4W4, m_boneIds) == sizeof(VertexP3N3T3B3UV2C4));
	const auto levels = info->ShouldGenerateLods() ? (std::min)(8u, info->GetNumGeneratedLods()) : 0u;
	const auto factor = (std::clamp)(info->GetLodReductionFactor(), 0.05f, 0.95f);
	auto& driver = Renderer::GetDriver();
	TVector<uint8_t> bytes;
	for (size_t i = 0; i < meshes.Num(); ++i)
	{
		auto& data = meshes[i];
		auto& base = model->GetMeshes()[i];
		if (!data.HasGeometry() || data.materialSlot != base->m_materialIndex)
		{
			throw std::runtime_error("Mismatched primitive in " + file);
		}
		skinned.Add(data.skinned);
		base->m_bounds = data.bounds;
		base->m_vertexDescription = data.skinned ? driver->GetOrAddVertexDescription<VertexP3N3T3B3UV2C4I4W4>() :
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
				static_cast<int32_t>(data.materialSlot) });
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
		if (model.materials[part] < 0)
		{
			throw std::runtime_error("Missing material for " + m_geometry[model.geometry].file);
		}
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
		// Resolve slots from the imported GLB and current component overrides.
		const auto& defaults = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<ModelAssetInfoPtr>(id)->GetDefaultMaterials();
		model.materials.Clear();
		for (size_t i = 0; i < asset->GetMeshes().Num(); ++i)
		{
			const size_t slot = asset->GetMeshes()[i]->m_materialIndex;
			const auto uid = slot < model.overrides.Num() && model.overrides[slot] ? model.overrides[slot] :
				slot < defaults.Num() ? defaults[slot] : FileId{};
			int32_t material = -1;
			const TVector<uint32_t>* candidates = nullptr;
			if (m_materialsById.Find(uid, candidates))
			{
				for (auto candidate : *candidates)
				{
					if (m_materialSources[candidate].skinned == m_geometry[model.geometry].skinned[i])
					{
						material = static_cast<int32_t>(candidate);
						break;
					}
				}
			}
			model.materials.Add(material);
		}
		if (model.meshIndex != Sailor::Model::AllMeshes && !asset->IsSourceMeshIndexValid(model.meshIndex))
		{
			throw std::runtime_error("Invalid mesh selection for " + id.ToString());
		}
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

void Package::Prepare()
{
	for (const auto& pair : AssetRegistry::Source::Get().m_entries)
	{
		const auto& data = pair.m_second->data;
		const auto type = data["type"].Scalar();
		if (type == "model")
		{
			m_geometryById[pair.m_first] = static_cast<uint32_t>(m_geometry.Num());
			m_geometry.Add(Geometry{ pair.m_first, data["file"].as<std::string>() });
		}
		else if (type == "material")
		{
			for (const bool skinned : { false, true })
			{
				if (const auto program = data[skinned ? "skinnedProgram" : "program"])
				{
					m_materialSources.Add({ pair.m_first, StringHash::Runtime(program.Scalar()), skinned, {} });
				}
			}
		}
	}
}

uint32_t Package::TerrainMaterial(FileId id, const TVector<FileId>& layers)
{
	const auto program = id ? AssetRegistry::Source::Get().m_entries[id].data["terrainProgram"].as<std::string>() : "landscape";
	const auto index = static_cast<uint32_t>(m_materialSources.Num());
	m_materialSources.Add({ id, StringHash::Runtime(program), false, layers });
	return index;
}

void Package::Load(const uint8_t* noise, size_t noiseLength)
{
	auto& source = AssetRegistry::Source::Get();
	auto* registry = App::GetSubmodule<AssetRegistry>();
	m_streaming = source.InitializeTextures();
	for (const auto& pair : source.m_entries)
	{
		if (pair.m_second->data["type"].Scalar() != "renderer")
		{
			continue;
		}
		const Settings::GraphicsExtent extent{ 1280, 720 };
		const auto graph = App::GetSubmodule<FrameGraphImporter>()->LoadFrameGraphAsset(pair.m_first, &extent);
		auto& samplers = m_samplers[pair.m_first];
		bool dither = false;
		for (const auto& entry : graph->m_samplers)
		{
			const auto& sampler = *entry.m_second;
			const auto uid = sampler.m_fileId ? sampler.m_fileId : registry->GetOrLoadFile(sampler.m_path);
			const bool pattern = sampler.m_name == "g_ditherPatternSampler";
			samplers.Add({ StringHash::Runtime(sampler.m_name), RegisterImage(uid, true, pattern) });
			dither |= pattern;
		}
		if (!dither && ShaderCompiler::Source::Get().m_programs.ContainsKey("skyDither"_h))
		{
			samplers.Add({ "g_ditherPatternSampler"_h, RegisterImage(registry->GetOrLoadFile("Textures/DitherPattern.png"), true, true) });
		}
	}
	if (noiseLength)
	{
		m_sky = RegisterImage(registry->GetOrLoadFile("Textures/CloudsMap.png"), true);
		LoadClouds(noise, noiseLength);
	}
	source.LoadMaterials();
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
	for (size_t i = 0; i < m_materialSources.Num(); ++i)
	{
		if (!m_materialSources[i].layers.IsEmpty())
		{
			for (const auto slot : m_materials[i].metadata.m_textureSamplers)
			{
				RequestImage(slot);
			}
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

uint32_t Package::VegetationModel(FileId id, int32_t mesh, FileId material)
{
	if (!id)
	{
		return UINT32_MAX;
	}
	TVector<MaterialPtr> materials;
	if (material)
	{
		auto* registry = App::GetSubmodule<AssetRegistry>();
		const auto& defaults = registry->GetAssetInfoPtr<ModelAssetInfoPtr>(id)->GetDefaultMaterials();
		auto value = registry->LoadAssetFromFile<Sailor::Material>(material);
		for (size_t i = 0; i < (std::max)(size_t{ 1 }, defaults.Num()); ++i)
		{
			materials.Add(value);
		}
	}
	return FindModel(id, mesh, materials);
}

uint32_t Package::FindModel(FileId id, int32_t mesh, const TVector<MaterialPtr>& materials)
{
	const uint32_t* index = nullptr;
	if (!m_geometryById.Find(id, index))
	{
		return UINT32_MAX;
	}
	auto& variants = m_geometry[*index].variants;
	for (const auto source : variants)
	{
		const auto& variant = m_models[source];
		if (variant.meshIndex == mesh && variant.overrides.Num() == materials.Num() &&
			std::equal(variant.overrides.begin(), variant.overrides.end(), materials.begin(),
				[](FileId uid, const MaterialPtr& m) { return uid == (m ? m->GetFileId() : FileId{}); }))
		{
			return source;
		}
	}
	Model model{ *index, mesh };
	for (const auto& material : materials)
	{
		model.overrides.Add(material ? material->GetFileId() : FileId{});
	}
	const auto source = static_cast<uint32_t>(m_models.Num());
	variants.Add(source);
	m_models.Add(std::move(model));
	return source;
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
	if (source >= TerrainBase ? source - TerrainBase >= m_terrainModels.Num() : source >= m_models.Num())
	{
		throw std::runtime_error("Unknown packaged mesh.");
	}
	auto& model = source >= TerrainBase ? m_terrainModels[source - TerrainBase] : m_models[source];
	bool ready = true;
	if (source < TerrainBase)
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
	m_terrainModels.Resize(frame.terrain.Num());
	for (size_t i = 0; i < frame.terrain.Num(); ++i)
	{
		const auto& terrain = frame.terrain[i];
		const auto& chunk = *terrain.chunk;
		auto& model = m_terrainModels[i];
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
		else if (live.identity == identity && live.source < m_models.Num() && Request(live.source))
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
		const auto& model = source >= TerrainBase ? m_terrainModels[source - TerrainBase] : m_models[source];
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
