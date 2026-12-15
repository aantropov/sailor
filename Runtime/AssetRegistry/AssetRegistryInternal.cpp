#include "Platform/FileSystem.h"
#include "AssetRegistry/AssetRegistryInternal.h"

#include "AssetRegistry/AssetScanSourceRevisionCache.h"
#include "Core/Utils.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <utility>

#include <yaml-cpp/yaml.h>

namespace Sailor::AssetRegistryInternal
{
	using namespace Workspace;
	std::atomic<uint64_t> g_nextAssetProcessingGeneration = 0;
	thread_local AssetScanSourceRevisionCache* g_activeSourceRevisionCache = nullptr;

	std::string PathKey(const std::filesystem::path& path)
	{
		std::string value = PathToUtf8(path.lexically_normal());
#if defined(_WIN32)
		value = Lowercase(std::move(value));
#endif
		while (value.size() > 1 && value.back() == '/')
		{
			value.pop_back();
		}
		return value;
	}

	std::string VirtualPathKey(std::string path)
	{
		std::replace(path.begin(), path.end(), '\\', '/');
		while (path.rfind("./", 0) == 0)
		{
			path.erase(0, 2);
		}
		while (!path.empty() && path.front() == '/')
		{
			path.erase(path.begin());
		}
#if defined(_WIN32)
		path = Lowercase(std::move(path));
#endif
		return path;
	}

	bool IsInside(const std::filesystem::path& root, const std::filesystem::path& candidate)
	{
		const std::string rootKey = PathKey(root);
		const std::string candidateKey = PathKey(candidate);
		return candidateKey == rootKey ||
			   (candidateKey.size() > rootKey.size() && candidateKey.compare(0, rootKey.size(), rootKey) == 0 &&
				   candidateKey[rootKey.size()] == '/');
	}

	std::string MountFileKey(const AssetMountDescriptor& mount, const std::string& virtualPath)
	{
		return PathKey(mount.m_root) + "\n" + VirtualPathKey(virtualPath);
	}

	std::string Extension(std::string_view path)
	{
		return Lowercase(Utils::GetFileExtension(path));
	}

	std::string HandlerExtension(const StagedAssetRecord& record)
	{
		if (record.m_bPrimary)
		{
			return Extension(record.m_assetVirtualPath);
		}

		return Extension(PathToUtf8(PathFromUtf8(record.m_metaVirtualPath).replace_extension()));
	}

	bool CandidateMatches(const AssetMountCandidate* winner, const AssetMountCandidate& candidate)
	{
		return winner != nullptr && PathKey(winner->m_physicalPath) == PathKey(candidate.m_physicalPath) &&
			   VirtualPathKey(winner->m_virtualPath) == VirtualPathKey(candidate.m_virtualPath) &&
			   winner->m_fileId == candidate.m_fileId;
	}

	bool SameEffectiveContent(const AssetRegistry::AssetReadLocation& left,
		const AssetRegistry::AssetReadLocation& right)
	{
		return PathKey(left.m_physicalPath) == PathKey(right.m_physicalPath) &&
			   VirtualPathKey(left.m_virtualPath) == VirtualPathKey(right.m_virtualPath) &&
			   left.m_mountKind == right.m_mountKind && left.m_revision == right.m_revision;
	}

	FileId ParseFileId(std::string_view value)
	{
		FileId fileId;
		fileId.Deserialize(YAML::Node(value));
		return fileId;
	}

	void DeleteAssetInfos(TMap<FileId, AssetInfoPtr>& assetInfos)
	{
		for (const auto& assetInfo : assetInfos)
		{
			delete *assetInfo.m_second;
		}
		assetInfos.Clear();
	}

}
