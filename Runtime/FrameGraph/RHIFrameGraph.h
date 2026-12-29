#pragma once
#include "Memory/RefPtr.hpp"
#include "Engine/Object.h"
#include "Settings/GraphicsSettings.h"
#include "RHI/Types.h"
#include "FrameGraph/BaseFrameGraphNode.h"
#include "Tasks/Tasks.h"
#include "RHI/GlobalIllumination.h"
#include "Core/SpinLock.h"
#include <limits>

using namespace Sailor::Framegraph;

namespace Sailor
{
	class FrameGraphAsset;
	class FrameGraphImporter;
	class FrameGraphImporterTestAccess;
}

namespace Sailor::RHI
{
	class RHIFrameGraph : public RHI::RHIResource
	{
	public:

		// TODO: Ideally we would like to track performance
		// and make the decisions on the CPU/GPU frame time
		const uint32_t MaxRecordedCommands = 350;
		const uint32_t MaxGpuCost = 650;

		SAILOR_API RHIFrameGraph();
		SAILOR_API virtual ~RHIFrameGraph() = default;

		// The importer supplies resident samplers before building the graph.
		SAILOR_API bool Build(const FrameGraphAsset& asset);
		SAILOR_API bool UsesMsaa() const;
		SAILOR_API FrameGraphNodePtr GetGraphNode(StringHash tag);
		SAILOR_API TVector<FrameGraphNodePtr>& GetGraph() { return m_graph; }
		SAILOR_API const TVector<FrameGraphNodePtr>& GetGraph() const { return m_graph; }
		SAILOR_API bool HasPresentationIntent() const;
		bool AreLocalShadowsEnabled() const { return m_bLocalShadowsEnabled; }
		bool AreReflectionProbesEnabled() const { return m_bReflectionProbesEnabled; }

		SAILOR_API void SetSampler(StringHash name, RHI::RHITexturePtr sampler);
		SAILOR_API void SetRenderTarget(StringHash name, RHI::RHIRenderTargetPtr sampler);
		void BindCameraOutput(const RHIRenderTargetPtr& output)
		{
			if (m_bUsesCameraOutput)
			{
				SetRenderTarget("BackBuffer"_h, output);
			}
		}
		SAILOR_API void SetSurface(StringHash name, RHI::RHISurfacePtr surface);

		SAILOR_API RHI::RHIResourcePtr GetResource(StringHash name) const;
		SAILOR_API RHI::RHIResourcePtr ResolveResource(RHI::RHIResourcePtr resource) const;
		SAILOR_API RHI::RHITexturePtr GetSampler(StringHash name) const;
		SAILOR_API RHI::RHIRenderTargetPtr GetRenderTarget(StringHash name) const;
		SAILOR_API RHI::RHISurfacePtr GetSurface(StringHash name) const;
		SAILOR_API glm::ivec2 GetSceneRenderExtent();

		// Full material shaders may also run in a depth-only or light-space pass.
		void BindEnvironmentSamplers(RHIShaderBindingSetPtr& bindings, const RHISceneViewSnapshot& snapshot) const;
		SAILOR_API bool BindDisabledContactShadows(RHIShaderBindingSetPtr& bindings);

		// Linear depth is valid only for the depth attachment and view that produced it.
		void SetCurrentLinearDepth(RHITexturePtr source, RHITexturePtr linearDepth)
		{
			m_linearDepthSource = std::move(source);
			m_currentLinearDepth = std::move(linearDepth);
			m_contactShadowMask.Clear();
		}
		void PublishContactShadowMask(const RHITexturePtr& linearDepth, const RHITexturePtr& mask)
		{
			if (linearDepth && linearDepth == m_currentLinearDepth)
			{
				m_contactShadowMask = mask;
			}
		}
		const RHITexturePtr& GetContactShadowMask() const { return m_contactShadowMask; }
		RHITexturePtr GetCurrentLinearDepth(const RHITexturePtr& source) const
		{
			return source && source == m_linearDepthSource ? m_currentLinearDepth : RHITexturePtr{};
		}

		void ResetCurrentDepthPyramids() { m_currentDepthPyramids.Clear(); }
		void MarkCurrentDepthPyramid(RHI::RHITexturePtr pyramid)
		{
			if (pyramid && !m_currentDepthPyramids.Contains(pyramid))
			{
				m_currentDepthPyramids.Add(pyramid);
			}
		}
		bool HasCurrentDepthPyramid(RHI::RHITexturePtr pyramid) const
		{
			return pyramid && m_currentDepthPyramids.Contains(pyramid);
		}

