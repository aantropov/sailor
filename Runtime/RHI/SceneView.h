#pragma once
#include "Core/Defines.h"
#include "Memory/Memory.h"
#include "Memory/WeakPtr.hpp"
#include "Containers/Octree.h"
#include "Engine/Types.h"
#include "RHI/Mesh.h"
#include "RHI/Material.h"
#include "RHI/RenderDebugView.h"
#include "RHI/RenderSubmission.h"
#include "RHI/Scene.h"
#include "RHI/MotionHistory.h"
#include "RHI/Lighting.h"
#include "RHI/Reflections.h"
#include "RHI/GlobalIllumination.h"
#include "ECS/CameraECS.h"
#include "Math/Math.h"
#include "Raytracing/LightingModel.h"
#include "Raytracing/PathTracer.h"

#include <limits>
#include <optional>

namespace Sailor::RHI
{
	SAILOR_API void NormalizeTextureSamplers(TVector<uint32_t>& textures);

	SAILOR_API float CalculateScreenCoverage(
		const Math::AABB& worldBounds,
		const glm::mat4& viewMatrix,
		const glm::mat4& projectionMatrix);

	enum class EShadowType : uint32_t
	{
		None = 0,
		PCF,
		EVSM
	};

	struct RHIShadowMeshProxy
	{
		RHIMeshPtr m_mesh{};
		glm::mat4 m_localMatrix{ 1.0f };
		size_t m_renderQueueTag{};
		glm::vec4 m_baseColorFactor{ 1.0f };
		float m_alphaCutoff = 0.5f;
		uint32_t m_baseColorSampler = 0;
		float m_maxCameraDistance = (std::numeric_limits<float>::max)();
		RHIMaterialPtr m_customDepthMaterial{};
		ShaderSetPtr m_customDepthShader{};
		TVector<uint32_t> m_materialTextureSamplers{};
	};

	struct RHILodPolicy
	{
		bool m_bEnabled = false;
		// Distance thresholds may be authored for a particular quality bias.
		// No reference means absolute distances, independent of the preset.
		std::optional<int32_t> m_lodBiasReference{ 0 };
		uint32_t m_minLod = 0u;
		uint32_t m_maxLod = 2u;
		TVector<float> m_screenCoverageThresholds{ 0.25f, 0.05f };
		TVector<float> m_cameraDistanceThresholds{};
		float m_maxCameraDistance = (std::numeric_limits<float>::infinity)();

		bool operator==(const RHILodPolicy&) const = default;
		int32_t RelativeLodBias(int32_t qualityBias) const
		{
			return m_lodBiasReference ? qualityBias - *m_lodBiasReference : 0;
		}
		void SetDistanceLods(const TVector<float>& distances, uint32_t levels)
		{
			m_bEnabled = levels > 1;
			m_maxLod = levels ? levels - 1 : 0;
			m_cameraDistanceThresholds = distances;
			if (m_cameraDistanceThresholds.Num() > m_maxLod)
			{
				m_cameraDistanceThresholds.Resize(m_maxLod);
			}
		}

		struct Metrics
		{
			float m_coverage;
			float m_distance;
		};

		SAILOR_API Metrics Measure(const Math::AABB& bounds, const glm::vec3& position,
			const glm::mat4& view, const glm::mat4& projection) const;
		uint32_t Resolve(Metrics metrics, uint32_t numAvailableLods) const
		{
			return Resolve(metrics.m_coverage, metrics.m_distance, numAvailableLods);
		}
		SAILOR_API uint32_t Resolve(float screenCoverage, uint32_t numAvailableLods) const;
		SAILOR_API uint32_t Resolve(
			float screenCoverage,
			float cameraDistance,
			uint32_t numAvailableLods) const;
	};

	struct RHIShadowCasterProxy
	{
		TVector<RHIShadowMeshProxy> m_meshes{};
	};

	using RHIShadowCasterProxyPtr = TSharedPtr<const RHIShadowCasterProxy>;

