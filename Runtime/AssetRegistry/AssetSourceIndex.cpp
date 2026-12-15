#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/AssetSourceIndex.h"
#include "YamlExceptionBoundary.h"

using namespace Sailor;
using namespace Sailor::Workspace;
using namespace Sailor::AssetRegistryInternal;

namespace Sailor::AssetRegistryInternal
{
	bool IsSafeVirtualPath(std::string_view path)
	{
		if (path.empty() || path.find('\0') != std::string::npos)
		{
			return false;
		}

		const auto value = PathFromUtf8(path);
		if (value.is_absolute() || value.has_root_name() || value.has_root_directory())
		{
			return false;
		}

		return std::none_of(
			value.begin(), value.end(), [](const std::filesystem::path& component) { return component == ".."; });
	}

	bool ReadMetadataIdentity(const std::filesystem::path& metaPath,
		std::string& outFileId,
		std::string& outFilename,
		std::string& outAssetInfoType,
		std::string& outError, YAML::Node* document)
	{
		outFileId.clear();
		outFilename.clear();
		outAssetInfoType.clear();
		outError.clear();

		auto inputOwner = FileSystem::OpenRead(metaPath);
		if (!inputOwner)
		{
			outError = "Cannot open asset metadata: " + PathToUtf8(metaPath);
			return false;
		}
		std::istream& input = *inputOwner;

		bool bSuccess = false;
		std::string yamlDiagnostic;
		if (!External::GuardYamlExceptions(
				[&]()
				{
					const YAML::Node metadata = YAML::Load(input);
					if (!metadata.IsMap())
					{
						outError = "metadata root must be a map";
						return;
					}

					const YAML::Node fileId = metadata["fileId"];
					const YAML::Node filename = metadata["filename"];
					if (!fileId.IsScalar() || !filename.IsScalar())
					{
						outError = "metadata requires scalar fileId and filename";
						return;
					}

					outFileId = fileId.as<std::string>();
					FileId canonicalFileId;
					canonicalFileId.Deserialize(YAML::Node(outFileId));
					outFileId = canonicalFileId.ToString();
					outFilename = filename.as<std::string>();
					YAML::Node assetInfoType(YAML::NodeType::Undefined);
					for (const auto& field : metadata)
					{
						if (field.first.IsScalar() && field.first.Scalar() == "assetInfoType")
						{
							assetInfoType = field.second;
							break;
						}
					}
					if (assetInfoType.IsDefined() && !assetInfoType.IsNull() && !assetInfoType.IsScalar())
					{
						outError = "metadata assetInfoType must be scalar when present";
						return;
					}
					if (assetInfoType.IsScalar())
					{
						outAssetInfoType = assetInfoType.as<std::string>();
					}
					if (outFileId.empty() || outFilename.empty() ||
						!IsSafeVirtualPath(outFilename))
					{
						outError = "metadata contains an empty FileId or unsafe filename";
						return;
					}

					if (document)
					{
						document->reset(metadata);
					}
					bSuccess = true;
				},
				yamlDiagnostic))
		{
			outFileId.clear();
			outFilename.clear();
			outAssetInfoType.clear();
			outError = std::move(yamlDiagnostic);
			return false;
		}
		return bSuccess;
	}
}

bool AssetRegistry::BuildPackageIndex(const TVector<AssetMountDescriptor>& mounts, AssetSourceIndex& index, std::string& diagnostic)
{
	diagnostic.clear();
	auto discovery = DiscoverAssetMountFiles(mounts);
	if (discovery.HasFatalErrors())
	{
		diagnostic = "Asset content mounts are invalid.";
		return false;
	}

	// Only use files accepted by mount discovery, including its containment
	// checks. Secondary records resolve relative to their own mount.
	TMap<std::string, const AssetMountDiscoveredFile*> files;
	for (const auto& file : discovery.m_files)
	{
		files[PathToUtf8(file.m_mount.m_root / PathFromUtf8(file.m_virtualPath))] = &file;
	}
	AssetSourceIndex result;
	for (const auto& file : discovery.m_files)
	{
		if (!file.m_virtualPath.ends_with(".asset"))
		{
			continue;
		}
		std::string id, filename, type, error;
		YAML::Node metadata;
		if (!ReadMetadataIdentity(file.m_physicalPath, id, filename, type, error, &metadata))
		{
			diagnostic = "Invalid asset metadata '" + PathToUtf8(file.m_physicalPath) + "': " + error;
			return false;
		}

		const auto relative = (PathFromUtf8(file.m_virtualPath).parent_path() / PathFromUtf8(filename)).lexically_normal();
		const auto source = files.Find(PathToUtf8(file.m_mount.m_root / relative));
		if (source == files.end())
		{
			diagnostic = "Asset metadata '" + PathToUtf8(file.m_physicalPath) +
				"' references missing source '" + PathToUtf8(file.m_mount.m_root / relative) + "'.";
			return false;
		}
		const FileId uid(id);
		if (!uid || result.assets.ContainsKey(uid))
		{
			diagnostic = "Invalid or duplicate FileId " + id + " in " + PathToUtf8(file.m_physicalPath);
			return false;
		}

		const auto name = PathToUtf8(relative);
		result.assets.Add(uid, AssetSourceIndex::Source{ source.Value()->m_physicalPath, name, metadata, file.m_mount.m_kind });
		// Secondary assets (e.g. clips) share the primary model's source file.
		if (file.m_virtualPath == name + ".asset")
		{
			const auto existing = result.primary.Find(name);
			if (existing != result.primary.end() && result.assets[existing.Value()].mount == file.m_mount.m_kind)
			{
				diagnostic = "Duplicate asset path " + name;
				return false;
			}
			if (existing == result.primary.end() || file.m_mount.m_kind == EAssetMountKind::Workspace)
			{
				result.primary[name] = uid;
			}
		}
	}
	result.files = std::move(discovery.m_files);
	index = std::move(result);
	return true;
}
