#include "MotionBlurNode.h"
#include "RHI/SceneView.h"

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::Framegraph;

namespace
{
	const bool bRegistered = []
	{
		FrameGraphBuilder::RegisterFrameGraphNode(MotionBlurNode::GetName(), [] { return TRefPtr<MotionBlurNode>::Make(); });
		return true;
	}();
}

MotionBlurNode::MotionBlurNode()
{
	SetString("shader"_h, "Shaders/MotionBlur.shader");
}

Tasks::TaskPtr<> MotionBlurNode::Prepare(RHIFrameGraphPtr frameGraph, RHISceneViewSnapshot& sceneView)
{
	PreloadShader();
	m_history.Prepare(sceneView, frameGraph->GetSceneRenderExtent());
	return {};
}

void MotionBlurNode::Process(RHIFrameGraphPtr frameGraph, RHICommandListPtr transferCommandList,
	RHICommandListPtr commandList, const RHISceneViewSnapshot& sceneView)
{
	UploadMotionData(transferCommandList, sceneView, frameGraph->GetSceneRenderExtent());
	PostProcessNode::Process(frameGraph, transferCommandList, commandList, sceneView);
}

void MotionBlurNode::Clear()
{
	PostProcessNode::Clear();
	m_history.Clear();
}
