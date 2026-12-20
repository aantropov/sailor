#pragma once

#include "FrameGraph/PostProcessNode.h"
#include "RHI/MotionHistory.h"

namespace Sailor::Framegraph
{
	class TAANode final : public PostProcessNode
	{
	public:
		SAILOR_API static StringHash GetName() { return "TAA"_h; }
		std::string_view GetDebugName() const override { return GetName().ToString(); }
		SAILOR_API Tasks::TaskPtr<> Prepare(RHI::RHIFrameGraphPtr frameGraph, RHI::RHISceneViewSnapshot& view) override;
		SAILOR_API void Process(RHI::RHIFrameGraphPtr frameGraph, RHI::RHICommandListPtr transfer,
			RHI::RHICommandListPtr commands, const RHI::RHISceneViewSnapshot& view) override;
		SAILOR_API void Clear() override;

	private:
		struct History
		{
			RHI::RHIRenderTargetPtr m_read, m_write, m_depth;
			TSharedPtr<const RHI::RHIMotionHistoryFrame> m_frame;
			float m_frames = 0.0f;
		};

		RHI::RHIMotionHistory m_motion;
		TVector<History> m_history;
	};
}
