#include "AssetRegistry/Animation/AnimationImporter.h"
#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Model/ModelImporter.h"
#include "AssetRegistry/World/WorldPrefabImporter.h"
#include "AssetRegistry/Shader/ShaderCompiler.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "AssetRegistry/Texture/TextureStreamingInternal.h"
#include "Core/FileRevision.h"
#include "RHI/Material.h"
#include "RHI/Texture.h"

#include <algorithm>
#include <cctype>

using namespace Sailor;

namespace Sailor::AssetRegistryInternal
{
	std::string Lowercase(std::string value)
	{
		std::transform(value.begin(),
			value.end(),
			value.begin(),
			[](unsigned char character) { return static_cast<char>(std::tolower(character)); });
		return value;
	}
}

namespace
{
	// A failed task can leave a valid, unpublished asset for retry. Let each
	// factory decide whether the result replaces its handle.
	template<class T>
	T FinishLoad(const Tasks::TaskPtr<T>& task)
	{
		if (!task)
		{
			return {};
		}
		task->Wait();
		return task->GetResult();
	}
}

std::string AssetInfo::GetAssetInfoType() const
{
	return GetTypeInfo().Name();
}

YAML::Node AssetInfo::Serialize() const
{
	return SerializeReflectedAssetInfo(*this);
}

void AssetInfo::Deserialize(const YAML::Node& inData)
{
	DeserializeReflectedAssetInfo(*this, inData);
}

void AssetInfo::CopyMetadata(const AssetInfo& source)
{
	CopyReflectedAssetInfo(*this, source);
}

DefaultAssetInfoHandler::DefaultAssetInfoHandler(AssetRegistry* assetRegistry)
{
	assetRegistry->RegisterAssetInfoHandler(GetAssetInfoExtensions<AssetInfo>(), this);
}

void DefaultAssetInfoHandler::GetDefaultMeta(YAML::Node& outDefaultYaml) const
{
	AssetInfo defaultObject;
	outDefaultYaml = defaultObject.Serialize();
}

AssetInfoPtr DefaultAssetInfoHandler::CreateAssetInfo() const
{
	return new AssetInfo();
}

IAssetInfoHandler* AssetInfo::GetHandler()
{
	return App::GetSubmodule<DefaultAssetInfoHandler>();
}

AssetInfo::AssetInfo()
{
	m_metaLoadTime = std::time(nullptr);
	m_assetImportTime = 0;
}

namespace
{
	std::string AsFolderPath(const std::filesystem::path& path)
	{
		std::string result = Workspace::PathToUtf8(path);
		if (!result.ends_with('/'))
		{
			result += '/';
		}
		return result;
	}
}

std::string AssetRegistry::GetContentFolder()
{
	return GetWorkspaceContentFolder();
}

std::string AssetRegistry::GetWorkspaceContentFolder()
{
	return AsFolderPath(App::GetWorkspaceContext().GetContent());
}

std::string AssetRegistry::GetEngineContentFolder()
{
	return AsFolderPath(App::GetWorkspaceContext().GetEngineContent());
}

std::string AssetRegistry::GetCacheFolder()
{
	return AsFolderPath(App::GetWorkspaceContext().GetCache());
}

bool AssetRegistry::GetContentFileModificationTime(std::string_view virtualPath, std::time_t& outTimestamp) const
{
	AssetReadLocation location;
	if (!ResolveContentFile(virtualPath, location))
	{
		return false;
	}
	outTimestamp = Utils::GetFileModificationTime(Workspace::PathToUtf8(location.m_physicalPath));
	return true;
}

bool AssetRegistry::ReadAllTextFile(const std::string& filename, std::string& text)
{
	SAILOR_PROFILE_FUNCTION();

	return FileSystem::ReadText(Workspace::PathFromUtf8(filename), text);
}

bool AssetRegistry::ReadContentText(std::string_view virtualPath, std::string& outText) const
{
	AssetReadLocation location;
	return ResolveContentFile(virtualPath, location) && ReadAllTextFile(Workspace::PathToUtf8(location.m_physicalPath), outText);
}

