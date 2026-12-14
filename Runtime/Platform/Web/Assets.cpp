#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/World/WorldPrefabImporter.h"
#include <emscripten.h>
#include "AssetRegistry/Animation/AnimationImporter.h"
#include "AssetRegistry/Animation/AnimationControllerImporter.h"
#include "AssetRegistry/Model/GltfImporterUtils.h"
#include "AssetRegistry/Shader/ShaderAssetInfo.h"
#include <tiny_gltf.h>
#include "Platform/Web/Assets.h"
#include "Platform/Web/Package.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Texture/RenderTextureDescriptor.h"
#include "AssetRegistry/Texture/TextureStreamingInternal.h"
#include "Math/Math.h"
#include "RHI/Material.h"
#include "RHI/Renderer.h"
#include "RHI/RenderTarget.h"
#include "RHI/VertexDescription.h"
#include <glm/gtc/packing.hpp>
#include "Workspace/WorkspacePathEncoding.h"
#include <stdexcept>

using namespace Sailor;
using namespace Sailor::Web;

namespace
{
	std::string ContentPath(std::string_view path)
	{
		if (path.starts_with("/Content/"))
		{
			path.remove_prefix(1);
		}
		if (path.starts_with("Content/"))
		{
			path.remove_prefix(8);
		}
		return std::string(path);
	}
}

// Register metadata before deserializing any prefab. Asset instances are acquired
// by their normal factories and can be released without losing the catalog.
void AssetRegistry::Source::LoadPackage(const YAML::Node& package, const Memory::ObjectAllocatorPtr& allocator)
{
	m_allocator = allocator;
	auto* registry = App::GetSubmodule<AssetRegistry>();
	for (const auto& entry : package)
	{
		const auto id = entry.first.as<FileId>();
		const auto& data = entry.second;
		const auto type = data["type"].as<std::string>();
		const auto path = data["path"].as<std::string>();
		const auto relative = Workspace::PathFromUtf8(path);
		if (!id || registry->m_loadedAssetInfo.ContainsKey(id) || relative.empty() || relative.is_absolute() ||
			relative.lexically_normal() != relative || *relative.begin() == "..")
		{
			throw std::runtime_error("Invalid asset catalog entry " + path);
		}
		const auto metadata = data["metadata"];
		const auto handler = registry->m_assetInfoTypes.Find(metadata["assetInfoType"].as<std::string>());
		if (handler == registry->m_assetInfoTypes.end() || !handler.Value()->GetFactory())
		{
			throw std::runtime_error("Unregistered asset type for " + path);
		}
		auto* info = handler.Value()->CreateAssetInfo();
		registry->m_loadedAssetInfo.Add(id, info);
		info->Deserialize(metadata);
		if (info->GetFileId() != id)
		{
			throw std::runtime_error("Mismatched asset ID for " + path);
		}
		info->m_bWritable = false;
		info->m_virtualAssetFilepath = path;
		info->m_folder = "/Content/" + path.substr(0, path.find_last_of('/') + 1);
		info->m_assetFilename = path.substr(path.find_last_of('/') + 1);
		// An embedded animation is a secondary asset and must not shadow the model.
		if ((type != "clip" && type != "texture") || !registry->m_fileIds.ContainsKey(path))
		{
			registry->m_fileIds[path] = id;
		}
		m_entries.Add(id, Entry{ handler.Value()->GetFactory(), data, {} });
		m_hasAudio |= type == "audio";
		if (type == "renderer")
		{
			ValidateRenderer(id);
		}
	}
}

template<typename T, typename Create>
Tasks::TaskPtr<TObjectPtr<T>> AssetRegistry::Source::Load(FileId id, TObjectPtr<T>& out, IAssetFactory* factory, Create create)
{
	auto it = m_entries.Find(id);
	if (it == m_entries.end() || it.Value().factory != factory)
	{
		out = nullptr;
		return {};
	}
	auto& entry = it.Value();
	if (!entry.cached)
	{
		entry.cached = create(entry.data, m_allocator);
	}
	out = entry.cached.DynamicCast<T>();
	return Tasks::TaskPtr<TObjectPtr<T>>::Make(out);
}

