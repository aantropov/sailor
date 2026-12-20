#include "AssetRegistry/AssetRegistry.h"
#include "Core/FileRevision.h"
#include "AssetRegistry/AssetRegistryInternal.h"
#include "AssetRegistry/AssetInfo.h"
#include "Core/Utils.h"

#include <filesystem>
#include <mutex>
#include <string>

using namespace Sailor;
using namespace Sailor::AssetRegistryInternal;
using namespace Sailor::Workspace;

bool AssetRegistry::UpdateAsset(const FileId& fileId, bool bReimport)
{
	TVector<AssetInfoPtr> affectedAssets;
	return UpdateAsset(fileId, affectedAssets, bReimport);
}

bool AssetRegistry::UpdateAsset(const FileId& fileId,
	TVector<AssetInfoPtr>& outAffectedAssets, bool bReimport)
{
	SAILOR_PROFILE_FUNCTION();
	outAffectedAssets.Clear();

	AssetInfoPtr targetAssetInfo = GetAssetInfoPtr_Internal(fileId);
	if (targetAssetInfo == nullptr)
	{
		SAILOR_LOG_ERROR("Cannot update an unregistered asset: %s", fileId.ToString().c_str());
		return false;
	}

	struct AssetExpirationState final
	{
		bool m_bMetadataExpired = false;
		bool m_bSourceExpired = false;
		bool m_bCacheExpired = false;
		bool m_bProcessingPending = false;

		explicit operator bool() const noexcept
		{
			return m_bMetadataExpired || m_bSourceExpired || m_bCacheExpired;
		}
	};

	auto getExpirationState = [this](AssetInfoPtr assetInfo)
	{
		AssetExpirationState result;
		if (assetInfo == nullptr)
		{
			return result;
		}

		result.m_bMetadataExpired = assetInfo->IsMetaExpired() || assetInfo->m_bPendingWasExpired;
		result.m_bSourceExpired = assetInfo->IsAssetExpired();
		// Acknowledgement updates the cache and removes the pending token together.
		std::lock_guard<std::mutex> lock(m_source->m_assetProcessingMutex);
		result.m_bCacheExpired = IsAssetExpired(assetInfo);
		auto processingState = m_source->m_assetProcessingStates.Find(assetInfo->GetFileId());
		if (processingState != m_source->m_assetProcessingStates.end() && !processingState.Value().m_bRejected)
		{
			const AssetProcessingToken& token = processingState.Value().m_token;
			FileRevision currentSourceRevision;
			result.m_bProcessingPending = token && token.m_fileId == assetInfo->GetFileId() &&
				PathKey(PathFromUtf8(token.m_sourcePath)) == PathKey(PathFromUtf8(assetInfo->GetAssetFilepath())) &&
				Utils::TryGetFileRevision(assetInfo->GetAssetFilepath(), currentSourceRevision) &&
				token.m_sourceRevision == currentSourceRevision &&
				assetInfo->m_importedSourceRevision == currentSourceRevision;
		}
		return result;
	};

	const std::string sharedSourcePath = PathKey(PathFromUtf8(targetAssetInfo->GetAssetFilepath()));
	const FileRevision initialTargetSourceRevision = targetAssetInfo->m_importedSourceRevision;
	auto& assetsToUpdate = outAffectedAssets;
	assetsToUpdate.Add(targetAssetInfo);
	bool bSharedSourceFamilyAdded = false;
	auto addSharedSourceFamily = [&]()
	{
		if (bSharedSourceFamilyAdded)
		{
			return;
		}

		bSharedSourceFamilyAdded = true;
		for (const auto& loadedAsset : m_loadedAssetInfo)
		{
			AssetInfoPtr assetInfo = *loadedAsset.m_second;
			if (assetInfo != nullptr && assetInfo != targetAssetInfo &&
				PathKey(PathFromUtf8(assetInfo->GetAssetFilepath())) == sharedSourcePath)
			{
				assetsToUpdate.Add(assetInfo);
			}
		}
	};

	bool bReloadedAny = false;
	bool bSucceeded = true;
	for (size_t index = 0; index < assetsToUpdate.Num(); ++index)
	{
		AssetInfoPtr assetInfo = assetsToUpdate[index];
		const AssetExpirationState expiration = getExpirationState(assetInfo);
		if (!expiration && !bReimport)
		{
			continue;
		}

		if (assetInfo == targetAssetInfo && (expiration.m_bSourceExpired || bReimport))
		{
			addSharedSourceFamily();
		}

		if (!bReimport && !expiration.m_bMetadataExpired && !expiration.m_bSourceExpired && expiration.m_bCacheExpired &&
			expiration.m_bProcessingPending)
		{
			continue;
		}

		IAssetInfoHandler* handler = GetAssetInfoHandler(*assetInfo);
		if (handler == nullptr || !handler->ReloadAssetInfo(assetInfo, false, false))
		{
			SAILOR_LOG_ERROR("Asset update failed; preserving the previous live asset where possible: %s",
				assetInfo->GetMetaFilepath().c_str());
			bSucceeded = false;
			break;
		}

		handler->NotifyUpdateAssetInfo(assetInfo, bReimport);
		CacheAsset(assetInfo);
		bReloadedAny = true;
		if (assetInfo == targetAssetInfo && assetInfo->m_importedSourceRevision != initialTargetSourceRevision)
		{
			addSharedSourceFamily();
		}
	}

	for (AssetInfoPtr assetInfo : assetsToUpdate)
	{
		if (!bSucceeded)
		{
			break;
		}

		const AssetExpirationState expiration = getExpirationState(assetInfo);
		if (expiration.m_bMetadataExpired || expiration.m_bSourceExpired ||
			(expiration.m_bCacheExpired && !expiration.m_bProcessingPending))
		{
			SAILOR_LOG_ERROR("Asset changed while its targeted update was being committed: %s",
				assetInfo->GetAssetFilepath().c_str());
			bSucceeded = false;
		}
	}

	std::lock_guard<std::mutex> lock(m_source->m_assetProcessingMutex);
	const bool bCacheSaved = !bReloadedAny || m_source->m_bCollectScanProcessingTasks || m_source->m_assetCache.SaveCache();
	return bSucceeded && bCacheSaved;
}

