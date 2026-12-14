#include "WorldPrefabImporter.h"
#include "AssetRegistry/AssetLoading.h"
#include "Core/LogMacros.h"

using namespace Sailor;

Tasks::TaskPtr<WorldPrefabPtr> WorldPrefabImporter::LoadWorld(FileId uid, WorldPrefabPtr& outWorldPrefab)
{
	SAILOR_PROFILE_FUNCTION();
	return AssetRegistryInternal::LoadPrefabDocument<WorldPrefabAssetInfoPtr>(
		uid, outWorldPrefab, m_allocator, m_promises, m_loadedWorldPrefabs, "Load WorldPrefab"_h,
		[](WorldPrefabPtr& world, const std::string& path, const std::string& text)
		{
			if (!world->LoadText(text))
			{
				SAILOR_LOG_ERROR("Cannot load world '%s': %s.", path.c_str(), world->GetLoadDiagnostic().c_str());
			}
		});
}

void WorldPrefabImporter::CollectGarbage()
{
	AssetRegistryInternal::CollectFinishedLoads(m_promises);
	CollectPendingUnloads();
}

bool WorldPrefabImporter::TryUnloadAsset(FileId uid, bool bForce)
{
	WorldPrefabPtr retired;
	return TryUnloadCachedAsset(uid, bForce, m_promises, m_loadedWorldPrefabs,
		[](const WorldPrefabPtr& world) { return world.GetNumRetainedReferences() == 1; }, retired);
}