bool AssetRegistry::Source::TryUnload(FileId id, IAssetFactory* factory)
{
	auto it = m_entries.Find(id);
	if (it == m_entries.end() || it.Value().factory != factory || !it.Value().cached)
	{
		return true;
	}
	if (it.Value().cached.GetNumRetainedReferences() != 1)
	{
		return false;
	}
	it.Value().cached.Clear();
	return true;
}

AssetRegistry::AssetRegistry() : m_source(TUniquePtr<Source>::Make()) {}

TextureStreaming::Controller* AssetRegistry::Source::InitializeTextures()
{
	// Node validates world deserialization without a graphics device.
	auto* importer = App::GetSubmodule<TextureImporter>();
	importer->InitializeTextureSamplers();
	m_deviceReady = true;
	for (const auto& pair : m_entries)
	{
		auto texture = pair.m_second->cached.DynamicCast<PackagedTexture>();
		if (texture)
		{
			texture->Upload();
		}
	}
	return importer->m_streaming.GetRawPtr();
}

uint32_t AssetRegistry::Source::RegisterSampler(FileId uid, const RHI::RHITexturePtr& texture)
{
	auto* importer = App::GetSubmodule<TextureImporter>();
	size_t index = 0;
	if (!importer->RegisterTextureSamplerBinding(texture, index))
	{
		throw std::runtime_error("Cannot register texture sampler for " + uid.ToString());
	}
	return m_entries[uid].sampler = static_cast<uint32_t>(index);
}

void AssetRegistry::Source::SetSampler(uint32_t slot, const RHI::RHITexturePtr& texture)
{
	if (!App::GetSubmodule<TextureImporter>()->UpdateTextureSamplerBinding(texture, slot))
	{
		throw std::runtime_error("Cannot update texture sampler " + std::to_string(slot));
	}
}

void PackagedTexture::Upload()
{
	if (m_targetFormat != RHI::ETextureFormat::UNDEFINED)
	{
		m_rhiTexture = RHI::Renderer::GetDriver()->CreateRenderTarget({ m_width, m_height }, 1, m_targetFormat);
	}
	else if (m_panorama)
	{
		const auto& bytes = GetDecodedData();
		const auto* rgba = reinterpret_cast<const float*>(bytes.GetData());
		TVector<uint16_t> half;
		half.Resize(bytes.Num() / sizeof(float));
		for (size_t i = 0; i < half.Num(); ++i)
		{
			half[i] = glm::packHalf1x16(rgba[i]);
		}
		m_rhiTexture = RHI::Renderer::GetDriver()->CreateTexture(half.GetData(), half.Num() * sizeof(uint16_t),
			{ GetWidth(), GetHeight(), 1 }, 1, RHI::ETextureType::Texture2D, RHI::EFormat::R16G16B16A16_SFLOAT);
		SetDecodedData({});
	}
	else
	{
		return;
	}

	auto& source = AssetRegistry::Source::Get();
	if (const auto slot = source.m_entries[GetFileId()].sampler)
	{
		source.SetSampler(slot, m_rhiTexture);
	}
	else
	{
		source.RegisterSampler(GetFileId(), m_rhiTexture);
	}
}

AssetRegistry::~AssetRegistry()
{
	for (auto* info : m_loadedAssetInfo.GetValues())
	{
		delete info;
	}
}

const FileId& AssetRegistry::GetOrLoadFile(std::string_view path)
{
	const FileId* id = nullptr;
	return m_fileIds.Find(ContentPath(path), id) ? *id : FileId::Invalid;
}

