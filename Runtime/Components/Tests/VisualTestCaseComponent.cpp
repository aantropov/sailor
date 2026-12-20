#include "Components/Tests/VisualTestCaseComponent.h"
#include "FrameGraph/CopyTextureToRamNode.h"
#include "RHI/Renderer.h"
#include "Platform/Time.h"

using namespace Sailor;

void VisualTestCaseComponent::BeginPlay()
{
	TestCaseComponent::BeginPlay();
	m_startTimeMs = Utils::GetCurrentTimeMs();
	m_framesSinceStart = 0;
	m_capture.Clear();
}

void VisualTestCaseComponent::Tick(float deltaTime)
{
	if (IsFinished())
	{
		return;
	}

	m_framesSinceStart++;

	auto renderer = App::GetSubmodule<RHI::Renderer>();
	if (!renderer || !renderer->GetFrameGraph())
	{
		MarkFailed("Renderer frame graph is not available.");
		return;
	}

	if (!m_capture)
	{
		const int64_t elapsedMs = Utils::GetCurrentTimeMs() - m_startTimeMs;
		if (m_framesSinceStart < m_captureAfterFrames || elapsedMs < (int64_t)(m_minRunTimeSeconds * 1000.0f))
		{
			return;
		}

		auto snapshotNode = renderer->GetFrameGraph()->GetRHI()->GetGraphNode("CopyTextureToRam"_h);
		auto snapshot = snapshotNode.DynamicCast<Framegraph::CopyTextureToRamNode>();
		if (!snapshot)
		{
			MarkFailed("CopyTextureToRam node was not found.");
			return;
		}

		m_capture = snapshot->DoOneCapture();
		m_captureRequestedAtMs = Utils::GetCurrentTimeMs();
		return;
	}

	if (!m_capture->IsFinished())
	{
		if (Utils::GetCurrentTimeMs() - m_captureRequestedAtMs > 30000)
			MarkFailed("Timed out waiting for capture completion.");
		return;
	}

	const auto& frame = m_capture->GetResult();
	if (!frame)
	{
		MarkFailed("Capture was cancelled or its GPU submission failed.");
		return;
	}
	std::string error;
	if (CaptureScreenshot(*frame, m_screenshotName, error))
	{
		AddJournalEvent("CaptureSmoke", "Completed readback saved; image correctness was not evaluated.");
		MarkPassed();
		return;
	}
	MarkFailed(error);
}