bool AssetRegistry::RegisterAssetInfoHandler(const TVector<std::string>& supportedExtensions,
	IAssetInfoHandler* assetInfoHandler)
{
	SAILOR_PROFILE_FUNCTION();

	if (!assetInfoHandler)
	{
		return false;
	}
	bool bAssigned = false;
	for (const std::string& extension : supportedExtensions)
	{
		const std::string key = AssetRegistryInternal::Lowercase(extension);
		if (!m_assetInfoHandlers.ContainsKey(key))
		{
			m_assetInfoHandlers[key] = assetInfoHandler;
			bAssigned = true;
		}
	}
	if (bAssigned || supportedExtensions.IsEmpty())
	{
		// Embedded textures and clips share a model's file extension. The sidecar
		// identifies the actual handler on disk and in a packaged catalog.
		YAML::Node meta;
		assetInfoHandler->GetDefaultMeta(meta);
		if (const auto type = meta["assetInfoType"])
		{
			m_assetInfoTypes[type.as<std::string>()] = assetInfoHandler;
		}
	}
	return bAssigned;
}

IAssetInfoHandler* AssetRegistry::GetAssetInfoHandler(std::string_view extension,
	std::string_view assetInfoType, bool bPrimary) const
{
	if (!bPrimary && !assetInfoType.empty())
	{
		const auto handler = m_assetInfoTypes.Find(std::string(assetInfoType));
		if (handler != m_assetInfoTypes.end())
		{
			return handler.Value();
		}
	}
	return GetAssetInfoHandler(extension);
}

IAssetInfoHandler* AssetRegistry::GetAssetInfoHandler(std::string_view extension) const
{
	const auto handler = m_assetInfoHandlers.Find(AssetRegistryInternal::Lowercase(std::string(extension)));
	return handler != m_assetInfoHandlers.end() ? handler.Value() : App::GetSubmodule<DefaultAssetInfoHandler>();
}

// The package supplies the same metadata as a sidecar, regardless of the transport.
IAssetInfoHandler* AssetRegistry::RegisterCatalogAsset(FileId id, const YAML::Node& entry, const AssetMountDescriptor& mount)
{
	using namespace Workspace;
	const auto path = entry["path"].as<std::string>();
	const auto relative = PathFromUtf8(path);
	const auto metadata = entry["metadata"];
	const auto handler = m_assetInfoTypes.Find(metadata["assetInfoType"].as<std::string>());
	if (!id || m_loadedAssetInfo.ContainsKey(id) || handler == m_assetInfoTypes.end() ||
		path.empty() || path.find_first_of(":\\") != std::string::npos || path.find('\0') != std::string::npos ||
		relative.has_root_path() || !relative.has_filename() || relative.lexically_normal() != relative ||
		*relative.begin() == ".." || relative == ".")
	{
		return nullptr;
	}

	auto* info = handler.Value()->CreateAssetInfo();
	m_loadedAssetInfo.Add(id, info);
	info->Deserialize(metadata);
	if (info->GetFileId() != id)
	{
		return nullptr;
	}
	info->m_bWritable = false;
	info->m_mountKind = mount.m_kind;
	info->m_virtualAssetFilepath = path;
	info->m_folder = PathToUtf8((mount.m_root / relative).remove_filename());
	info->m_assetFilename = PathToUtf8(relative.filename());
	return handler.Value();
}

ObjectPtr AssetRegistry::LoadAsset(const FileId& id, bool bImmediate)
{
	auto* info = GetAssetInfoPtr(id);
	auto* handler = info ? info->GetHandler() : nullptr;
	auto* factory = handler ? handler->GetFactory() : nullptr;
	ObjectPtr result;
	if (factory && factory->LoadAsset(id, result, bImmediate))
	{
		return result;
	}
	return {};
}

bool Material::IsReady() const
{
	return m_bIsInitialized.load(std::memory_order_acquire) && m_shader && m_shader->IsReady() &&
		m_commonShaderBindings.IsValid() && m_commonShaderBindings->IsReady();
}

bool MaterialImporter::LoadMaterial_Immediate(FileId uid, MaterialPtr& asset)
{
	return FinishLoad(LoadMaterial(uid, asset)).IsValid();
}

bool MaterialImporter::LoadAsset(FileId uid, ObjectPtr& out, bool bImmediate)
{
	MaterialPtr asset;
	const bool loaded = bImmediate ? LoadMaterial_Immediate(uid, asset) : bool(LoadMaterial(uid, asset));
	out = asset;
	return loaded;
}