bool AssetRegistry::CompleteAssetUpdate(const TVector<AssetInfoPtr>& affectedAssets) const
{
	for (const AssetInfoPtr info : affectedAssets)
	{
		if (info->IsMetaExpired() || info->IsAssetExpired() || IsAssetExpired(info))
		{
			return false;
		}
	}
	return !affectedAssets.IsEmpty();
}

bool AssetRegistry::CanReuseSecondaryAssetId(const FileId& fileId,
	const std::string& assetInfoType,
	const std::filesystem::path& sourcePath,
	std::filesystem::path& inOutMetadataPath) const
{
	std::filesystem::path metadataPath;
	const auto loaded = m_loadedAssetInfo.Find(fileId);
	if (loaded != m_loadedAssetInfo.end())
	{
		const AssetInfoPtr info = loaded.Value();
		if (info == nullptr || (!assetInfoType.empty() && info->GetAssetInfoType() != assetInfoType) ||
			PathKey(PathFromUtf8(info->GetAssetFilepath())) != PathKey(sourcePath))
		{
			return false;
		}
		metadataPath = PathFromUtf8(info->GetMetaFilepath());
	}
	else
	{
		std::lock_guard<std::recursive_mutex> lock(m_source->m_lazyAssetInfoMutex);
		const auto lazy = m_source->m_lazyAssetInfos.Find(fileId);
		if (lazy == m_source->m_lazyAssetInfos.end())
		{
			return true;
		}
		const Source::LazyAssetInfoRecord& record = lazy.Value();
		if ((!assetInfoType.empty() && record.m_assetInfoType != assetInfoType) || PathKey(PathFromUtf8(record.m_sourcePath)) != PathKey(sourcePath))
		{
			return false;
		}
		metadataPath = PathFromUtf8(record.m_sourcePath).parent_path() / PathFromUtf8(record.m_metadataFilename);
	}

	const auto relativeMetadataPath = PathFromUtf8(PathKey(metadataPath)).lexically_relative(
		PathFromUtf8(PathKey(m_workspaceContext.GetContent())));
	std::filesystem::path writablePath;
	if (!ResolveWorkspaceContentPathForWrite(PathToUtf8(relativeMetadataPath), writablePath))
	{
		return false;
	}
	inOutMetadataPath = std::move(writablePath);
	return true;
}