	/**
	 * Immutable topology shared by every instance of one landscape vegetation
	 * profile. Instance transforms are stored once; mesh/material metadata stays
	 * per profile mesh instead of being repeated instance x mesh.
	 */
	struct RHIInstancedMeshGroup
	{
		TVector<glm::mat4> m_instanceTransforms{};
		TVector<int32_t> m_instanceLodBiases{};
		TVector<float> m_instanceCullDistanceScales{};
		TVector<float> m_instanceShadowDistanceScales{};
		TVector<RHIMeshPtr> m_meshes{};
		TVector<glm::mat4> m_meshTransforms{};
		TVector<RHIMaterialPtr> m_materials{};
		TVector<ShaderSetPtr> m_sourceMaterialShaders{};
		TVector<size_t> m_renderQueueTags{};
		TVector<glm::vec4> m_baseColorFactors{};
		TVector<uint32_t> m_baseColorSamplers{};
		TVector<float> m_alphaCutoffs{};
		TVector<TVector<uint32_t>> m_materialTextureSamplers{};
		bool m_bCastShadows = false;
		bool m_preserveLodsForShadows = false;
		float m_maxShadowDistance = (std::numeric_limits<float>::max)();
	};

	struct RHILightProxy
	{
		uint32_t m_index = 0;
		float m_distanceToCamera{};
		EShadowType m_shadowType = EShadowType::None;
		glm::mat4 m_lightMatrix{};
		Math::Transform m_cameraTransform{};
		Math::Transform m_lightTransform{};

		SAILOR_API bool operator<(const RHILightProxy& rhs) const { return m_distanceToCamera < rhs.m_distanceToCamera; }
	};

	struct RHISceneViewProxy
	{
		TVector<RHIMeshPtr> m_meshes;
		// Mesh transforms are local to the owning scene instance.
		TVector<glm::mat4> m_meshModelMatrices;
		TVector<RHIMaterialPtr> m_overrideMaterials;
		TVector<size_t> m_renderQueueTags;
		TVector<glm::vec4> m_baseColorFactors;
		TVector<uint32_t> m_baseColorSamplers;
		TVector<float> m_alphaCutoffs;
		TVector<RHIInstancedMeshGroup> m_instancedGroups{};
		TVector<TVector<uint32_t>> m_materialTextureSamplers;
		RHIShadowCasterProxyPtr m_shadowCaster{};
		RHILodPolicy m_lodPolicy{};

		SAILOR_API const TVector<RHIMaterialPtr>& GetMaterials() const;

	};

	class RHISceneProxyResource final : public RHIResource
	{
	public:
		RHISceneProxyResource() = default;
		SAILOR_API explicit RHISceneProxyResource(const RHISceneViewProxy& proxy);
		SAILOR_API explicit RHISceneProxyResource(RHISceneViewProxy&& proxy);

		RHISceneViewProxy m_proxy{};
		size_t m_geometryRevision = 0u;
		size_t m_mainRevision = 0u;
		size_t m_depthRevision = 0u;
		size_t m_shadowRevision = 0u;
		bool m_bHasLods = false;
		bool m_bHasVolatileShadowDepth = false;
		bool m_bShadowDependsOnCamera = false;
		bool m_bShadowNeedsExactCamera = false;
	};

	using RHISceneProxyResourcePtr = TRefPtr<const RHISceneProxyResource>;

	struct RHIVisibleSceneProxy
	{
		RHIVisibleSceneProxy(RenderInstanceHandle handle, const RHISceneInstanceRecord& record,
			const RHISceneProxyResource& resource) : m_handle(handle), m_record(&record), m_resource(&resource) {}

		RenderInstanceHandle m_handle{};
		// Non-owning pointers into the immutable record root retained by
		// RHISceneViewSnapshot::m_sceneVersions for the whole submission.
		const RHISceneInstanceRecord* m_record;
		const RHISceneProxyResource* m_resource;
		uint32_t m_meshLodOffset = InvalidIndex;
		uint32_t m_instancedLodOffset = InvalidIndex;
		static constexpr uint32_t InvalidIndex = (std::numeric_limits<uint32_t>::max)();

		SAILOR_API const RHISceneViewProxy* GetSource() const;
		SAILOR_API const glm::mat4& GetWorldMatrix() const;
		SAILOR_API const Math::AABB& GetWorldBounds() const;
		SAILOR_API EMobilityType GetMobility() const;
		SAILOR_API uint32_t GetSkeletonOffset() const;
		SAILOR_API uint32_t GetReflectionProbeIndex() const;
		SAILOR_API uint32_t GetRenderFlags() const;
		SAILOR_API uint64_t GetContentRevision() const;
		SAILOR_API glm::mat4 ResolveMeshWorldMatrix(size_t meshIndex) const;
		SAILOR_API glm::mat4 ResolveInstancedMeshWorldMatrix(
			const RHIInstancedMeshGroup& group,
			size_t instanceIndex,
			size_t meshIndex) const;
		SAILOR_API bool IsInstancedMeshWithinDistance(
			const RHIInstancedMeshGroup& group,
			size_t instanceIndex,
			size_t meshIndex,
			const glm::vec3& cameraPosition,
			float maxDistance) const;
	};

