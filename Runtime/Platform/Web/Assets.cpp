#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/Animation/AnimationImporter.h"
#include "AssetRegistry/Animation/AnimationControllerImporter.h"
#include "AssetRegistry/Model/GltfImporterUtils.h"
#include "AssetRegistry/Shader/ShaderAssetInfo.h"
#include <tiny_gltf.h>
#include "Platform/Web/Assets.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Texture/RenderTextureDescriptor.h"
#include "AssetRegistry/Texture/TextureDecode.h"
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

void AssetRegistry::Source::InitializeTextures()
{
	// Node validates world deserialization without a graphics device.
	m_deviceReady = true;
	for (const auto& pair : m_entries)
	{
		auto texture = pair.m_second->cached.DynamicCast<PackagedTexture>();
		if (texture)
		{
			texture->Upload();
		}
	}
}

void PackagedTexture::Upload()
{
	if (m_targetFormat != RHI::ETextureFormat::UNDEFINED)
	{
		m_rhiTexture = RHI::Renderer::GetDriver()->CreateRenderTarget({ m_width, m_height }, 1, m_targetFormat);
		return;
	}
	if (!HasCpuData())
	{
		return;
	}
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

RHI::RHITexturePtr Texture::GetRHI() const { return m_rhiTexture; }

TextureImporter::TextureSamplerSlotSnapshot TextureImporter::GetTextureSamplerSnapshot(FileId uid)
{
	const auto texture = GetLoadedTexture(uid).DynamicCast<PackagedTexture>();
	return texture ? TextureSamplerSlotSnapshot{ texture->m_streamingSlot.load(), texture->m_revision, texture->GetRHI() } :
		TextureSamplerSlotSnapshot{};
}

size_t TextureImporter::GetTextureIndex(FileId uid)
{
	const auto texture = GetLoadedTexture(uid);
	return texture ? texture->m_streamingSlot.load() : 0u;
}

namespace
{
	class PackagedMaterial final : public Material
	{
	public:
		using Material::Material;

		void Publish(const RHI::RHIMaterialPtr& material)
		{
			const auto bits = material->GetVertexDescription()->GetVertexAttributeBits();
			m_rhiMaterials.Insert(bits, material);
			if (!m_shader)
			{
				m_shader = material->GetSourceShader();
				m_renderState = material->GetRenderState();
				m_commonShaderBindings = material->GetBindings();
				m_bIsInitialized.store(true, std::memory_order_release);
			}
		}
	};
}

// Prefabs can acquire a material before the graphics device exists. Publish
// the same cooked permutations to current owners and to later reloads.
void AssetRegistry::Source::RegisterMaterial(FileId uid, const RHI::RHIMaterialPtr& material)
{
	m_materials[uid].Add(material);
	if (auto loaded = m_entries[uid].cached.DynamicCast<PackagedMaterial>())
	{
		loaded->Publish(material);
	}
}

RHI::RHIMaterialPtr Material::GetOrAddRHI(RHI::RHIVertexDescriptionPtr description)
{
	const RHI::RHIMaterialPtr* rhi = nullptr;
	return description && m_rhiMaterials.Find(description->GetVertexAttributeBits(), rhi) ? *rhi : nullptr;
}

Tasks::ITaskPtr Material::OnHotReload() { return Object::OnHotReload(); }

void PackagedModel::AddVariant(Variant&& variant)
{
	m_boundsAabb.Extend(variant.bounds);
	m_variants.Add(std::move(variant));
}

void PackagedModel::Publish()
{
	// Geometry is uploaded independently of the model metadata.
	RefreshSkeleton();
	m_bIsReady = m_bGpuReady = !m_variants.IsEmpty();
}

const PackagedModel::Variant* PackagedModel::FindVariant(int32_t mesh, const TVector<MaterialPtr>& materials) const
{
	const Variant* best = nullptr;
	size_t bestMatch = 0;
	for (const auto& variant : m_variants)
	{
		if (variant.mesh != mesh)
		{
			if (!best && variant.mesh == -1 && variant.overrides.IsEmpty())
			{
				best = &variant;
			}
			continue;
		}
		// A partial override can match several permutations. Prefer the most
		// specific match, independent of the order of instances in the export.
		size_t match = 1;
		for (size_t i = 0; i < variant.overrides.Num(); ++i)
		{
			const auto& id = variant.overrides[i];
			if (!id)
			{
				continue;
			}
			if (i >= materials.Num() || !materials[i] || materials[i]->GetFileId() != id)
			{
				match = 0;
				break;
			}
			++match;
		}
		if (match > bestMatch)
		{
			bestMatch = match;
			best = &variant;
		}
	}
	return best;
}

ModelImporter::ModelImporter(ModelAssetInfoHandler*, Tasks::Scheduler* scheduler, AssetRegistry* registry)
	: m_scheduler(scheduler), m_assetRegistry(registry) {}
ModelImporter::~ModelImporter() = default;

TextureImporter::TextureImporter(TextureAssetInfoHandler*)
	: m_textureSamplersBindings(RHI::RHIShaderBindingSetPtr::Make()), m_streaming(TextureStreaming::Controller::Create()) {}
TextureImporter::~TextureImporter() = default;

Tasks::TaskPtr<ModelPtr> ModelImporter::LoadModel(FileId uid, ModelPtr& out)
{
	return AssetRegistry::Source::Get().Load(uid, out, this, [&](const YAML::Node& record, const auto& allocator)
	{
		auto model = TObjectPtr<PackagedModel>::Make(allocator, uid);
		for (const auto& variant : record["variants"])
		{
			PackagedModel::Variant selection{ variant["source"].as<uint32_t>(), variant["mesh"].as<int32_t>(), {} };
			selection.bounds.m_min = variant["min"].as<glm::vec3>();
			selection.bounds.m_max = variant["max"].as<glm::vec3>();
			for (const auto& material : variant["overrides"])
			{
				selection.overrides.Add(material.as<FileId>());
			}
			model->AddVariant(std::move(selection));
		}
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
		model->Publish();
		return model;
	});
}

Tasks::TaskPtr<TexturePtr> TextureImporter::LoadTexture(FileId uid, TexturePtr& out, bool)
{
	auto& source = AssetRegistry::Source::Get();
	return source.Load(uid, out, this, [&](const YAML::Node& record, const auto& allocator)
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
		else if (type == "panorama")
		{
			TVector<uint8_t> bytes, rgba;
			if (!App::GetSubmodule<AssetRegistry>()->ReadContentBinary(record["path"].as<std::string>(), bytes) ||
				bytes.IsEmpty() || bytes.Num() > INT32_MAX ||
				!DecodeTextureBytes(bytes.GetData(), static_cast<int>(bytes.Num()), true, rgba, texture->m_width, texture->m_height) ||
				texture->m_width != texture->m_height * 2)
			{
				throw std::runtime_error("Expected a 2:1 reflection panorama for " + uid.ToString());
			}
			texture->SetDecodedData(std::move(rgba));
		}
		if (source.m_deviceReady)
		{
			texture->Upload();
		}
		return texture;
	});
}