FileId AssetRegistry::RegisterGeneratedSecondaryAssetInfo(const std::filesystem::path& metadataPath)
{
	if (m_scheduler != nullptr && !m_scheduler->IsMainThread())
	{
		SAILOR_LOG_ERROR("Generated secondary asset metadata may only be registered from the main thread: %s",
			PathToUtf8(metadataPath).c_str());
		return FileId::Invalid;
	}

	std::error_code pathError;
	const std::filesystem::path canonicalMetadataPath = std::filesystem::weakly_canonical(metadataPath, pathError);
	if (pathError || !std::filesystem::is_regular_file(canonicalMetadataPath, pathError) || pathError)
	{
		SAILOR_LOG_ERROR(
			"Generated secondary asset metadata is not a regular file: %s", PathToUtf8(metadataPath).c_str());
		return FileId::Invalid;
	}

	const AssetMountDescriptor* metadataMount = nullptr;
	for (const AssetMountDescriptor& mount : m_source->m_contentMounts)
	{
		if (mount.m_kind == EAssetMountKind::Workspace && mount.m_bWritable &&
			IsInside(mount.m_root, canonicalMetadataPath))
		{
			metadataMount = &mount;
			break;
		}
	}
	if (metadataMount == nullptr)
	{
		SAILOR_LOG_ERROR("Generated secondary asset metadata must be inside the writable workspace Content mount: %s",
			PathToUtf8(canonicalMetadataPath).c_str());
		return FileId::Invalid;
	}

	std::string fileIdString;
	std::string filename;
	std::string assetInfoType;
	std::string metadataError;
	if (!ReadMetadataIdentity(canonicalMetadataPath, fileIdString, filename, assetInfoType, metadataError))
	{
		SAILOR_LOG_ERROR("Cannot register generated secondary asset metadata '%s': %s.",
			PathToUtf8(canonicalMetadataPath).c_str(),
			metadataError.c_str());
		return FileId::Invalid;
	}

	pathError.clear();
	const std::filesystem::path canonicalSourcePath =
		std::filesystem::weakly_canonical(canonicalMetadataPath.parent_path() / PathFromUtf8(filename), pathError);
	if (pathError || !std::filesystem::is_regular_file(canonicalSourcePath, pathError) || pathError ||
		!IsInside(metadataMount->m_root, canonicalSourcePath))
	{
		SAILOR_LOG_ERROR("Generated secondary asset metadata '%s' references an invalid source '%s'.",
			PathToUtf8(canonicalMetadataPath).c_str(),
			filename.c_str());
		return FileId::Invalid;
	}

	const FileId expectedFileId = ParseFileId(fileIdString);
	if (!expectedFileId)
	{
		SAILOR_LOG_ERROR("Generated secondary asset metadata contains an invalid FileId: %s",
			PathToUtf8(canonicalMetadataPath).c_str());
		return FileId::Invalid;
	}
	std::filesystem::path ownedMetadataPath = canonicalMetadataPath;
	if (!CanReuseSecondaryAssetId(expectedFileId, assetInfoType, canonicalSourcePath, ownedMetadataPath) ||
		PathKey(ownedMetadataPath) != PathKey(canonicalMetadataPath))
	{
		SAILOR_LOG_ERROR("Generated secondary asset metadata '%s' collides with an active FileId.",
			PathToUtf8(canonicalMetadataPath).c_str());
		return FileId::Invalid;
	}

	auto existingAssetInfo = m_loadedAssetInfo.Find(expectedFileId);
	if (existingAssetInfo != m_loadedAssetInfo.end())
	{
		AssetInfoPtr existingInfo = existingAssetInfo.Value();
		// A caller may have atomically replaced the metadata within the same
		// filesystem timestamp tick. Always reload this explicit registration.
		IAssetInfoHandler* existingHandler = existingInfo->GetAssetInfoType() == "Sailor::AnimationAssetInfo"
			? GetAssetInfoHandler("anim") : existingInfo->GetHandler();
		const bool bHadPendingUpdate = existingInfo->m_bPendingUpdateNotification;
		const bool bHadPendingWasExpired = existingInfo->m_bPendingWasExpired;
		const bool bHadPendingImport = existingInfo->m_bPendingImportNotification;
		if (existingHandler == nullptr || !existingHandler->ReloadAssetInfo(existingInfo, false, false))
		{
			SAILOR_LOG_ERROR("Cannot refresh generated secondary asset metadata: %s",
				PathToUtf8(canonicalMetadataPath).c_str());
			return FileId::Invalid;
		}
		existingInfo->m_bPendingUpdateNotification = bHadPendingUpdate;
		existingInfo->m_bPendingWasExpired = bHadPendingWasExpired;
		existingInfo->m_bPendingImportNotification = bHadPendingImport;
		return expectedFileId;
	}

	for (const auto& loadedAsset : m_loadedAssetInfo)
	{
		if (loadedAsset.m_second != nullptr && *loadedAsset.m_second != nullptr &&
			PathKey(PathFromUtf8((*loadedAsset.m_second)->GetMetaFilepath())) == PathKey(canonicalMetadataPath))
		{
			SAILOR_LOG_ERROR("Generated secondary asset metadata path is already registered with another FileId: %s",
				PathToUtf8(canonicalMetadataPath).c_str());
			return FileId::Invalid;
		}
	}

	const std::string virtualMetadataPath =
		PathToUtf8(canonicalMetadataPath.lexically_relative(metadataMount->m_root));
	if (!IsSafeVirtualPath(virtualMetadataPath))
	{
		SAILOR_LOG_ERROR(
			"Generated secondary asset metadata has an unsafe virtual path: %s", virtualMetadataPath.c_str());
		return FileId::Invalid;
	}

	const std::string handlerPath = PathToUtf8(PathFromUtf8(virtualMetadataPath).replace_extension());
	IAssetInfoHandler* handler = GetAssetInfoHandler(Extension(handlerPath), assetInfoType, false);
	if (handler == nullptr)
	{
		SAILOR_LOG_ERROR("Cannot find an asset info handler for generated metadata: %s",
			PathToUtf8(canonicalMetadataPath).c_str());
		return FileId::Invalid;
	}

	AssetInfoPtr assetInfo = handler->LoadAssetInfo(PathToUtf8(canonicalMetadataPath),
		virtualMetadataPath,
		metadataMount->m_kind,
		metadataMount->m_bWritable,
		false,
		false);
	if (assetInfo == nullptr || assetInfo->GetFileId() != expectedFileId ||
		PathKey(PathFromUtf8(assetInfo->GetMetaFilepath())) != PathKey(canonicalMetadataPath) ||
		PathKey(PathFromUtf8(assetInfo->GetAssetFilepath())) != PathKey(canonicalSourcePath))
	{
		delete assetInfo;
		SAILOR_LOG_ERROR("Generated secondary asset metadata failed identity or path validation: %s",
			PathToUtf8(canonicalMetadataPath).c_str());
		return FileId::Invalid;
	}

	assetInfo->m_bPendingUpdateNotification = false;
	assetInfo->m_bPendingWasExpired = false;
	assetInfo->m_bPendingImportNotification = false;
	m_loadedAssetInfo[expectedFileId] = assetInfo;
	return expectedFileId;
}