	struct RHIVisibleShadowCaster
	{
		RHIVisibleShadowCaster(RenderInstanceHandle handle, const RHISceneInstanceRecord& record,
			const RHISceneProxyResource& resource) : m_handle(handle), m_record(&record), m_resource(&resource) {}

		RenderInstanceHandle m_handle{};
		// The owning RHISceneVersion is retained by the submission snapshot.
		const RHISceneInstanceRecord* m_record;
		const RHISceneProxyResource* m_resource;
		uint32_t m_meshLodOffset = RHIVisibleSceneProxy::InvalidIndex;
		uint32_t m_instancedLodOffset = RHIVisibleSceneProxy::InvalidIndex;

		SAILOR_API const RHIShadowCasterProxy* GetSource() const;
		SAILOR_API const glm::mat4& GetWorldMatrix() const;
		SAILOR_API const Math::AABB& GetWorldBounds() const;
		SAILOR_API EMobilityType GetMobility() const;
		SAILOR_API uint32_t GetSkeletonOffset() const;
		SAILOR_API uint64_t GetProducerKey() const;
		SAILOR_API uint64_t GetContentRevision() const;
		SAILOR_API glm::mat4 ResolveMeshWorldMatrix(const RHIShadowMeshProxy& shadowMesh) const;
		SAILOR_API glm::mat4 ResolveInstancedMeshWorldMatrix(
			const RHIInstancedMeshGroup& group,
			size_t instanceIndex,
			size_t meshIndex) const;
		SAILOR_API bool IsInstancedMeshWithinDistance(
			const RHIInstancedMeshGroup& group,
			size_t instanceIndex,
			size_t meshIndex,
			const glm::vec3& cameraPosition,
			float maxDistance) const;
	};

	static_assert(sizeof(RHIVisibleSceneProxy) <= sizeof(void*) * 2u + sizeof(uint64_t) * 2u,
		"Visible scene records must remain lightweight immutable references.");
	static_assert(sizeof(RHIVisibleShadowCaster) <= sizeof(void*) * 2u + sizeof(uint64_t) * 2u,
		"Visible shadow records must remain lightweight immutable references.");

	/**
	 * Immutable while retained by render views. The producer can update a retired
	 * index using the changed record pages instead of rebuilding its octrees.
	 */
	class RHISceneSpatialIndex
	{
	public:
		RHISceneSpatialIndex(glm::ivec3 center, uint32_t size, uint32_t minSize,
			size_t numPartitions = 1u, size_t partitionCapacity = 64u) :
			m_center(center), m_size(size), m_minSize(minSize), m_partitionCapacity(partitionCapacity)
		{
			m_partitions.Resize(numPartitions);
		}

		// Each partition has one writer during construction. Readers start only
		// after all writers join; published indices are never modified.
		bool Update(const glm::ivec3& center, const glm::ivec3& extents,
			RenderInstanceHandle handle, size_t partitionIndex = 0u)
		{
			auto& partition = m_partitions[partitionIndex];
			if (!partition)
			{
				partition = TSharedPtr<TOctree<RenderInstanceHandle>>::Make(
					m_center, m_size, m_minSize, m_partitionCapacity);
			}
			return partition->Update(center, extents, handle);
		}

		SAILOR_API void UpdatePartition(const RHISceneRecordRoot& records,
			const RHISceneRecordRoot* previous, EMobilityType mobility, size_t partitionIndex,
			const TVector<TWeakPtr<const RHISceneRecordPage>>* previousSourcePages = nullptr);
		size_t GetNumPartitions() const { return m_partitions.Num(); }

		size_t Num() const
		{
			size_t count = 0u;
			for (const auto& partition : m_partitions)
			{
				count += partition ? partition->Num() : 0u;
			}
			return count;
		}

		template<typename TCallback>
		void Trace(const Math::Frustum& frustum, TCallback&& callback) const
		{
			for (const auto& partition : m_partitions)
			{
				if (partition)
				{
					partition->Trace(frustum, callback);
				}
			}
		}

	private:
		TVector<TSharedPtr<TOctree<RenderInstanceHandle>>> m_partitions{};
		glm::ivec3 m_center{};
		uint32_t m_size = 0u;
		uint32_t m_minSize = 0u;
		size_t m_partitionCapacity = 0u;
	};