Tasks::TaskPtr<bool> ModelImporter::LoadDefaultMaterials(FileId uid, TVector<MaterialPtr>& outMaterials)
{
	outMaterials.Clear();

	const auto info = m_assetRegistry->GetAssetInfoPtr<ModelAssetInfoPtr>(uid);
	if (!info)
	{
		return Tasks::TaskPtr<bool>::Make(false);
	}

	const auto& defaults = info->GetDefaultMaterials();
	auto loaded = Tasks::CreateTask<bool>("Load Default Materials"_h, []() { return true; });
	auto* importer = App::GetSubmodule<MaterialImporter>();
	// RHIMesh indexes the original glTF slots, including any missing materials.
	outMaterials.Resize(defaults.Num());
	for (size_t i = 0; i < defaults.Num(); ++i)
	{
		if (defaults[i])
		{
			if (auto task = importer->LoadMaterial(defaults[i], outMaterials[i]))
			{
				loaded->Join(task);
			}
		}
	}
	m_scheduler->Run(loaded);
	return loaded;
}

bool AnimationImporter::LoadAnimation_Immediate(FileId uid, AnimationPtr& asset)
{
	return FinishLoad(LoadAnimation(uid, asset)).IsValid();
}

bool AnimationImporter::LoadAsset(FileId uid, ObjectPtr& out, bool bImmediate)
{
	AnimationPtr asset;
	const bool loaded = bImmediate ? LoadAnimation_Immediate(uid, asset) : bool(LoadAnimation(uid, asset));
	out = asset;
	return loaded;
}

bool ModelImporter::LoadModel_Immediate(FileId uid, ModelPtr& asset)
{
	asset = FinishLoad(LoadModel(uid, asset));
	return asset && asset->IsStructurallyReady();
}

bool ModelImporter::LoadAsset(FileId uid, ObjectPtr& out, bool bImmediate)
{
	ModelPtr asset;
	const bool loaded = bImmediate ? LoadModel_Immediate(uid, asset) : bool(LoadModel(uid, asset));
	out = asset;
	return loaded;
}

Texture::Texture(FileId uid) : Object(uid) {}
Texture::~Texture() = default;

bool Texture::IsReady() const
{
	const auto image = GetRHI();
	return image && image->IsReady();
}

bool TextureImporter::LoadTexture_Immediate(FileId uid, TexturePtr& asset)
{
	return FinishLoad(LoadTexture(uid, asset)).IsValid();
}

bool TextureImporter::LoadAsset(FileId uid, ObjectPtr& out, bool bImmediate)
{
	TexturePtr asset;
	const bool loaded = bImmediate ? LoadTexture_Immediate(uid, asset) : bool(LoadTexture(uid, asset));
	out = asset;
	return loaded;
}

bool ShaderCompiler::LoadShader_Immediate(FileId uid, ShaderSetPtr& asset, const TVector<std::string>& defines)
{
	asset = FinishLoad(LoadShader(uid, asset, defines));
	return asset.IsValid();
}

bool ShaderCompiler::LoadAsset(FileId uid, ObjectPtr& out, bool bImmediate)
{
	ShaderSetPtr asset;
	const bool loaded = bImmediate ? LoadShader_Immediate(uid, asset) : bool(LoadShader(uid, asset));
	out = asset;
	return loaded;
}

bool PrefabImporter::LoadPrefab_Immediate(FileId uid, PrefabPtr& asset)
{
	SAILOR_PROFILE_FUNCTION();
	return FinishLoad(LoadPrefab(uid, asset)).IsValid() && asset && asset->IsReady();
}

bool PrefabImporter::LoadAsset(FileId uid, ObjectPtr& out, bool bImmediate)
{
	PrefabPtr asset;
	const bool loaded = bImmediate ? LoadPrefab_Immediate(uid, asset) : bool(LoadPrefab(uid, asset));
	out = asset;
	return loaded;
}

bool WorldPrefabImporter::LoadWorld_Immediate(FileId uid, WorldPrefabPtr& asset)
{
	SAILOR_PROFILE_FUNCTION();
	return FinishLoad(LoadWorld(uid, asset)).IsValid() && asset && asset->IsReady();
}

bool WorldPrefabImporter::LoadAsset(FileId uid, ObjectPtr& out, bool bImmediate)
{
	WorldPrefabPtr asset;
	const bool loaded = bImmediate ? LoadWorld_Immediate(uid, asset) : bool(LoadWorld(uid, asset));
	out = asset;
	return loaded;
}
