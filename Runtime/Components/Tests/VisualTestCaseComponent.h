#pragma once
#include "Sailor.h"
#include "Components/Tests/TestCaseComponent.h"
#include "FrameGraph/CopyTextureToRamNode.h"

namespace Sailor
{
	class VisualTestCaseComponent : public TestCaseComponent
	{
		SAILOR_REFLECTABLE(VisualTestCaseComponent)

	public:

		SAILOR_API virtual void BeginPlay() override;
		SAILOR_API virtual void Tick(float deltaTime) override;

		SAILOR_API const std::string& GetScreenshotName() const { return m_screenshotName; }
		SAILOR_API void SetScreenshotName(const std::string& value) { m_screenshotName = value; }

		SAILOR_API uint32_t GetCaptureAfterFrames() const { return m_captureAfterFrames; }
		SAILOR_API void SetCaptureAfterFrames(uint32_t value) { m_captureAfterFrames = value; }
		SAILOR_API float GetMinRunTimeSeconds() const { return m_minRunTimeSeconds; }
		SAILOR_API void SetMinRunTimeSeconds(float value) { m_minRunTimeSeconds = value; }

	protected:
		std::string m_screenshotName = "visual-test";
		uint32_t m_captureAfterFrames = 8;
		float m_minRunTimeSeconds = 0.0f;

		SAILOR_API virtual const char* GetTestType() const override { return "CaptureSmoke"; }

		uint32_t m_framesSinceStart = 0;
		int64_t m_startTimeMs = 0;
		int64_t m_captureRequestedAtMs = 0;
		Framegraph::CopyTextureToRamNode::CaptureTask m_capture;
	};
}

using namespace Sailor::Attributes;

REFL_AUTO(
	type(Sailor::VisualTestCaseComponent, bases<Sailor::TestCaseComponent>),

	func(GetScreenshotName, property("screenshotName"), SkipCDO()),
	func(SetScreenshotName, property("screenshotName"), SkipCDO()),

	func(GetCaptureAfterFrames, property("captureAfterFrames"), SkipCDO()),
	func(SetCaptureAfterFrames, property("captureAfterFrames"), SkipCDO()),
	func(GetMinRunTimeSeconds, property("minRunTimeSeconds"), SkipCDO()),
	func(SetMinRunTimeSeconds, property("minRunTimeSeconds"), SkipCDO())
)