AssetInfoPtr AssetRegistry::GetAssetInfoPtr_Internal(FileId uid) const
{
	AssetInfoPtr const* info = nullptr;
	return m_loadedAssetInfo.Find(uid, info) ? *info : nullptr;
}

AssetInfoPtr AssetRegistry::GetAssetInfoPtr_Internal(std::string_view path) const
{
	const FileId* id = nullptr;
	return m_fileIds.Find(ContentPath(path), id) ? GetAssetInfoPtr_Internal(*id) : nullptr;
}

size_t TextureImporter::GetTextureIndex(FileId uid)
{
	const AssetRegistry::Source::Entry* entry = nullptr;
	return AssetRegistry::Source::Get().m_entries.Find(uid, entry) ? entry->sampler : 0u;
}

// Prefabs can own a material before the device exists. Register each cooked
// permutation on that same object, including after an unload and a later reload.
void Material::UpdateRHIResource()
{
	auto& package = Package::Get();
	const TVector<uint32_t>* indices = nullptr;
	if (!package.m_materialsById.Find(GetFileId(), indices))
	{
		return;
	}
	for (auto index : *indices)
	{
		auto& variant = package.m_materials[index];
		const auto& material = variant.rhi;
		const auto bits = material->GetVertexDescription()->GetVertexAttributeBits();
		if (!m_rhiMaterials.ContainsKey(bits))
		{
			m_rhiMaterials.Insert(bits, material);
			variant.revision = 0;
		}
		if (!m_commonShaderBindings)
		{
			m_shader = material->GetSourceShader();
			m_renderState = material->GetRenderState();
			m_commonShaderBindings = material->GetBindings();
			AdvanceContentRevision();
			AdvanceRenderMetadataRevision();
			m_bIsInitialized.store(true, std::memory_order_release);
		}
	}
}

void Material::CommitUniforms()
{
	auto& package = Package::Get();
	if (!m_commonShaderBindings)
	{
		return;
	}
	// Keep the published material intact until every replacement has its first mip.
	for (const auto& sampler : m_samplers)
	{
		if (sampler.m_second && !sampler.m_second->IsReady())
		{
			const auto slot = static_cast<uint32_t>(App::GetSubmodule<TextureImporter>()->GetTextureIndex(sampler.m_second->GetFileId()));
			if (!slot || slot > package.m_images.Num() || package.m_images[slot - 1].levels.IsEmpty())
			{
				throw std::runtime_error("Missing packaged sampler " + sampler.m_first.ToString());
			}
			package.m_images[slot - 1].waiting.AddUnique(App::GetSubmodule<MaterialImporter>()->GetLoadedMaterial(GetFileId()));
			package.RequestImage(slot);
			m_bIsDirty = true;
			return;
		}
	}
	for (auto index : package.m_materialsById[GetFileId()])
	{
		UpdateUniforms({}, package.m_materials[index].rhi->GetBindings());
		package.RefreshMaterial(index, *this);
	}
	m_bIsDirty = false;
}

RHI::RHIMaterialPtr Material::GetOrAddRHI(RHI::RHIVertexDescriptionPtr description)
{
	const RHI::RHIMaterialPtr* rhi = nullptr;
	return description && m_rhiMaterials.Find(description->GetVertexAttributeBits(), rhi) ? *rhi : nullptr;
}

Tasks::ITaskPtr Material::OnHotReload() { return Object::OnHotReload(); }

ModelImporter::ModelImporter(ModelAssetInfoHandler*, Tasks::Scheduler* scheduler, AssetRegistry* registry)
	: m_scheduler(scheduler), m_assetRegistry(registry) {}
ModelImporter::~ModelImporter() = default;

TextureImporter::TextureImporter(TextureAssetInfoHandler*)
	: m_streaming(TextureStreaming::Controller::Create()) {}
TextureImporter::~TextureImporter() = default;

