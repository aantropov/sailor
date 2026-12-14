#pragma once
#include <span>
#include "Core/Defines.h"
#include "Core/SpinLock.h"
#include "Memory/RefPtr.hpp"
#include "Engine/Object.h"
#include "RHI/Types.h"
#include "RHI/RenderSubmission.h"
#include "RHI/PackedDraw.hpp"
#include "FrameGraph/BaseFrameGraphNode.h"
#include "FrameGraph/FrameGraphNode.h"
#include "FrameGraph/RenderSceneTextureCache.h"

namespace Sailor::RHI
{
	class RHIMaterialPreparationCache;
}

namespace Sailor
{
	class ShadowPrepassNode : public TFrameGraphNode<ShadowPrepassNode>
	{
	public:

		struct PerInstanceData
		{
			glm::mat4 model;
			glm::vec4 sphereBounds{};
			uint32_t materialInstance = 0;
			uint32_t skeletonOffset = 0;
			uint32_t bIsCulled = 0;
			uint32_t padding = 0;
			glm::vec4 bakedVolumeScale{ 1.0f };
			float baseColorAlpha = 1.0f;
			uint32_t baseColorSampler = 0;
			float alphaCutoff = 0.5f;
			uint32_t maskedPadding = 0;

			bool operator==(const PerInstanceData& rhs) const
			{
				return model == rhs.model &&
					sphereBounds == rhs.sphereBounds &&
					materialInstance == rhs.materialInstance &&
					skeletonOffset == rhs.skeletonOffset &&
					bIsCulled == rhs.bIsCulled &&
					padding == rhs.padding &&
					bakedVolumeScale == rhs.bakedVolumeScale &&
					baseColorAlpha == rhs.baseColorAlpha &&
					baseColorSampler == rhs.baseColorSampler &&
					alphaCutoff == rhs.alphaCutoff &&
					maskedPadding == rhs.maskedPadding;
			}

		};

		SAILOR_API static StringHash GetName() { return "ShadowPrepass"_h; }
		static constexpr float GetRasterShadowBias(
			RHI::EShadowType shadowType,
			float configuredBias) noexcept
		{
			// Reverse Z moves casters away from the light by decreasing their depth.
			return shadowType == RHI::EShadowType::PCF ? -configuredBias : 0.0f;
		}

		SAILOR_API virtual Tasks::TaskPtr<void, void> Prepare(RHI::RHIFrameGraphPtr frameGraph, RHI::RHISceneViewSnapshot& sceneView) override;
		SAILOR_API virtual void Process(RHI::RHIFrameGraphPtr frameGraph, RHI::RHICommandListPtr transferCommandList, RHI::RHICommandListPtr commandLists, const RHI::RHISceneViewSnapshot& sceneView) override;
		SAILOR_API virtual void Clear() override;

		SAILOR_API static void CalculateLightProjectionForCascades(
			const glm::mat4& lightView,
			const glm::mat4& cameraWorld,
			float aspect,
			float fovY,
			float cameraNearPlane,
			float cameraFarPlane,
			TVector<glm::mat4>& outMatrices,
			const Math::AABB& worldCasterBounds = {});
		SAILOR_API static void CalculateLightProjectionForCascades(
			const glm::mat4& lightView,
			const glm::mat4& cameraWorld,
			float aspect,
			float fovY,
			float cameraNearPlane,
			float cameraFarPlane,
			TVector<glm::mat4>& outMatrices,
			TVector<Math::Frustum>& outReceivers,
			const Math::AABB& worldCasterBounds,
			std::span<const glm::mat4> retainedProjections,
			uint32_t resolutionLimit = UINT32_MAX);
		SAILOR_API static glm::mat4 CalculateLightProjectionMatrix(const glm::mat4& lightView, const glm::mat4& cameraWorld, float aspect, float fovY, float zNear, float zFar, float zMult, glm::ivec2 shadowMapResolution = glm::ivec2(0), float zSourceExtension = 0.0f, const Math::AABB& worldCasterBounds = {});

	protected:
		class SubmissionResources final : public RHI::RHIFrameGraphSubmissionResource
		{
		public:
			struct ShadowViewResources
			{
				RHI::TPackedDrawPacket<PerInstanceData> m_packet{};
				size_t m_sizePerInstanceData = 0u;
				size_t m_sizeInstanceIndices = 0u;
				RHI::RHIShaderBindingSetPtr m_perInstanceData{};
				RHI::RHIBufferPtr m_indirectBuffer{};
			};

			void ResetShadowViews()
			{
				// A cached cascade can skip updates indefinitely. Keep its upload
				// buffers for reuse, but release the previous flight's casters.
				for (auto& view : m_activeShadowViews)
				{
					view->m_packet.Reset();
				}
				m_activeShadowViews.Clear(false);
				m_shadowPayloadComplete.Clear(false);
			}

			void ResetForSubmission() override
			{
				ResetShadowViews();
				m_renderPassColorAttachments.Clear(false);
				m_blurDrawBindingSets.Clear(false);
				m_arenaRangeInstances.Clear(false);
				m_arenaRangeStableKeys.Clear(false);
				m_arenaRangeMaterialVersionRuns.Clear(false);
			}

			void InvalidateSubmission() override
			{
				ResetForSubmission();
				for (const auto& entry : m_shadowViewCache)
				{
					if (entry.Second() && *entry.Second())
					{
						(*entry.Second())->m_packet.InvalidateUploadedState();
					}
				}
			}

