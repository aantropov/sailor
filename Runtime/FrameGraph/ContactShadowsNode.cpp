#include "ContactShadowsNode.h"
#include "RHI/Texture.h"

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::Framegraph;

namespace
{
	const bool bRegistered = []
	{
		FrameGraphBuilder::RegisterFrameGraphNode(ContactShadowsNode::GetName(), [] { return TRefPtr<ContactShadowsNode>::Make(); });
		return true;
	}();
}

void ContactShadowsNode::Process(RHIFrameGraphPtr frameGraph, RHICommandListPtr transferCommandList,
	RHICommandListPtr commandList, const RHISceneViewSnapshot& sceneView)
{
	const auto& settings = frameGraph->GetCameraQualityProfile().m_contactShadows;
	if (settings.m_strength <= 0.0f)
	{
		ResetDrawCallStats();
		return;
	}

	const glm::vec4 trace(settings.m_distance, settings.m_rayLength, settings.m_bias, settings.m_thickness);
	const glm::vec4 quality(settings.m_strength, float(settings.m_steps), 0.0f, 0.0f);
	if (!m_vectorParams.ContainsKey("data.trace"_h) || GetVec4("data.trace"_h) != trace)
		SetVec4("data.trace"_h, trace);
	if (!m_vectorParams.ContainsKey("data.quality"_h) || GetVec4("data.quality"_h) != quality)
		SetVec4("data.quality"_h, quality);

	if (auto mask = DrawFullscreen(frameGraph, transferCommandList, commandList, sceneView))
	{
		frameGraph->PublishContactShadowMask(GetSampledAttachment("linearDepthSampler"_h, frameGraph.GetRawPtr()), mask);
	}
}