Tasks::TaskPtr<WorldPrefabPtr> WorldPrefabImporter::LoadWorld(FileId uid, WorldPrefabPtr& out)
{
	return AssetRegistry::Source::Get().Load(uid, out, this, [&](const YAML::Node& record, const auto& allocator)
	{
		auto world = WorldPrefabPtr::Make(allocator, uid);
		EM_ASM({ Module.requestWorld(UTF8ToString($0), UTF8ToString($1)); },
			uid.ToString().c_str(), record["file"].Scalar().c_str());
		return world;
	});
}

bool WorldPrefabImporter::TryUnloadAsset(FileId uid, bool)
{
	if (!AssetRegistry::Source::Get().TryUnload(uid, this))
	{
		return false;
	}
	EM_ASM({ Module.cancelWorld(UTF8ToString($0)); }, uid.ToString().c_str());
	return true;
}

void WorldPrefabImporter::CollectGarbage() { CollectPendingUnloads(); }

extern "C" EMSCRIPTEN_KEEPALIVE bool SailorWorldReady(const char* uid, const char* data, size_t size)
{
	AssetRegistry::Source::Entry* entry = nullptr;
	if (!AssetRegistry::Source::Get().m_entries.Find(FileId(uid), entry))
	{
		return false;
	}
	auto world = entry->cached.DynamicCast<WorldPrefab>();
	return world && world->LoadText(data ? std::string(data, size) : std::string());
}

Tasks::TaskPtr<ModelPtr> ModelImporter::LoadModel(FileId uid, ModelPtr& out)
{
	auto& source = AssetRegistry::Source::Get();
	auto& package = Package::Get();
	auto task = source.Load(uid, out, this, [&](const YAML::Node& record, const auto& allocator)
	{
		const auto& indices = package.m_geometryById[uid];
		if (indices.IsEmpty())
		{
			throw std::runtime_error("Missing geometry for " + uid.ToString());
		}
		auto model = ModelPtr::Make(allocator, uid);
		// Draw vertices already include the glTF node transform. The importer
		// and the scene share each RHIMesh, including its pending GPU upload.
		model->m_bSupportsEditableHierarchy = false;
		for (const auto index : indices)
		{
			auto& geometry = package.m_geometry[index];
			for (auto& draw : geometry.draws)
			{
				const auto part = static_cast<uint32_t>(model->m_meshes.Num());
				model->m_meshes.Add(draw.GetMesh());
				model->m_renderInstances.Add({ part });
				if (draw.meshIndex >= model->m_sourceMeshes.Num())
				{
					model->m_sourceMeshes.Resize(draw.meshIndex + 1);
				}
				auto& mesh = model->m_sourceMeshes[draw.meshIndex];
				mesh.m_renderMeshIndices.Add(part);
				mesh.m_bounds.Extend(draw.bounds);
			}
			model->m_boundsAabb.Extend(geometry.bounds);
			if (geometry.meshIndex == Model::AllMeshes)
			{
				break;
			}
		}
		model->m_boundsSphere = model->m_boundsAabb.ToSphere();
		if (record["skinned"].as<bool>(false))
		{
			const auto file = m_assetRegistry->GetAssetInfoPtr(uid)->GetAssetFilepath();
			tinygltf::Model gltf;
			std::string error, warning;
			if (!GltfImporterUtils::LoadModel(file, true, gltf, error, warning) ||
				!GltfImporterUtils::ReadInverseBind(gltf, model->GetInverseBind()) || model->GetInverseBind().IsEmpty())
			{
				throw std::runtime_error("Invalid skin in " + file + " " + error);
			}
		}
		model->Flush();
		return model;
	});
	if (out && source.m_deviceReady && !out->IsReady())
	{
		for (const auto index : package.m_geometryById[uid])
		{
			package.RequestGeometry(index, true);
			if (package.m_geometry[index].meshIndex == Model::AllMeshes)
			{
				break;
			}
		}
	}
	return task;
}

