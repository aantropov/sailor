#include "AssetRegistry/AssetRegistry.h"
#include "Core/FileRevision.h"
#include "AssetRegistry/AssetRegistryInternal.h"

#include "AssetRegistry/AssetInfo.h"
#include "AssetRegistry/Prefab/PrefabAssetInfo.h"
#include "Core/Utils.h"
#include "Tasks/Scheduler.h"

#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>

using namespace Sailor;
using namespace Sailor::AssetRegistryInternal;
using namespace Sailor::Workspace;

bool Sailor::g_bUseLazyAssetInfoLoading = false;

#if defined(SAILOR_FILE_IO_TEST_HOOKS)
namespace
{
	thread_local AssetRegistry::TextReadObserver g_textReadObserver;
}

uint64_t AssetRegistry::TakeManifestWritesForTests()
{
	return m_source->m_assetCache.TakeManifestWriteCountForTests();
}

AssetRegistry::TextReadObserver AssetRegistry::ExchangeTextReadObserverForTests(TextReadObserver observer)
{
	auto previous = std::move(g_textReadObserver);
	g_textReadObserver = std::move(observer);
	return previous;
}

void AssetRegistry::NotifyTextReadForTests(const std::filesystem::path& path)
{
	if (g_textReadObserver) g_textReadObserver(path);
}
#endif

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

AssetRegistry::AssetRegistry() : AssetRegistry(App::GetWorkspaceContext(), App::GetSubmodule<Tasks::Scheduler>())
{
}

AssetRegistry::AssetRegistry(const Workspace::WorkspaceContext& workspaceContext)
	: AssetRegistry(workspaceContext, App::GetSubmodule<Tasks::Scheduler>())
{
}

AssetRegistry::AssetRegistry(const Workspace::WorkspaceContext& workspaceContext, Tasks::Scheduler* scheduler)
	: m_workspaceContext(workspaceContext), m_source(TUniquePtr<Source>::Make()), m_scheduler(scheduler)
{
	m_source->m_contentMounts = {AssetMountDescriptor{m_workspaceContext.GetEngineContent(), EAssetMountKind::Engine, 0, false},
		AssetMountDescriptor{m_workspaceContext.GetContent(), EAssetMountKind::Workspace, 100,
			!m_workspaceContext.IsPackaged() && !FileSystem::IsReadOnly(m_workspaceContext.GetContent())}};
	m_source->m_assetCache.Initialize(m_workspaceContext);
}

bool AssetRegistry::IsAssetExpired(const AssetInfoPtr info) const
{
	return m_source->m_assetCache.IsExpired(info);
}

bool AssetRegistry::ResolveContentFile(std::string_view virtualPath, AssetReadLocation& outLocation) const
{
	if (!IsSafeVirtualPath(virtualPath))
	{
		return false;
	}

	const auto winner = m_source->m_contentFileWinners.Find(VirtualPathKey(std::string(virtualPath)));
	if (winner == m_source->m_contentFileWinners.end())
	{
		return false;
	}
	outLocation = winner.Value();
	return true;
}

bool AssetRegistry::GetContentFileModificationTime(std::string_view virtualPath, std::time_t& outTimestamp) const
{
	AssetReadLocation location;
	if (!ResolveContentFile(virtualPath, location))
	{
		return false;
	}
	outTimestamp = Utils::GetFileModificationTime(PathToUtf8(location.m_physicalPath));
	return true;
}

bool AssetRegistry::ResolveWorkspaceContentPathForWrite(std::string_view virtualPath,
	std::filesystem::path& outPath) const
{
	if (!IsSafeVirtualPath(virtualPath) || m_workspaceContext.IsPackaged() ||
		FileSystem::IsReadOnly(m_workspaceContext.GetContent()))
	{
		return false;
	}

	std::error_code error;
	const std::filesystem::path root = m_workspaceContext.GetContent();
	outPath = std::filesystem::weakly_canonical(root / PathFromUtf8(virtualPath), error);
	return !error && IsInside(root, outPath);
}

IAssetInfoHandler* AssetRegistry::GetAssetInfoHandler(const AssetInfo& info) const
{
	auto path = PathFromUtf8(info.GetMetaFilepath());
	path.replace_extension();
	return GetAssetInfoHandler(Extension(PathToUtf8(path)), info.GetAssetInfoType(),
		PathKey(path) == PathKey(PathFromUtf8(info.GetAssetFilepath())));
}

void AssetRegistry::SubscribeContentChanges(IAssetRegistryContentListener* listener)
{
	if (listener != nullptr && !m_source->m_contentListeners.Contains(listener))
	{
		m_source->m_contentListeners.Add(listener);
	}
}

void AssetRegistry::UnsubscribeContentChanges(IAssetRegistryContentListener* listener)
{
	m_source->m_contentListeners.Remove(listener);
}

std::string AssetRegistry::GetMetaFilePath(std::string_view assetFilepath)
{
	return std::string(assetFilepath) + "." + MetaFileExtension;
}

AssetRegistry::~AssetRegistry()
{
	m_source->m_assetCache.Shutdown();
	DeleteAssetInfos(m_loadedAssetInfo);
}