	struct RHISpatialSceneVersion
	{
		Math::AABB m_staticShadowCasterBounds{};
		TSharedPtr<const RHISceneSpatialIndex> m_dynamicOctree{};
		TSharedPtr<const RHISceneSpatialIndex> m_stationaryOctree{};
		TSharedPtr<const RHISceneSpatialIndex> m_staticOctree{};
		uint64_t m_revision = 0ull;
		uint64_t m_shadowCastersRevision = 0ull;
		bool m_bHasCustomDepthShadowCasters = false;
		RHIScenePtr m_scene{};
		RHISceneVersionPtr m_sceneVersion{};
	};

	using RHISpatialSceneVersionPtr = TSharedPtr<const RHISpatialSceneVersion>;

	struct RHIPathTracerScene
	{
		TVector<Raytracing::PathTracer::TLASInstance> m_instances;
		Raytracing::PathTracer::MaterialSnapshots m_materials;
		TVector<Raytracing::LightProxy> m_lights;
		uint64_t m_revision = 0;
	};
	using RHIPathTracerScenePtr = TSharedPtr<const RHIPathTracerScene>;

	enum class EShadowCasterLayer : uint8_t { All, Cached, Overlay };

	struct RHIUpdateShadowMapCommand
	{
		uint32_t m_lighMatrixIndex{};
		EShadowType m_shadowType = EShadowType::None;
		glm::vec2 m_blurRadius{}; // [Umbra, Penumbra]
		glm::ivec4 m_renderArea{}; // [x, y, width, height], zero means the full target
		RHI::RHIRenderTargetPtr m_shadowMap{};
		RHISubmissionCompletionTokenPtr m_payloadCompletionToken{};
		RHIRenderTargetPtr m_cachedDepthAttachment{};
		RHIRenderTargetPtr m_shadowBaseColor{};
		RHIRenderTargetPtr m_shadowBaseDepth{};
		RHISubmissionCompletionTokenPtr m_shadowBasePayload{};
		bool m_bUnfiltered = false;
		bool m_bAppendCasters = false;
		glm::mat4 m_lightMatrix{};
		TVector<uint32_t> m_internalCommandsList{};
		TVector<RHIVisibleShadowCaster> m_meshList{};
	};

	struct RHIBlitShadowMapCommand
	{
		RHI::RHIRenderTargetPtr m_source{};
		RHI::RHIRenderTargetPtr m_destination{};
		glm::ivec4 m_sourceArea{};
		glm::ivec4 m_destinationArea{};
	};

	struct RHISceneViewSnapshot
	{
		SAILOR_API void ResetForReuse();
		SAILOR_API UboFrameData GetFrameData(const glm::ivec2& extent) const;
		SAILOR_API void PrepareLods(const glm::mat4& viewMatrix, const glm::mat4& projectionMatrix);
		SAILOR_API const RHIMeshPtr& ResolveMesh(const RHIVisibleSceneProxy& proxy, size_t meshIndex) const;
		SAILOR_API const RHIMeshPtr& ResolveMesh(const RHIVisibleShadowCaster& proxy, size_t meshIndex) const;

		template<typename TProxy>
		const RHIMeshPtr& ResolveInstancedMesh(const TProxy& proxy,
			size_t groupIndex, size_t instanceIndex, size_t meshIndex) const
		{
			const auto& group = proxy.m_resource->m_proxy.m_instancedGroups[groupIndex];
			if (proxy.m_instancedLodOffset == RHIVisibleSceneProxy::InvalidIndex)
			{
				return group.m_meshes[meshIndex];
			}
			return m_lodMeshes[m_instancedLodOffsets[proxy.m_instancedLodOffset + groupIndex] +
				meshIndex * group.m_instanceTransforms.Num() + instanceIndex];
		}

		SAILOR_API uint64_t GetMobilityRevision(EMobilityType mobility) const;

		template<typename TCallback>
		void ForEachSceneProxy(EMobilityType mobility, TCallback&& callback) const
		{
			if (!m_sceneVersions)
			{
				return;
			}

			for (const auto& sceneVersion : *m_sceneVersions)
			{
				if (!sceneVersion)
				{
					continue;
				}

				const TSharedPtr<const TVector<RenderInstanceHandle>>* handles = nullptr;
				switch (mobility)
				{
				case EMobilityType::Static:
					handles = &sceneVersion->m_staticHandles;
					break;
				case EMobilityType::Stationary:
					handles = &sceneVersion->m_stationaryHandles;
					break;
				case EMobilityType::Dynamic:
					handles = &sceneVersion->m_dynamicHandles;
					break;
				}
				if (!handles || !*handles)
				{
					continue;
				}

				for (const auto& handle : **handles)
				{
					const RHISceneInstanceRecord* record = nullptr;
					if (!sceneVersion->Resolve(handle, record) || !record)
					{
						continue;
					}
					const auto* resource = dynamic_cast<const RHISceneProxyResource*>(
						record->m_topology.GetRawPtr());
					if (!resource)
					{
						continue;
					}

					RHIVisibleSceneProxy proxy(handle, *record, *resource);
					callback(proxy);
				}
			}
		}

