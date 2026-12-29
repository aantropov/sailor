#include "Platform/iOS/Window.h"
#include "Platform/iOS/Motion.h"
#include "Platform/Win32/Input.h"
#include <bitset>
#include <deque>
#include <mutex>

namespace Sailor::IOS
{
	namespace
	{
		std::atomic<void*> s_layer{};
		std::atomic<uint64_t> s_size{};
		std::atomic<bool> s_foreground{}, s_captured{}, s_closeRequested{};
		std::mutex s_lookLock;
		glm::vec2 s_look{};
		std::mutex s_inputLock;
		std::deque<Platform::InputEvent> s_input;
	}

	void AttachSurface(void* metalLayer, int32_t width, int32_t height)
	{
		ResizeSurface(width, height);
		if (s_layer.exchange(metalLayer) != metalLayer)
		{
			s_closeRequested = false;
		}
	}

	void ResizeSurface(int32_t width, int32_t height)
	{
		if (width > 0 && height > 0)
		{
			s_size = (uint64_t(width) << 32) | uint32_t(height);
		}
	}

	void SetForeground(bool foreground)
	{
		s_foreground = foreground;
		Platform::InputEvent focus{ Platform::InputEvent::Type::Focus };
		focus.m_bIsPressed = foreground;
		{
			const std::lock_guard lock(s_inputLock);
			if (!foreground)
			{
				s_input.clear();
			}
			s_input.push_back(std::move(focus));
		}
		if (!foreground)
		{
			Motion.Request(false);
			const std::lock_guard lock(s_lookLock);
			s_look = {};
		}
	}

	void EnqueueInput(Platform::InputEvent event)
	{
		const std::lock_guard lock(s_inputLock);
		if (s_foreground)
		{
			if (event.m_type == Platform::InputEvent::Type::MousePos &&
				!s_input.empty() && s_input.back().m_type == event.m_type)
			{
				s_input.back() = std::move(event);
			}
			else
			{
				s_input.push_back(std::move(event));
			}
		}
	}

	void BeginInputFrame()
	{
		using Type = Platform::InputEvent::Type;
		// A quick tap can start and finish between two rendered frames. Keep
		// both edges observable, including during first-use pipeline compilation.
		std::bitset<259> changed;
		const std::lock_guard lock(s_inputLock);
		while (!s_input.empty())
		{
			const auto& event = s_input.front();
			if (event.m_type == Type::Key || event.m_type == Type::MouseButton)
			{
				const size_t bit = event.m_type == Type::Key ? event.m_key : 256u + event.m_button;
				if (bit >= changed.size())
				{
					s_input.pop_front();
					continue;
				}
				if (changed.test(bit))
				{
					break;
				}
				changed.set(bit);
			}
			Win32::GlobalInput::ApplyEvent(event);
			s_input.pop_front();
		}
	}

	bool IsLookCaptured()
	{
		return s_foreground && s_captured;
	}

	void AddLookDelta(float x, float y)
	{
		const std::lock_guard lock(s_lookLock);
		if (IsLookCaptured())
		{
			s_look += glm::vec2(x, y);
		}
	}

	bool Window::Create(const char*, const char*, int32_t, int32_t, bool, bool, void*)
	{
		return s_layer.load() && s_size.load();
	}

	void Window::Destroy()
	{
		RequestMouseCapture(false);
		SetRunning(false);
	}

	void* Window::GetNativeHandle() const { return s_layer.load(); }
	bool Window::IsIconic() const { return !s_foreground; }
	int32_t Window::GetWidth() const { return GetRenderArea().x; }
	int32_t Window::GetHeight() const { return GetRenderArea().y; }

	glm::ivec2 Window::GetRenderArea() const
	{
		const uint64_t size = s_size.load();
		return { int32_t(size >> 32), int32_t(size & 0xffffffffu) };
	}

	void Window::ProcessSystemMessages()
	{
		// A scene can disconnect while the engine is still initializing. Only
		// touch the window lifetime from the engine thread.
		if (s_closeRequested.exchange(false))
		{
			SetRunning(false);
		}
	}

	void RequestClose()
	{
		s_closeRequested = true;
	}

	void Window::RequestMouseCapture(bool value)
	{
		if (!value)
		{
			Motion.Request(false);
		}
		const std::lock_guard lock(s_lookLock);
		s_captured = value;
		s_look = {};
	}

	glm::vec2 Window::ConsumeMouseDelta()
	{
		const std::lock_guard lock(s_lookLock);
		const auto delta = s_look;
		s_look = {};
		return IsLookCaptured() ? delta : glm::vec2(0.f);
	}
}
