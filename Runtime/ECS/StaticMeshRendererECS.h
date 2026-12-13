#pragma once
#include "Sailor.h"
#include "Engine/Object.h"
#include "ECS/ECS.h"
#include "Tasks/Scheduler.h"
#include "Components/Component.h"
#include "Math/Transform.h"
#include "Memory/Memory.h"
#include "RHI/SceneView.h"
#include "Memory/UniquePtr.hpp"
#include <optional>

namespace Sailor
{
	using WorldPtr = class World*;
	using GameObjectPtr = TObjectPtr<class GameObject>;
	class StaticMeshRendererData final : public ECS::TComponent
	{
	public:
#if defined(SAILOR_WEBGPU)
		uint32_t m_webSource = UINT32_MAX;
		uint32_t m_webObject = UINT32_MAX;
		Math::AABB m_webBounds;
		uint32_t m_webLods = 0;
#endif
		static constexpr uint32_t InvalidSkeletonOffset = (std::numeric_limits<uint32_t>::max)();

		SAILOR_API __forceinline TVector<MaterialPtr>& GetMaterials() { return m_materials; }

		SAILOR_API __forceinline const ModelPtr& GetModel() const { return m_model; }
		SAILOR_API __forceinline void SetModel(const ModelPtr& model)
		{
			m_model = model;
			m_bInvalidMeshIndexReported = false;
			if (!m_model)
			{
				m_materials.Clear();
			}
		}
		SAILOR_API __forceinline int32_t GetMeshIndex() const { return m_meshIndex; }
		SAILOR_API __forceinline void SetMeshIndex(int32_t meshIndex)
		{
			if (m_meshIndex != meshIndex)
			{
				m_meshIndex = meshIndex;
				m_bInvalidMeshIndexReported = false;
				MarkDirty();
			}
		}

		SAILOR_API __forceinline bool ShouldCastShadow() const { return true; }
		SAILOR_API __forceinline uint32_t GetSkeletonOffset() const { return m_skeletonOffset; }
		SAILOR_API uint32_t ResolveLod(float screenCoverage, uint32_t numAvailableLods) const;
		SAILOR_API void SetLodSettings(
			uint32_t minLod,
			uint32_t maxLod,
			const TVector<float>& screenCoverageThresholds);
		SAILOR_API static void NormalizeLodSettings(
			uint32_t minLod,
			uint32_t& maxLod,
			TVector<float>& screenCoverageThresholds);
	protected:

		ModelPtr m_model;
		TVector<MaterialPtr> m_materials;
		TVector<uint64_t> m_materialContentRevisions;
		RHI::RHIShadowCasterProxyPtr m_shadowCaster;
		uint32_t m_skeletonOffset = InvalidSkeletonOffset;
		int32_t m_meshIndex = -1;
		uint32_t m_minLod = 0u;
		uint32_t m_maxLod = 2u;
		TVector<float> m_screenCoverageThresholds{ 0.25f, 0.05f };
		bool m_bInvalidMeshIndexReported = false;

		friend class StaticMeshRendererECS;
	};

	class StaticMeshRendererECS : public ECS::TSystem<StaticMeshRendererECS, StaticMeshRendererData>
	{
	public:
#if defined(SAILOR_WEBGPU)
		const auto& GetMeshes() const { return m_components; }
		void SetPackagedInstance(size_t slot, const RHI::RHISceneInstanceRecord* record);
#endif

		SAILOR_API virtual void BeginPlay() override;
		SAILOR_API virtual void EndPlay() override;
		SAILOR_API virtual void Tick(float deltaTime) override;
		SAILOR_API void CopySceneView(RHI::RHISceneViewPtr& outProxies);
		void MarkDirty(GameObjectPtr owner);
		const RHI::RHIScenePtr& GetRHIScene() const { return m_rhiScene; }
		SAILOR_API uint64_t GetGlobalIlluminationContributorRevision()
			const noexcept;
		SAILOR_API uint64_t GetGlobalIlluminationGeometryRevision() const noexcept;

		virtual uint32_t GetOrder() const override { return 1000; }

	protected:
		enum class EPreparedProxyState : uint8_t
		{
			Unchanged,
			Remove,
			Pending,
			PendingMaterialVersion,
			MaterialVersionOnly,
			Stationary,
			Static
		};

		struct PreparedProxyUpdate
		{
			size_t m_componentIndex = ECS::InvalidIndex;
			EPreparedProxyState m_state = EPreparedProxyState::Remove;
			uint32_t m_skeletonOffset = StaticMeshRendererData::InvalidSkeletonOffset;
			std::optional<RHI::RHISceneViewProxy> m_staticProxy{};
			RHI::RHISceneInstanceUpdate m_sceneUpdate{};
			RHI::RHIShadowCasterProxyPtr m_shadowCaster{};
			RHI::SceneChangeMask m_changeMask = RHI::ToMask(RHI::ESceneChangeBit::None);
			bool m_bStateOnly = false;
			uint8_t m_spatialChangeMask = 0u;
		};

		struct PreparedProxyBatch
		{
			TVector<PreparedProxyUpdate> m_updates{};
			TVector<RHI::RHISceneInstanceUpdate> m_sceneUpdates{};
			bool m_bHasCustomDepthShadowCasters = false;
		};

		SAILOR_API virtual void OnComponentUnregistered(size_t index, StaticMeshRendererData& component) override;
		void PublishSceneVersion(uint8_t spatialChangeMask = 0x7u);

		struct CachedSpatialIndex
		{
			TSharedPtr<RHI::RHISceneSpatialIndex> m_index;
			RHI::RHISceneRecordRootPtr m_records;
			TVector<TWeakPtr<const RHI::RHISceneRecordPage>> m_sourcePages;
			uint64_t m_sceneRevision = 0u;
			EMobilityType m_mobility = EMobilityType::Static;
		};
		TVector<CachedSpatialIndex> m_spatialIndexCache;
		RHI::RHISpatialSceneVersionPtr m_publishedSceneVersion{};
		RHI::RHIScenePtr m_rhiScene{};
		TMap<size_t, RHI::RenderInstanceHandle> m_renderInstanceHandles{};
		uint64_t m_sceneVersionRevision = 0ull;
		uint64_t m_spatialRevision = 0ull;
		uint64_t m_shadowCastersRevision = 0ull;
		uint64_t m_lastMaterialContentRevision = 0;
		uint64_t m_lastReflectionProbeSpatialRevision = 0u;
		uint64_t m_giMaterialRevision = 0;
		TVector<PreparedProxyBatch> m_preparedBatchesScratch{};
		TVector<Tasks::ITaskPtr> m_prepareTasksScratch{};
		bool m_bHasCustomDepthShadowCasters = false;
		uint8_t m_pendingSpatialChangeMask = 0u;
		bool m_bHasPendingSceneChanges = false;
	};

	template class ECS::TSystem<StaticMeshRendererECS, StaticMeshRendererData>;
}
