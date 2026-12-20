#pragma once

#include "FrameGraph/PostProcessNode.h"

namespace Sailor::Framegraph
{
	class ContactShadowsNode final : public PostProcessNode
	{
	public:
		SAILOR_API static StringHash GetName() { return "ContactShadows"_h; }
		std::string_view GetDebugName() const override { return GetName().ToString(); }
		SAILOR_API void Process(RHI::RHIFrameGraphPtr frameGraph, RHI::RHICommandListPtr transferCommandList,
			RHI::RHICommandListPtr commandList, const RHI::RHISceneViewSnapshot& sceneView) override;
	};
}