MaterialImporter::MaterialImporter(MaterialAssetInfoHandler*) : m_allocator(Memory::ObjectAllocatorPtr::Make(EAllocationPolicy::SharedMemory_MultiThreaded)) {}
MaterialImporter::~MaterialImporter() = default;
void MaterialImporter::OnImportAsset(AssetInfoPtr) {}
void MaterialImporter::OnUpdateAssetInfo(AssetInfoPtr, bool) {}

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
		auto material = TObjectPtr<PackagedMaterial>::Make(allocator, uid);
		const TVector<RHI::RHIMaterialPtr>* variants = nullptr;
		if (source.m_materials.Find(uid, variants))
		{
			for (const auto& variant : *variants)
			{
				material->Publish(variant);
			}
		}
		return material;
	});
}

// Cooked loads complete synchronously. The same ownership check applies to
// deferred collection and Force, which has no pending worker to wait for here.
bool ModelImporter::TryUnloadAsset(FileId uid, bool) { return AssetRegistry::Source::Get().TryUnload(uid, this); }
bool TextureImporter::TryUnloadAsset(FileId uid, bool) { return AssetRegistry::Source::Get().TryUnload(uid, this); }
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

std::string AssetRegistry::GetCacheFolder()
{
	return "/Cache/";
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

bool TextureImporter::CaptureCpuDecodeRequest(const TextureAssetInfo& asset, CpuDecodeRequest& request)
{
	request.m_fileId = asset.GetFileId();
	request.m_filepath = asset.GetVirtualAssetFilepath();
	request.m_bGenerateMips = asset.ShouldGenerateMips();
	return bool(request.m_fileId);
}