Tasks::TaskPtr<TexturePtr> TextureImporter::LoadTexture(FileId uid, TexturePtr& out, bool bMaterial)
{
	auto& source = AssetRegistry::Source::Get();
	auto task = source.Load(uid, out, this, [&](const YAML::Node& record, const auto& allocator)
	{
		const auto type = record["type"].as<std::string>();
		auto texture = TObjectPtr<PackagedTexture>::Make(allocator, uid);
		if (type == "target")
		{
			RenderTextureDescriptor descriptor;
			descriptor.Deserialize(record["descriptor"]);
			texture->m_targetFormat = descriptor.m_format;
			texture->m_width = descriptor.m_width;
			texture->m_height = descriptor.m_height;
		}
		else
		{
			const auto* info = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<TextureAssetInfoPtr>(uid);
			texture->m_panorama = type == "panorama";
			if (texture->m_panorama || info->ShouldKeepCpuBuffers())
			{
				auto& request = texture->m_cpuSource;
				ByteCode pixels;
				if (!CaptureCpuDecodeRequest(*info, request))
				{
					throw std::runtime_error("Missing CPU texture " + uid.ToString());
				}
				request.m_bDecodeAsFloat |= texture->m_panorama;
				if (!DecodeTextureCpu(request, pixels, texture->m_width, texture->m_height, texture->m_mipLevels) ||
					(texture->m_panorama && texture->m_width != texture->m_height * 2))
				{
					throw std::runtime_error("Invalid CPU texture " + uid.ToString());
				}
				texture->SetDecodedData(std::move(pixels));
			}
		}
		if (source.m_deviceReady)
		{
			texture->Upload();
		}
		return texture;
	});
	if (out)
	{
		// Direct consumers keep the full image even if a material requested a preview first.
		auto& direct = out.DynamicCast<PackagedTexture>()->m_direct;
		direct |= !bMaterial || out->HasCpuData();
		if (source.m_deviceReady)
		{
			Package::Get().RequestImage(static_cast<uint32_t>(GetTextureIndex(uid)), direct);
		}
	}
	return task;
}

MaterialImporter::MaterialImporter(MaterialAssetInfoHandler*) : m_allocator(Memory::ObjectAllocatorPtr::Make(EAllocationPolicy::SharedMemory_MultiThreaded)) {}
MaterialImporter::~MaterialImporter() = default;

TexturePtr TextureImporter::GetLoadedTexture(FileId uid)
{
	AssetRegistry::Source::Entry* entry = nullptr;
	return AssetRegistry::Source::Get().m_entries.Find(uid, entry) ? entry->cached.DynamicCast<Texture>() : TexturePtr{};
}

Tasks::TaskPtr<TexturePtr> TextureImporter::GetLoadPromise(FileId uid)
{
	const auto asset = GetLoadedTexture(uid);
	return asset ? Tasks::TaskPtr<TexturePtr>::Make(asset) : Tasks::TaskPtr<TexturePtr>{};
}

MaterialPtr MaterialImporter::GetLoadedMaterial(FileId uid)
{
	AssetRegistry::Source::Entry* entry = nullptr;
	return AssetRegistry::Source::Get().m_entries.Find(uid, entry) ? entry->cached.DynamicCast<Material>() : MaterialPtr{};
}

Tasks::TaskPtr<MaterialPtr> MaterialImporter::GetLoadPromise(FileId uid)
{
	const auto asset = GetLoadedMaterial(uid);
	return asset ? Tasks::TaskPtr<MaterialPtr>::Make(asset) : Tasks::TaskPtr<MaterialPtr>{};
}

