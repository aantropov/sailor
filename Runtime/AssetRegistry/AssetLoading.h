#pragma once

#include "AssetRegistry/AssetFactory.h"
#include "AssetRegistry/AssetRegistry.h"

namespace Sailor::AssetRegistryInternal
{
	template<class T>
	void CollectFinishedLoads(TConcurrentMap<FileId, Tasks::TaskPtr<T>>& promises)
	{
		// Check and retire the same attempt. A retry may already have replaced it.
		promises.LockAll();
		for (const auto& id : promises.GetKeys())
		{
			Tasks::TaskPtr<T>* task = nullptr;
			if (promises.Find(id, task) && (!*task || (*task)->IsFinished()))
			{
				promises.ForcelyRemove(id);
			}
		}
		promises.UnlockAll();
	}

	// Prefabs and worlds publish only validated documents. A failed handle stays
	// unchanged for its callers while the next request creates a fresh one.
	template<class InfoPtr, class T, class Parse>
	Tasks::TaskPtr<T> LoadPrefabDocument(FileId id, T& out, const Memory::ObjectAllocatorPtr& allocator,
		TConcurrentMap<FileId, Tasks::TaskPtr<T>>& promises, TConcurrentMap<FileId, T>& cache,
		StringHash name, Parse parse)
	{
		auto& pending = promises.At_Lock(id, nullptr);
		auto& cached = cache.At_Lock(id, T{});
		Tasks::TaskPtr<T> task;
		if (cached && pending && !pending->IsFinished())
		{
			task = pending;
		}
		else if (cached && cached->IsReady())
		{
			task = Tasks::TaskPtr<T>::Make(cached);
		}
		else if (auto* info = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<InfoPtr>(id))
		{
			SAILOR_PROFILE_TEXT(info->GetAssetFilepath());
			cached = T::Make(allocator, id);
			task = Tasks::CreateTaskWithResult<T>(name, [asset = cached, path = info->GetAssetFilepath(), parse]() mutable
				{
					std::string text;
					AssetRegistry::ReadTextFile(path, text);
					parse(asset, path, text);
					return asset;
				});
			pending = task;
			task->Run();
		}
		out = task ? cached : T{};
		if (!task)
		{
			cache.ForcelyRemove(id);
			promises.ForcelyRemove(id);
		}
		cache.Unlock(id);
		promises.Unlock(id);
		return task;
	}
}
