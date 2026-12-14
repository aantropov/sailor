#include "TAANode.h"
#include "RHI/Renderer.h"
#include "RHI/RenderTarget.h"
#include "RHI/SceneView.h"

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::Framegraph;

namespace
{
	const bool bRegistered = []
	{
		FrameGraphBuilder::RegisterFrameGraphNode(TAANode::GetName(), [] { return TRefPtr<TAANode>::Make(); });
		return true;
	}();
}

Tasks::TaskPtr<> TAANode::Prepare(RHIFrameGraphPtr frameGraph, RHISceneViewSnapshot& view)
{
	if (frameGraph->GetCameraQuality() >= Settings::EGraphicsQuality::Low)
	{
		return {};
	}

	PreloadShader();
	// A multisampled pixel already covers several positions within the footprint.
	const float scale = frameGraph->UsesMsaa() ? 0.5f : 1.0f;
	m_motion.Prepare(view, frameGraph->GetSceneRenderExtent(), IsShaderReady() ? scale : 0.0f);
	return {};
}

void TAANode::Process(RHIFrameGraphPtr frameGraph, RHICommandListPtr transfer,
	RHICommandListPtr commands, const RHISceneViewSnapshot& view)
{
	SAILOR_PROFILE_FUNCTION();
	ResetDrawCallStats();
	auto input = GetResolvedAttachment("colorSampler"_h, frameGraph.GetRawPtr());
	auto depth = GetResolvedAttachment("depthSampler"_h, frameGraph.GetRawPtr());
	const auto extent = frameGraph->GetSceneRenderExtent();
	frameGraph->SetSampler("TAAResult"_h, input);
	if (frameGraph->GetCameraQuality() >= Settings::EGraphicsQuality::Low ||
		!input || !depth || !view.m_currentMotionFrame || !IsShaderReady() ||
		input->GetExtent() != extent || depth->GetExtent() != extent)
	{
		return;
	}

	auto& driver = Renderer::GetDriver();
	auto* cmd = Renderer::GetDriverCommands();
	if (m_history.Num() <= view.m_cameraIndex)
	{
		m_history.Resize(view.m_cameraIndex + 1u);
	}
	auto& history = m_history[view.m_cameraIndex];
	if (!history.m_read || !history.m_write || !history.m_depth || history.m_read->GetExtent() != extent ||
		history.m_read->GetFormat() != input->GetFormat() || history.m_depth->GetFormat() != depth->GetFormat())
	{
		history = {};
		history.m_read = driver->CreateRenderTarget(extent, 1, input->GetFormat());
		history.m_write = driver->CreateRenderTarget(extent, 1, input->GetFormat());
		history.m_depth = driver->CreateRenderTarget(extent, 1, depth->GetFormat(), ETextureFiltration::Nearest);
		if (!history.m_read || !history.m_write || !history.m_depth)
		{
			return;
		}
		driver->SetDebugName(history.m_read, "TAA Color A"_h);
		driver->SetDebugName(history.m_write, "TAA Color B"_h);
		driver->SetDebugName(history.m_depth, "TAA Previous Depth"_h);
	}

	// A skipped or discarded submission cannot supply history for a later pose.
	const bool valid = history.m_frame && history.m_frame == view.m_previousMotionFrame;
	frameGraph->SetSampler("TAAHistory"_h, valid ? RHITexturePtr(history.m_read) : input);
	frameGraph->SetSampler("TAAHistoryDepth"_h, valid ? RHITexturePtr(history.m_depth) : depth);
	frameGraph->SetSampler("TAAResult"_h, history.m_write);
	const float frames = valid ? history.m_frames : 0.0f;
	if (!m_floatParams.ContainsKey("data.historyFrames"_h) || GetFloat("data.historyFrames"_h) != frames)
	{
		SetFloat("data.historyFrames"_h, frames);
	}
	UploadMotionData(transfer, view, extent);
	PostProcessNode::Process(frameGraph, transfer, commands, view);
	if (GetDrawCallStats().m_numBatches == 0u)
	{
		frameGraph->SetSampler("TAAResult"_h, input);
		return;
	}

	// The next pass samples this exact HDR output. Keep alpha for downstream effects.
	std::swap(history.m_read, history.m_write);
	const glm::ivec4 rect(0, 0, extent);
	cmd->ImageMemoryBarrier(commands, depth, EImageLayout::TransferSrcOptimal);
	cmd->ImageMemoryBarrier(commands, history.m_depth, EImageLayout::TransferDstOptimal);
	if (cmd->BlitImage(commands, depth, history.m_depth, rect, rect, ETextureFiltration::Nearest))
	{
		history.m_frame = view.m_currentMotionFrame;
		history.m_frames = (std::min)(frames + 1.0f, 32.0f);
	}
	cmd->ImageMemoryBarrier(commands, depth, EImageLayout::ShaderReadOnlyOptimal);
	cmd->ImageMemoryBarrier(commands, history.m_depth, EImageLayout::ShaderReadOnlyOptimal);
}

void TAANode::Clear()
{
	PostProcessNode::Clear();
	m_motion.Clear();
	m_history.Clear();
}
