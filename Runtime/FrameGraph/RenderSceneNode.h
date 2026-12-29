#pragma once
#include "Core/Defines.h"
#include "Memory/RefPtr.hpp"
#include "Engine/Object.h"
#include "RHI/Types.h"
#include "RHI/RenderSubmission.h"
#include "FrameGraph/BaseFrameGraphNode.h"
#include "FrameGraph/FrameGraphNode.h"
#include "FrameGraph/RenderSceneTextureCache.h"
#include "RHI/PackedDraw.hpp"
#include "RHI/MotionHistory.h"
#include "RHI/PreparedDrawCache.h"

#include <optional>

namespace Sailor::RHI
{
	class RHIMaterialPreparationCache;
}

namespace Sailor::Framegraph
{
	class RenderSceneNode : public TFrameGraphNode<RenderSceneNode>
	{
	public:

		struct alignas(16) ContactShadowParameters
		{
			float m_strength = 0.0f;
			float m_distance = 0.0f;
			float m_rayLength = 0.0f;
			uint32_t m_steps = 0u;
			float m_thickness = 0.0f;
			float m_bias = 0.0f;
			uint32_t m_useMask = 0u;

			bool operator==(const ContactShadowParameters&) const = default;
		};

		class PerInstanceData
		{
		public:

			glm::mat4 model;
			vec4 sphereBounds;
			uint32_t materialInstance = 0;
			uint32_t skeletonOffset = 0;
			uint32_t bIsCulled = 0;
			uint32_t reflectionProbeIndex = RHI::InvalidReflectionProbeIndex;
			vec4 bakedVolumeScale = vec4(1.0f);
			RHI::RHIObjectMotionData motion{};

			bool operator==(const PerInstanceData& rhs) const
			{
				return model == rhs.model &&
					sphereBounds == rhs.sphereBounds &&
					materialInstance == rhs.materialInstance &&
					skeletonOffset == rhs.skeletonOffset &&
					bIsCulled == rhs.bIsCulled &&
					reflectionProbeIndex == rhs.reflectionProbeIndex &&
					bakedVolumeScale == rhs.bakedVolumeScale && motion == rhs.motion;
			}

		};

		SAILOR_API static StringHash GetName() { return "RenderScene"_h; }

		SAILOR_API const TVector<StringHash>& GetMsaaOutputs() const override;

		SAILOR_API virtual Sailor::Tasks::TaskPtr<void, void> Prepare(RHI::RHIFrameGraphPtr frameGraph, RHI::RHISceneViewSnapshot& sceneView) override;
		SAILOR_API virtual void Process(RHI::RHIFrameGraphPtr frameGraph, RHI::RHICommandListPtr transferCommandList, RHI::RHICommandListPtr commandLists, const RHI::RHISceneViewSnapshot& sceneView) override;
		SAILOR_API virtual void Clear() override;
		SAILOR_API RHI::ESortingOrder GetSortingOrder() const;

	protected:
		struct OrderedDrawItem
		{
			RHI::RHIBatch m_batch;
			RHI::RHIMeshPtr m_mesh;
			PerInstanceData m_instanceData;
			float m_cameraDepth = 0.0f;
			size_t m_staticMeshEcs = 0;
			size_t m_meshIndex = 0;
		};

		class SubmissionResources final : public RHI::RHIFrameGraphSubmissionResource
		{
		public:
			void ResetForSubmission() override
			{
				m_orderedDrawItems.Clear(false);
				m_renderPassColorAttachments.Clear(false);
				m_renderPassColorResolves.Clear(false);
				m_cullingDispatchBindings.Clear(false);
				m_arenaRangeInstances.Clear(false);
				m_arenaRangeStableKeys.Clear(false);
				m_arenaRangeMaterialVersionRuns.Clear(false);
			}

			void InvalidateSubmission() override
			{
				ResetForSubmission();
				m_contactShadows.reset();
				m_packet.InvalidateUploadedState();
				m_preparedDrawCache.Invalidate();
			}

			RHI::TPackedDrawPacket<PerInstanceData> m_packet;
			RHI::RHIPreparedDrawCache m_preparedDrawCache;
			bool m_bPacketComplete = true;
			TVector<OrderedDrawItem> m_orderedDrawItems;
			TVector<RHI::RHIBufferPtr> m_indirectBuffers;
			std::optional<ContactShadowParameters> m_contactShadows;
			RHI::RHIShaderBindingSetPtr m_perInstanceData{};
			size_t m_sizePerInstanceData = 0u;
			size_t m_sizeInstanceIndices = 0u;
			TVector<RHI::RHIShaderBindingSetPtr> m_cullingIndirectBufferBinding;
			RHI::RHIShaderBindingSetPtr m_computeMeshCullingBindings{};
			RHI::RHITexturePtr m_cullingDepthHighZ{};
			TVector<RHI::RHITexturePtr> m_renderPassColorAttachments{};
			TVector<RHI::RHITexturePtr> m_renderPassColorResolves{};
			TVector<RHI::RHIShaderBindingSetPtr> m_cullingDispatchBindings{};
			TVector<PerInstanceData> m_arenaRangeInstances{};
			TVector<uint64_t> m_arenaRangeStableKeys{};
			TVector<RHI::PackedDrawArenaMaterialRun> m_arenaRangeMaterialVersionRuns{};
		};

		void BuildStableArenas(const RHI::RHISceneViewSnapshot& sceneView, SubmissionResources& resources,
			RHI::RHIMaterialPreparationCache& preparedMaterials, size_t queueTagHash);
		void BuildVisiblePacket(const RHI::RHISceneViewSnapshot& sceneView, SubmissionResources& resources,
			RHI::RHIMaterialPreparationCache& preparedMaterials, size_t queueTagHash,
			bool bUsesPagedArenas, bool bBackToFront, bool bCullSubmeshes);

		// Shared by concurrent Worker preparation tasks; Process belongs to Render.
		SpinLock m_syncSharedResources;

		// Culling
		ShaderSetPtr m_pComputeMeshCullingShader{};

		// Shared cache across platforms; macOS relies on it most because of descriptor pressure.
		TextureBindingCache m_textureBindingCache;
		TextureBindingGroupingCache m_textureBindingGroupingCache;
		RHI::TPackedDrawPagedArenaCache<PerInstanceData> m_pagedArenaCache;
		RHI::RHIPackedDrawSceneChanges m_arenaChanges;
	};

	template class TFrameGraphNode<RenderSceneNode>;
};