		template<typename TCallback>
		void ForEachShadowCaster(EMobilityType mobility, TCallback&& callback) const
		{
			ForEachSceneProxy(mobility, [&](const RHIVisibleSceneProxy& sceneProxy)
			{
				if ((sceneProxy.GetRenderFlags() & 1u) == 0u ||
					!sceneProxy.m_resource->m_proxy.m_shadowCaster)
				{
					return;
				}

				RHIVisibleShadowCaster caster(sceneProxy.m_handle, *sceneProxy.m_record, *sceneProxy.m_resource);
				callback(caster);
			});
		}

		RHIRenderSubmissionContextPtr m_submissionContext{};
		RHISubmissionCompletionTokenPtr m_submissionCompletionToken{};
		WorldPtr m_world{};
		float m_currentTime = 0.0f;
		TSharedPtr<const RHIMotionHistoryFrame> m_currentMotionFrame{};
		TSharedPtr<const RHIMotionHistoryFrame> m_previousMotionFrame{};
		TSharedPtr<const TVector<RHISceneVersionPtr>> m_sceneVersions{};
		ESceneViewRenderMode m_renderMode = ESceneViewRenderMode::Lit;
		float m_deltaTime = 0.0f;
		uint64_t m_frame = 0ull;
		uint32_t m_cameraIndex = 0u;
		Math::Transform m_cameraTransform{};
		TUniquePtr<CameraData> m_camera{};
		TVector<RHIVisibleSceneProxy> m_proxies{};
		// Camera-selected meshes shared by main, depth and every shadow pass.
		TVector<RHIMeshPtr> m_lodMeshes{};
		TVector<uint32_t> m_instancedLodOffsets{};
		RHIPathTracerScenePtr m_pathTracerScene;

		uint32_t m_totalNumLights = 0;
		TVector<RHIUpdateShadowMapCommand> m_shadowMapsToUpdate{};
		TVector<RHIBlitShadowMapCommand> m_shadowMapsToBlit{};
		TVector<uint32_t> m_shadowIndices{};
		TVector<uint32_t> m_shadowAtlasTiles{};

		RHIShaderBindingSetPtr m_frameBindings{};
		RHIShaderBindingSetPtr m_rhiLightsData{};
		RHISceneReflectionsSnapshotPtr m_reflections{};
		TSharedPtr<const TVector<RHILightShaderData>> m_cpuLightsData{};
		TVector<glm::mat4> m_shadowMatrices{};
		uint64_t m_lightingRevision = 0ull;
		RHIShaderBindingSetPtr m_boneMatrices{};
		TSharedPtr<const TVector<glm::mat4>> m_cpuBoneMatrices{};
		uint64_t m_animationRevision = 0ull;
		EGlobalIlluminationMode m_globalIlluminationMode =
			EGlobalIlluminationMode::Baked;
		bool m_bGlobalIlluminationEnabled = true;
		RHIGlobalIlluminationSnapshotPtr m_globalIllumination{};

		Tasks::TaskPtr<RHICommandListPtr> m_debugDrawSecondaryCmdList{};
		Tasks::TaskPtr<RHICommandListPtr, void> m_drawImGui{};
	};