			TMap<uint64_t, TSharedPtr<ShadowViewResources>> m_shadowViewCache{};
			TVector<TSharedPtr<ShadowViewResources>> m_activeShadowViews{};
			TVector<std::array<bool, RHI::TPackedDrawPacket<PerInstanceData>::NumMobilitySegments>>
				m_shadowPayloadComplete{};
			TVector<RHI::RHITexturePtr> m_renderPassColorAttachments{};
			TVector<RHI::RHIShaderBindingSetPtr> m_blurDrawBindingSets{};
			TVector<PerInstanceData> m_arenaRangeInstances{};
			TVector<uint64_t> m_arenaRangeStableKeys{};
			TVector<RHI::PackedDrawArenaMaterialRun> m_arenaRangeMaterialVersionRuns{};

			RHI::RHIShaderBindingSetPtr m_blurShaderBindings{};
		};

		void BuildStableArenas(const RHI::RHISceneViewSnapshot& sceneView, SubmissionResources& resources,
			RHI::RHIMaterialPreparationCache& preparedMaterials, uint32_t passIndex);
		void BuildVisiblePacket(const RHI::RHISceneViewSnapshot& sceneView, SubmissionResources& resources,
			RHI::RHIMaterialPreparationCache& preparedMaterials, uint32_t passIndex, bool bUsesPagedArenas);

		ShaderSetPtr m_pBlurVerticalShader{};
		ShaderSetPtr m_pBlurHorizontalShader{};
		RHI::RHIMaterialPtr m_pBlurVerticalMaterial{};
		RHI::RHIMaterialPtr m_pBlurHorizontalMaterial{};
		RHI::RHIShaderBindingSetPtr m_pBlurShaderBindings{};

		// Shadow caster material
		TMap<RHI::VertexAttributeBits, RHI::RHIMaterialPtr> m_shadowMaterials_Evsm{};
		TMap<RHI::VertexAttributeBits, RHI::RHIMaterialPtr> m_shadowMaterials_Pcf{};
		TMap<RHI::VertexAttributeBits, RHI::RHIMaterialPtr> m_skinnedShadowMaterials_Evsm{};
		TMap<RHI::VertexAttributeBits, RHI::RHIMaterialPtr> m_skinnedShadowMaterials_Pcf{};
		TMap<RHI::VertexAttributeBits, RHI::RHIMaterialPtr> m_maskedShadowMaterials_Evsm{};
		TMap<RHI::VertexAttributeBits, RHI::RHIMaterialPtr> m_maskedShadowMaterials_Pcf{};
		TMap<RHI::VertexAttributeBits, RHI::RHIMaterialPtr> m_skinnedMaskedShadowMaterials_Evsm{};
		TMap<RHI::VertexAttributeBits, RHI::RHIMaterialPtr> m_skinnedMaskedShadowMaterials_Pcf{};
		struct CustomShadowMaterialKey
		{
			const RHI::RHIMaterial* m_source = nullptr;
			RHI::VertexAttributeBits m_vertexAttributes = 0u;
			RHI::EShadowType m_shadowType = RHI::EShadowType::PCF;
			bool m_bMasked = false;

			bool operator==(const CustomShadowMaterialKey& rhs) const
			{
				return m_source == rhs.m_source && m_vertexAttributes == rhs.m_vertexAttributes &&
					m_shadowType == rhs.m_shadowType && m_bMasked == rhs.m_bMasked;
			}

			size_t GetHash() const
			{
				size_t result = std::hash<const RHI::RHIMaterial*>{}(m_source);
				HashCombine(result, m_vertexAttributes, static_cast<uint32_t>(m_shadowType), m_bMasked);
				return result;
			}
		};

		struct CustomShadowMaterialCacheEntry
		{
			RHI::RHIMaterialVersionPtr m_sourceVersion{};
			RHI::RHIMaterialPtr m_material{};
			uint64_t m_lastUsedFrame = 0u;
		};
		TMap<CustomShadowMaterialKey, CustomShadowMaterialCacheEntry> m_customShadowMaterials{};

		RHI::RHIMaterialPtr GetOrAddShadowMaterial(RHI::RHIVertexDescriptionPtr vertex, RHI::EShadowType shadowType, bool bSkinned, bool bMasked);
		RHI::RHIMaterialPtr SelectShadowMaterial(
			RHI::RHIVertexDescriptionPtr vertex, RHI::EShadowType shadowType, bool bSkinned, bool bMasked,
			const ShaderSetPtr& sourceShader, const RHI::RHIMaterialPtr& sourceMaterial,
			const RHI::RHIMaterialVersionPtr& sourceVersion, uint64_t frame);
		RHI::RHIMaterialPtr GetOrAddCustomShadowMaterial(
			const ShaderSetPtr& sourceShader,
			const RHI::RHIMaterialPtr& sourceMaterial,
			const RHI::RHIMaterialVersionPtr& sourceMaterialVersion,
			RHI::RHIVertexDescriptionPtr vertex,
			RHI::EShadowType shadowType,
			bool bMasked,
			uint64_t frame);
		void EvictCustomShadowMaterials(uint64_t frame);

		Framegraph::TextureBindingCache m_textureBindingCache{};
		RHI::TPackedDrawPagedArenaCache<PerInstanceData> m_pagedArenaCache{};
		RHI::RHIPackedDrawSceneChanges m_arenaChanges;
		// Shared by concurrent RHI preparation tasks; finalizers own separate view packets.
		SpinLock m_syncSharedResources{};

	};

	namespace Framegraph
	{
		template class TFrameGraphNode<ShadowPrepassNode>;
	}
};
