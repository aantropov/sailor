#include "WorldPrefabImporter.h"
#include "AssetRegistry/AssetRegistry.h"
#include "Core/LogMacros.h"

using namespace Sailor;

Tasks::TaskPtr<WorldPrefabPtr> WorldPrefabImporter::LoadWorld(FileId uid, WorldPrefabPtr& outWorldPrefab)
{
	SAILOR_PROFILE_FUNCTION();

	// Check promises first
	auto& promise = m_promises.At_Lock(uid, nullptr);
	auto& loadedWorldPrefab = m_loadedWorldPrefabs.At_Lock(uid, WorldPrefabPtr());

	// Check loaded assets
	if (loadedWorldPrefab)
	{
		if (promise && !promise->IsFinished())
		{
			outWorldPrefab = loadedWorldPrefab;
			auto res = promise;

			m_loadedWorldPrefabs.Unlock(uid);
			m_promises.Unlock(uid);

			return res;
		}

		if (loadedWorldPrefab->IsReady())
		{
			outWorldPrefab = loadedWorldPrefab;
			auto res = Tasks::TaskPtr<WorldPrefabPtr>::Make(outWorldPrefab);

			m_loadedWorldPrefabs.Unlock(uid);
			m_promises.Unlock(uid);

			return res;
		}

		loadedWorldPrefab = nullptr;
		promise = nullptr;
	}

	// There is no promise, we need to load WorldPrefab
	if (WorldPrefabAssetInfoPtr assetInfo = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<WorldPrefabAssetInfoPtr>(uid))
	{
		SAILOR_PROFILE_TEXT(assetInfo->GetAssetFilepath());

		WorldPrefabPtr pWorldPrefab = WorldPrefabPtr::Make(m_allocator, uid);

		promise = Tasks::CreateTaskWithResult<WorldPrefabPtr>("Load WorldPrefab"_h,
			[pWorldPrefab, assetInfo]() mutable
			{
				std::string text;
				AssetRegistry::ReadTextFile(assetInfo->GetAssetFilepath(), text);
				if (!pWorldPrefab->LoadText(text))
				{
					SAILOR_LOG_ERROR("Cannot load world '%s': %s.", assetInfo->GetAssetFilepath().c_str(),
						pWorldPrefab->GetLoadDiagnostic().c_str());
				}

				return pWorldPrefab;
			}, EThreadType::Worker);

		outWorldPrefab = loadedWorldPrefab = pWorldPrefab;
		promise->Run();

		m_loadedWorldPrefabs.Unlock(uid);
		m_promises.Unlock(uid);

		return promise;
	}

	outWorldPrefab = nullptr;
	m_loadedWorldPrefabs.Unlock(uid);
	m_promises.Unlock(uid);

	return Tasks::TaskPtr<WorldPrefabPtr>();
}

void WorldPrefabImporter::CollectGarbage()
{
	m_promises.LockAll();
	for (const auto& id : m_promises.GetKeys())
	{
		Tasks::TaskPtr<WorldPrefabPtr>* promise = nullptr;
		if (m_promises.Find(id, promise) && (!*promise || (*promise)->IsFinished()))
		{
			m_promises.ForcelyRemove(id);
		}
	}
	m_promises.UnlockAll();
	CollectPendingUnloads();
}

bool WorldPrefabImporter::TryUnloadAsset(FileId uid, bool bForce)
{
	WorldPrefabPtr retired;
	return TryUnloadCachedAsset(uid, bForce, m_promises, m_loadedWorldPrefabs,
		[](const WorldPrefabPtr& world) { return world.GetNumRetainedReferences() == 1; }, retired);
}