	struct RHISceneView
	{
		SAILOR_API TVector<RHIVisibleSceneProxy> TraceScene(const Math::Frustum& frustum) const;
		SAILOR_API void TraceScene(
			const Math::Frustum& frustum,
			TVector<RHIVisibleSceneProxy>& outVisibleProxies) const;
		SAILOR_API TVector<RHIVisibleShadowCaster> TraceShadowCasters(
			const Math::Frustum& frustum) const;
		SAILOR_API void TraceShadowCasters(
			const Math::Frustum& frustum,
			TVector<RHIVisibleShadowCaster>& outVisibleCasters, EShadowCasterLayer layer = EShadowCasterLayer::All) const;
		SAILOR_API void PrepareSnapshots();
		SAILOR_API void RestoreCameraCount(uint32_t count);
		SAILOR_API void PrepareDebugDrawCommandLists(
			WorldPtr world,
			const glm::ivec2& renderExtent);
		SAILOR_API void SetSubmissionContext(RHIRenderSubmissionContextPtr submissionContext);
		SAILOR_API RHISubmissionCompletionTokenPtr GetOrCreateSubmissionCompletionToken();
		SAILOR_API bool IsCurrentSubmissionCompletionToken(
			const RHISubmissionCompletionTokenPtr& token) const;
		SAILOR_API void CompleteSubmissionResources(bool bSucceeded);
		SAILOR_API void AddSceneVersion(RHISpatialSceneVersionPtr sceneVersion);
		SAILOR_API TSharedPtr<const TVector<RHISceneVersionPtr>> GetRetainedSceneVersions();

		TVector<RHISpatialSceneVersionPtr> m_sceneVersions{};
		TVector<RHISceneVersionPtr> m_virtualSceneVersions{};
		TSharedPtr<const TVector<RHISceneVersionPtr>> m_retainedSceneVersions{};
		ESceneViewRenderMode m_renderMode = ESceneViewRenderMode::Lit;

		uint32_t m_totalNumLights = 0;
		RHI::RHIShaderBindingSetPtr m_rhiLightsData{};
		RHISceneReflectionsSnapshotPtr m_reflections{};
		TVector<RHI::RHIShaderBindingSetPtr> m_rhiLightsDataPerCamera{};
		TSharedPtr<const TVector<RHILightShaderData>> m_cpuLightsData{};
		uint64_t m_lightingRevision = 0ull;
		RHI::RHIShaderBindingSetPtr m_boneMatrices{};
		TSharedPtr<const TVector<glm::mat4>> m_cpuBoneMatrices{};
		uint64_t m_animationRevision = 0ull;
		EGlobalIlluminationMode m_globalIlluminationMode =
			EGlobalIlluminationMode::Baked;
		bool m_bGlobalIlluminationEnabled = true;
		RHIGlobalIlluminationSnapshotPtr m_globalIllumination{};

		// For each camera
		TVector<TVector<RHIUpdateShadowMapCommand>> m_shadowMapsToUpdate;
		TVector<uint32_t> m_shadowTextureSamplers;
		TVector<TVector<RHIBlitShadowMapCommand>> m_shadowMapsToBlit;
		TVector<TVector<uint32_t>> m_shadowIndices;
		TVector<TVector<uint32_t>> m_shadowAtlasTiles;
		TVector<TVector<glm::mat4>> m_shadowMatrices;

		TVector<CameraData> m_cameras;
		TVector<Math::Transform> m_cameraTransforms;
		// An empty extent uses the viewport; offscreen cameras supply their own.
		TVector<glm::ivec2> m_cameraRenderExtents;
		// Shadow producers follow GPU execution order without changing camera identities.
		uint32_t m_firstShadowCamera = 0u;
		RHIPathTracerScenePtr m_pathTracerScene;

		Tasks::TaskPtr<RHI::RHICommandListPtr, void> m_drawImGui;
		TVector<Tasks::TaskPtr<RHI::RHICommandListPtr>> m_debugDraw;
		TVector<RHISceneViewSnapshot> m_snapshots;
		RHIRenderSubmissionContextPtr m_submissionContext{};
		RHISubmissionCompletionTokenPtr m_submissionCompletionToken{};
		uint64_t m_shadowCastersRevision = 0;
		bool m_bHasCustomDepthShadowCasters = false;

		WorldPtr m_world{};
		float m_deltaTime{};
		float m_currentTime{};

	public:
		SAILOR_API void Clear();

	private:
		struct VisibilityCache
		{
			glm::mat4 m_cameraMatrix{};
			glm::vec4 m_projectionParameters{};
			glm::vec3 m_cameraPosition{};
			// Keep only identities across pooled-view reuse. Retaining scene roots
			// here would delay retirement and move their destruction off the worker.
			TVector<TWeakPtr<const RHISpatialSceneVersion>> m_sceneVersions;
			TVector<RHIVisibleSceneProxy> m_proxies;
			bool m_bValid = false;
		};

		void PrepareVisibleProxies(uint32_t cameraIndex,
			TVector<RHIVisibleSceneProxy>& outVisibleProxies);
		TVector<VisibilityCache> m_visibilityCache;
	};

	using RHISceneViewPtr = TSharedPtr<RHISceneView>;
};
