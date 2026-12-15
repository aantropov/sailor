#pragma once

#include "AssetRegistry/AssetMountDiscovery.h"
#include "AssetRegistry/FileId.h"

namespace Sailor
{
	// A read-only snapshot of authoring mounts. Packaging never imports missing
	// sidecars or mutates the editor's live registry.
	struct AssetSourceIndex
	{
		struct Source
		{
			std::filesystem::path path;
			std::string name;
			YAML::Node metadata;
			EAssetMountKind mount = EAssetMountKind::Workspace;
		};

		TMap<FileId, Source> assets;
		TMap<std::string, FileId> primary;
		TVector<AssetMountDiscoveredFile> files;
	};

	namespace AssetRegistryInternal
	{
		bool IsSafeVirtualPath(std::string_view path);
		bool ReadMetadataIdentity(const std::filesystem::path& metaPath, std::string& outFileId,
			std::string& outFilename, std::string& outAssetInfoType, std::string& outError, YAML::Node* document = nullptr);
	}
}
