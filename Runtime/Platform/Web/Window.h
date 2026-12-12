#pragma once

#include "Platform/Window.h"
#include <emscripten.h>
#include <emscripten/html5.h>

namespace Sailor::Web
{
	class Window final : public Platform::Window
	{
	public:
		bool IsShown() const override { return m_shown; }
		bool IsResizing() const override { return false; }
		bool IsActive() const override { return m_active; }
		bool IsRunning() const override { return m_running; }
		bool IsFullscreen() const override { return EM_ASM_INT({ return document.fullscreenElement === Module.canvas; }); }
		bool IsIconic() const override { return EM_ASM_INT({ return document.hidden; }); }
		void SetActive(bool value) override { m_active = value; }
		void SetRunning(bool value) override { m_running = value; }
		void SetFullscreen(bool value) override
		{
			if (value)
			{
				emscripten_request_fullscreen("#sailor", true);
			}
			else
			{
				emscripten_exit_fullscreen();
			}
		}
		void SetWindowTitle(const char* title) override { emscripten_set_window_title(title); }
		void* GetNativeHandle() const override { return nullptr; }
		int32_t GetWidth() const override { return m_size.x; }
		int32_t GetHeight() const override { return m_size.y; }
		bool IsVsyncRequested() const override { return true; }
		bool Create(const char* title, const char*, int32_t width, int32_t height,
			bool fullscreen, bool, void*) override
		{
			SetWindowTitle(title);
			ChangeWindowSize(width, height, fullscreen);
			return m_running = true;
		}
		void Destroy() override { m_running = false; }
		glm::ivec2 GetRenderArea() const override { return m_size; }
		void SetRenderArea(const glm::ivec2& area) override { m_size = area; }
		bool IsParentWindowValid() const override { return m_running; }
		void Show(bool value) override
		{
			m_shown = value;
			EM_ASM({ Module.canvas.hidden = !$0; }, value);
		}
		glm::ivec2 GetCenterPointScreen() const override { return m_size / 2; }
		glm::ivec2 GetCenterPointClient() const override { return m_size / 2; }
		void RecalculateWindowSize() override
		{
			emscripten_get_canvas_element_size("#sailor", &m_size.x, &m_size.y);
		}
		void ChangeWindowSize(int32_t width, int32_t height, bool fullscreen) override
		{
			m_size = { width, height };
			emscripten_set_canvas_element_size("#sailor", width, height);
			if (IsFullscreen() != fullscreen)
			{
				SetFullscreen(fullscreen);
			}
		}
		void ProcessSystemMessages() override {}
		void RequestMouseCapture(bool value) override
		{
			if (value)
			{
				emscripten_request_pointerlock("#sailor", true);
			}
			else
			{
				emscripten_exit_pointerlock();
			}
		}
		bool IsMouseCaptured() const override { return EM_ASM_INT({ return document.pointerLockElement === Module.canvas; }); }
		glm::vec2 ConsumeMouseDelta() override { return std::exchange(m_mouseDelta, glm::vec2(0)); }
		void AddMouseDelta(glm::vec2 value) { m_mouseDelta += value; }

	private:
		glm::ivec2 m_size{ 1, 1 };
		glm::vec2 m_mouseDelta{ 0 };
		bool m_active = true;
		bool m_running = true;
		bool m_shown = true;
	};
}