		SAILOR_API RHI::RHIMeshPtr GetFullscreenNdcQuad() { return m_postEffectPlane; }
		SAILOR_API RHI::DrawCallStats GetDrawCallStats() const { return m_drawCallStats; }
		SAILOR_API RHIGlobalIlluminationRenderStats
			GetGlobalIlluminationRenderStats() const;

		SAILOR_API void SetCameraOutputExtent(Settings::GraphicsExtent output) { m_cameraOutputExtent = output; }
		SAILOR_API void SetCameraQuality(Settings::EGraphicsQuality quality, const Settings::GraphicsQualityProfile& profile)
		{
			m_cameraQuality = quality;
			m_cameraQualityProfile = profile;
		}
		SAILOR_API Settings::EGraphicsQuality GetCameraQuality() const { return m_cameraQuality; }
		SAILOR_API const Settings::GraphicsQualityProfile& GetCameraQualityProfile() const { return m_cameraQualityProfile; }

		template<typename T>
		void SetValue(StringHash name, T value)
		{
			m_values[name] = glm::vec4(1) * value;
		}

		template<>
		void SetValue<glm::vec4>(StringHash name, glm::vec4 value)
		{
			m_values[name] = value;
		}

		SAILOR_API TVector<Sailor::Tasks::ITaskPtr> Prepare(RHI::RHISceneViewPtr rhiSceneView, uint32_t cameraIndex = (std::numeric_limits<uint32_t>::max)());

		SAILOR_API bool Process(RHI::RHISceneViewPtr rhiSceneView,
			TVector<RHI::RHICommandListPtr>& outTransferCommandLists,
			TVector<RHI::RHICommandListPtr>& outSecondaryCommandLists,
			RHISemaphorePtr inSignalSemaphore,
			RHISemaphorePtr& outWaitSemaphore,
			bool bTrackGpuStats = true,
			uint32_t cameraIndex = (std::numeric_limits<uint32_t>::max)());

		SAILOR_API void Clear();

	protected:

		friend class Sailor::FrameGraphImporter;
		friend class Sailor::FrameGraphImporterTestAccess;

		void FillFrameData(RHI::RHICommandListPtr transferCmdList, RHI::RHISceneViewSnapshot& snapshot);
		bool PrepareRenderTargets();
		void PublishGlobalIlluminationRenderStats(const RHIGlobalIlluminationRenderStats& stats);

		TMap<StringHash, RHI::RHITexturePtr> m_samplers;
		TMap<StringHash, RHI::RHIRenderTargetPtr> m_renderTargets;
		TMap<StringHash, RHI::RHISurfacePtr> m_surfaces;
		TMap<RHI::RHIRenderTarget*, RHI::RHISurfacePtr> m_msaaSurfaces;
		TVector<RHI::RHIRenderTargetPtr> m_msaaSources;
		size_t m_numStaticMsaaSources = 0;
		TVector<RHI::RHISurfacePtr> m_boundSurfaces;
		TVector<TPair<Framegraph::FrameGraphNodePtr, uint64_t>> m_boundNodes;
		TVector<Framegraph::FrameGraphNodePtr> m_externalRenderPasses;
		RHI::EMsaaSamples m_boundMsaaSamples = RHI::EMsaaSamples::Samples_1;
		uint64_t m_surfaceRevision = 0, m_boundSurfaceRevision = 0;
		TMap<StringHash, glm::vec4> m_values;
		TVector<Framegraph::FrameGraphNodePtr> m_graph;
		// Cleared for every recorded view, including multiple cameras in one frame.
		TVector<RHI::RHITexturePtr> m_currentDepthPyramids;
		RHITexturePtr m_linearDepthSource;
		RHITexturePtr m_currentLinearDepth;
		RHITexturePtr m_contactShadowMask;
		RHIBufferPtr m_disabledContactShadows;

		RHI::RHIMeshPtr m_postEffectPlane;

		bool m_bUsesCameraOutput = false;
		bool m_bLocalShadowsEnabled = true;
		bool m_bReflectionProbesEnabled = true;
		Settings::GraphicsExtent m_cameraOutputExtent{0u, 0u};
		Settings::EGraphicsQuality m_cameraQuality = Settings::EGraphicsQuality::Medium;
		Settings::GraphicsQualityProfile m_cameraQualityProfile{};

		mutable SpinLock m_globalIlluminationStatsLock;
		RHIGlobalIlluminationRenderStats m_globalIlluminationStats{};

		GpuStats m_lastFrameGpuStats{};
		RHI::DrawCallStats m_drawCallStats{};
	};

	using RHIFrameGraphPtr = TRefPtr<RHIFrameGraph>;
};
