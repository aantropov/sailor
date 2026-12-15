#pragma once
#include "Memory/ObjectPtr.hpp"
#include "AssetRegistry/AssetInfo.h"
#include "Memory/UniquePtr.hpp"
#include "Containers/ConcurrentMap.h"
#include "Tasks/Tasks.h"

namespace Sailor
{
	// Only factories importing source files subscribe to metadata changes.
	template<class T>
	struct TAssetSource : IAssetInfoHandlerListener
	{
		TAssetSource(T& factory, IAssetInfoHandler& handler) : m_factory(factory), m_handler(handler)
		{
			m_handler.Subscribe(this);
		}
		void Unsubscribe() { m_handler.Unsubscribe(this); }

		void OnUpdateAssetInfo(AssetInfoPtr info, bool expired) override { m_factory.OnUpdateAssetInfo(info, expired); }
		void OnImportAsset(AssetInfoPtr info) override { m_factory.OnImportAsset(info); }

		T& m_factory;
		IAssetInfoHandler& m_handler;
	};

	class IAssetFactory
	{
	public:

		virtual bool LoadAsset(FileId uid, TObjectPtr<Object>& out, bool bImmediate = true) = 0;

		// Main thread. UnloadAsset queues a request for CollectGarbage.
		// Force waits for current import work and returns false if a consumer still owns the asset.
		virtual bool UnloadAsset(FileId) { return false; }
		virtual bool UnloadAssetForce(FileId) { return false; }
	};
	class IUnloadableAssetFactory : public IAssetFactory
	{
	public:
		bool UnloadAsset(FileId uid) final
		{
			if (!uid)
			{
				return false;
			}
			m_pendingUnloads.AddUnique(uid);
			return true;
		}

		bool UnloadAssetForce(FileId uid) final
		{
			if (!UnloadAsset(uid) || !TryUnloadAsset(uid, true))
			{
				return false;
			}
			m_pendingUnloads.Remove(uid);
			return true;
		}

	protected:
		void CollectPendingUnloads()
		{
			m_pendingUnloads.RemoveAll([this](FileId uid) { return TryUnloadAsset(uid, false); });
		}

	private:
		virtual bool TryUnloadAsset(FileId uid, bool bForce) = 0;
		TVector<FileId> m_pendingUnloads;
	};

	// Use the load path's lock order, and wait and release retired objects outside the cache locks.
	template<typename T, typename CanUnload>
	bool TryUnloadCachedAsset(FileId uid, bool bForce,
		TConcurrentMap<FileId, Tasks::TaskPtr<TObjectPtr<T>>>& promises,
		TConcurrentMap<FileId, TObjectPtr<T>>& cache, CanUnload canUnload, TObjectPtr<T>& retired)
	{
		for (;;)
		{
			Tasks::TaskPtr<TObjectPtr<T>> inFlight;
			Tasks::TaskPtr<TObjectPtr<T>>* promise = nullptr;
			if (promises.Find_Lock(uid, promise) && *promise && !(*promise)->IsFinished())
			{
				inFlight = *promise;
			}
			else
			{
				promises.ForcelyRemove(uid);
				TObjectPtr<T>* asset = nullptr;
				const bool bUnloaded = !cache.Find_Lock(uid, asset) || !*asset || canUnload(*asset);
				if (bUnloaded && asset)
				{
					retired = std::move(*asset);
					cache.ForcelyRemove(uid);
				}
				cache.Unlock(uid);
				promises.Unlock(uid);
				return bUnloaded;
			}
			promises.Unlock(uid);
			if (!bForce)
			{
				return false;
			}
			inFlight->Wait();
		}
	}
}
