#pragma once

#include "Platform/Window.h"
#include "Platform/InputEvent.h"
#include <atomic>

namespace Sailor::IOS
{
	// UIKit owns the view. Its layer outlives the engine thread and swapchain.
	void AttachSurface(void* metalLayer, int32_t width, int32_t height);
	void ResizeSurface(int32_t width, int32_t height);
	void SetForeground(bool foreground);
	inline std::atomic<bool> MemoryWarning{ false };
	void RequestClose();
	void EnqueueInput(Platform::InputEvent event);
	void BeginInputFrame();
	void AddLookDelta(float x, float y);
	bool IsLookCaptured();

	class Window final : public Platform::Window
	{
	public:
		bool Create(const char*, const char*, int32_t, int32_t, bool, bool, void*) override;
		void Destroy() override;
		void* GetNativeHandle() const override;
		bool IsShown() const override { return m_shown && !IsIconic(); }
		bool IsResizing() const override { return false; }
		bool IsActive() const override { return m_active && IsShown(); }
		bool IsRunning() const override { return m_running; }
		bool IsFullscreen() const override { return true; }
		bool IsIconic() const override;
		bool IsVsyncRequested() const override { return true; }
		void SetActive(bool active) override { m_active = active; }
		void SetRunning(bool running) override { m_running = running; }
		void SetFullscreen(bool) override {}
		void SetWindowTitle(const char*) override {}
		void Show(bool shown) override { m_shown = shown; }
		bool IsParentWindowValid() const override { return GetNativeHandle() != nullptr; }
		int32_t GetWidth() const override;
		int32_t GetHeight() const override;
		glm::ivec2 GetRenderArea() const override;
		void SetRenderArea(const glm::ivec2&) override {}
		glm::ivec2 GetCenterPointScreen() const override { return GetRenderArea() / 2; }
		glm::ivec2 GetCenterPointClient() const override { return GetCenterPointScreen(); }
		void RecalculateWindowSize() override {}
		void ChangeWindowSize(int32_t, int32_t, bool) override {}
		void ProcessSystemMessages() override;
		void RequestMouseCapture(bool value) override;
		bool IsMouseCaptured() const override { return IsLookCaptured(); }
		glm::vec2 ConsumeMouseDelta() override;
	private:
		std::atomic<bool> m_active{ false }, m_running{ false }, m_shown{ true };
	};
}
