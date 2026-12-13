#pragma once

#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/AssetCache.h"
#include <mutex>

#include <atomic>
#include <filesystem>
#include <string>

namespace Sailor
{
	class AssetScanSourceRevisionCache;

	struct AssetRegistry::Source
	{
		TMap<std::string, FileId> m_physicalFileIds;
		TVector<AssetMountDescriptor> m_contentMounts;
		TMap<std::string, AssetReadLocation> m_contentFileWinners;
		TVector<IAssetRegistryContentListener*> m_contentListeners;
		struct LazyAssetInfoRecord final
		{
			std::string m_sourcePath;
			FileRevision m_sourceRevision{};
			std::string m_metadataFilename;
			FileRevision m_metadataRevision{};
			std::string m_assetInfoType;
		};
		mutable std::recursive_mutex m_lazyAssetInfoMutex;
		mutable TMap<FileId, LazyAssetInfoRecord> m_lazyAssetInfos;
		struct AssetProcessingState final
		{
			AssetProcessingToken m_token;
			std::string m_metadataFilename;
			std::string m_assetInfoType;
			bool m_bRejected = false;
			FileRevision m_completedMetadataRevision{};
		};
		std::mutex m_assetProcessingMutex;
		TMap<FileId, AssetProcessingState> m_assetProcessingStates;
		TSet<FileId> m_pendingAssetUpdates;
		TVector<Tasks::TaskPtr<bool>> m_scanProcessingTasks;
		TSet<FileId> m_scanInvalidatedAssets;
		bool m_bCollectScanProcessingTasks = false;
		bool m_bScanProcessingActive = false;
		bool m_bScanProcessingFailed = false;

		AssetCache m_assetCache;
	};
}

namespace Sailor::AssetRegistryInternal
{
	extern std::atomic<uint64_t> g_nextAssetProcessingGeneration;
	extern thread_local AssetScanSourceRevisionCache* g_activeSourceRevisionCache;

	struct StagedAssetRecord final
	{
		AssetMountCandidate m_candidate;
		std::filesystem::path m_assetPath;
		std::filesystem::path m_metaPath;
		std::string m_assetVirtualPath;
		std::string m_metaVirtualPath;
		std::string m_assetInfoType;
		bool m_bPrimary = false;
		bool m_bMetadataInvalid = false;
	};

	struct PendingAssetNotification final
	{
		IAssetInfoHandler* m_handler = nullptr;
		AssetInfoPtr m_assetInfo = nullptr;
		bool m_bImported = false;
		bool m_bNotifyUpdate = true;
	};

	struct ImportedMetadata final
	{
		IAssetInfoHandler* m_handler = nullptr;
		AssetInfoPtr m_assetInfo = nullptr;
	};

	std::string AsFolderPath(const std::filesystem::path& path);
	std::string Lowercase(std::string value);
	std::string PathKey(const std::filesystem::path& path);
	std::string VirtualPathKey(std::string path);
	bool IsSafeVirtualPath(std::string_view path);
	bool IsInside(const std::filesystem::path& root, const std::filesystem::path& candidate);
	std::string MountFileKey(const AssetMountDescriptor& mount, const std::string& virtualPath);
	std::string Extension(std::string_view path);
	std::string HandlerExtension(const StagedAssetRecord& record);
	bool CandidateMatches(const AssetMountCandidate* winner, const AssetMountCandidate& candidate);
	bool SameEffectiveContent(const AssetRegistry::AssetReadLocation& left,
		const AssetRegistry::AssetReadLocation& right);
	bool ReadMetadataIdentity(const std::filesystem::path& metaPath,
		std::string& outFileId,
		std::string& outFilename,
		std::string& outAssetInfoType,
		std::string& outError);
	FileId ParseFileId(std::string_view value);
	void DeleteAssetInfos(TMap<FileId, AssetInfoPtr>& assetInfos);
}