Tasks::TaskPtr<MaterialPtr> MaterialImporter::LoadMaterial(FileId uid, MaterialPtr& out)
{
	auto& source = AssetRegistry::Source::Get();
	return source.Load(uid, out, this, [&](const YAML::Node&, const auto& allocator)
	{
		const auto asset = LoadMaterialAsset(uid);
		if (!asset)
		{
			throw std::runtime_error("Missing material " + uid.ToString());
		}
		auto material = MaterialPtr::Make(allocator, uid);
		material->ApplyProperties(*asset);
		for (const auto& sampler : LoadSamplers(*asset))
		{
			if (!sampler.m_second || !sampler.m_second->GetResult())
			{
				throw std::runtime_error("Missing sampler " + sampler.m_first + " in " + uid.ToString());
			}
			material->m_samplers.Insert(StringHash::Runtime(sampler.m_first), sampler.m_second->GetResult());
		}
		material->UpdateRHIResource();
		return material;
	});
}

// Cooked loads complete synchronously. The same ownership check applies to
// deferred collection and Force, which has no pending worker to wait for here.
bool ModelImporter::TryUnloadAsset(FileId uid, bool) { return AssetRegistry::Source::Get().TryUnload(uid, this); }
bool TextureImporter::TryUnloadAsset(FileId uid, bool bForce)
{
	const auto slot = static_cast<uint32_t>(GetTextureIndex(uid));
	if (!Package::Get().ReleaseImage(slot, bForce))
	{
		return false;
	}
	auto& source = AssetRegistry::Source::Get();
	if (!source.TryUnload(uid, this))
	{
		return false;
	}
	if (slot)
	{
		auto fallback = RHI::Renderer::GetDriver()->GetDefaultTexture();
		if (GetTextureSamplerSnapshot(uid).m_texture != fallback)
		{
			source.SetSampler(slot, fallback);
		}
	}
	return true;
}
bool MaterialImporter::TryUnloadAsset(FileId uid, bool) { return AssetRegistry::Source::Get().TryUnload(uid, this); }
void ModelImporter::CollectGarbage() { CollectPendingUnloads(); }
void MaterialImporter::CollectGarbage() { CollectPendingUnloads(); }
void ShaderCompiler::CollectGarbage() {}

// Packaged content is read-only. Sidecars have already been registered in memory.
bool AssetInfo::SaveMetaFile() { return false; }

AssetInfoPtr IAssetInfoHandler::LoadAssetInfo(const std::string& path, const std::string& virtualPath,
	EAssetMountKind, bool, bool, bool) const
{
	std::string_view name = virtualPath.empty() ? path : virtualPath;
	if (name.ends_with(".asset")) name.remove_suffix(6);
	return App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr(name);
}

AssetInfoPtr IAssetInfoHandler::ImportAsset(const std::string& path, const std::string& virtualPath, bool, bool) const
{
	return App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr(virtualPath.empty() ? path : virtualPath);
}

bool IAssetInfoHandler::ReloadAssetInfo(AssetInfoPtr, bool, bool) const { return false; }

FileId AssetRegistry::Source::RegisterShader(std::string_view path)
{
	auto* registry = App::GetSubmodule<AssetRegistry>();
	const auto key = ContentPath(path);
	if (const auto& registered = registry->GetOrLoadFile(key))
	{
		return registered;
	}
	auto* info = new ShaderAssetInfo();
	info->m_bWritable = false;
	info->m_virtualAssetFilepath = key;
	info->m_fileId = FileId(key);
	registry->m_fileIds.Add(key, info->m_fileId);
	registry->m_loadedAssetInfo.Add(info->m_fileId, info);
	return info->m_fileId;
}

bool AssetRegistry::ResolveContentFile(std::string_view path, AssetReadLocation& location) const
{
	const auto relative = Workspace::PathFromUtf8(ContentPath(path));
	if (relative.empty() || relative.is_absolute() || relative.lexically_normal() != relative || *relative.begin() == "..")
	{
		return false;
	}
	location.m_physicalPath = "/Content" / relative;
	location.m_virtualPath = path;
	return std::filesystem::is_regular_file(location.m_physicalPath);
}
