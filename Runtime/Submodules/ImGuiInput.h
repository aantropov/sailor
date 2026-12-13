#pragma once

#include "Platform/Win32/Input.h"
#include <imgui.h>

namespace Sailor::ImGuiInput
{
	// Native adapters and the editor protocol use the same virtual-key codes.
	inline ImGuiKey MapInputKey(uint32_t key)
	{
		if (key >= '0' && key <= '9')
		{
			return static_cast<ImGuiKey>(ImGuiKey_0 + key - '0');
		}
		if (key >= 'A' && key <= 'Z')
		{
			return static_cast<ImGuiKey>(ImGuiKey_A + key - 'A');
		}
		if (key >= 0x70 && key <= 0x87)
		{
			return static_cast<ImGuiKey>(ImGuiKey_F1 + key - 0x70);
		}
		if (key >= 0x60 && key <= 0x69)
		{
			return static_cast<ImGuiKey>(ImGuiKey_Keypad0 + key - 0x60);
		}
		switch (key)
		{
		case 0x08: return ImGuiKey_Backspace;
		case 0x09: return ImGuiKey_Tab;
		case 0x0D: return ImGuiKey_Enter;
		case 0x13: return ImGuiKey_Pause;
		case 0x14: return ImGuiKey_CapsLock;
		case 0x1B: return ImGuiKey_Escape;
		case 0x20: return ImGuiKey_Space;
		case 0x21: return ImGuiKey_PageUp;
		case 0x22: return ImGuiKey_PageDown;
		case 0x23: return ImGuiKey_End;
		case 0x24: return ImGuiKey_Home;
		case 0x25: return ImGuiKey_LeftArrow;
		case 0x26: return ImGuiKey_UpArrow;
		case 0x27: return ImGuiKey_RightArrow;
		case 0x28: return ImGuiKey_DownArrow;
		case 0x2C: return ImGuiKey_PrintScreen;
		case 0x2D: return ImGuiKey_Insert;
		case 0x2E: return ImGuiKey_Delete;
		case 0x5B: return ImGuiKey_LeftSuper;
		case 0x5C: return ImGuiKey_RightSuper;
		case 0x5D: return ImGuiKey_Menu;
		case 0x6A: return ImGuiKey_KeypadMultiply;
		case 0x6B: return ImGuiKey_KeypadAdd;
		case 0x6D: return ImGuiKey_KeypadSubtract;
		case 0x6E: return ImGuiKey_KeypadDecimal;
		case 0x6F: return ImGuiKey_KeypadDivide;
		case 0x90: return ImGuiKey_NumLock;
		case 0x91: return ImGuiKey_ScrollLock;
		case 0xA0: return ImGuiKey_LeftShift;
		case 0xA1: return ImGuiKey_RightShift;
		case 0xA2: return ImGuiKey_LeftCtrl;
		case 0xA3: return ImGuiKey_RightCtrl;
		case 0xA4: return ImGuiKey_LeftAlt;
		case 0xA5: return ImGuiKey_RightAlt;
		case 0xBA: return ImGuiKey_Semicolon;
		case 0xBB: return ImGuiKey_Equal;
		case 0xBC: return ImGuiKey_Comma;
		case 0xBD: return ImGuiKey_Minus;
		case 0xBE: return ImGuiKey_Period;
		case 0xBF: return ImGuiKey_Slash;
		case 0xC0: return ImGuiKey_GraveAccent;
		case 0xDB: return ImGuiKey_LeftBracket;
		case 0xDC: return ImGuiKey_Backslash;
		case 0xE2: return ImGuiKey_Backslash;
		case 0xDD: return ImGuiKey_RightBracket;
		case 0xDE: return ImGuiKey_Apostrophe;
		default: return ImGuiKey_None;
		}
	}

	inline void HandleInput(const Platform::InputEvent& event)
	{
		if (!ImGui::GetCurrentContext())
		{
			return;
		}

		using Type = Platform::InputEvent::Type;
		ImGuiIO& io = ImGui::GetIO();
#if defined(SAILOR_WEBGPU)
		// Canvas input reaches the game in render pixels. ImGui uses CSS pixels.
		const auto scale = io.DisplayFramebufferScale;
#else
		const ImVec2 scale(1.0f, 1.0f);
#endif
		if (event.m_type == Type::Reset || (event.m_type == Type::Focus && !event.m_bIsPressed))
		{
			io.ClearEventsQueue();
			io.ClearInputKeys();
			io.ClearInputMouse();
		}
		switch (event.m_type)
		{
		case Type::MousePos:
			io.AddMousePosEvent(event.m_x / scale.x, event.m_y / scale.y);
			break;
		case Type::MouseButton:
			io.AddMousePosEvent(event.m_x / scale.x, event.m_y / scale.y);
			if (event.m_button >= 0 && event.m_button < ImGuiMouseButton_COUNT)
			{
				io.AddMouseButtonEvent(event.m_button, event.m_bIsPressed);
			}
			break;
		case Type::MouseWheel:
			io.AddMouseWheelEvent(event.m_x, event.m_y);
			break;
		case Type::Key:
		{
			const auto& state = Win32::GlobalInput::GetInputState();
			io.AddKeyEvent(ImGuiKey_ModShift, state.IsKeyDown(VK_SHIFT));
			io.AddKeyEvent(ImGuiKey_ModCtrl, state.IsKeyDown(VK_CONTROL));
			io.AddKeyEvent(ImGuiKey_ModAlt, state.IsKeyDown(VK_MENU));
			io.AddKeyEvent(ImGuiKey_ModSuper, state.IsKeyDown(VK_LWIN) || state.IsKeyDown(VK_RWIN));
			const auto key = event.m_key == 0x0D && event.m_bIsKeypad ? ImGuiKey_KeypadEnter : MapInputKey(event.m_key);
			if (key != ImGuiKey_None)
			{
				io.AddKeyEvent(key, event.m_bIsPressed);
			}
			break;
		}
		case Type::Text:
			io.AddInputCharactersUTF8(event.m_text.c_str());
			break;
		case Type::CharacterUtf16:
			io.AddInputCharacterUTF16(static_cast<ImWchar16>(event.m_key));
			break;
		case Type::Focus:
			io.AddFocusEvent(event.m_bIsPressed);
			break;
		default:
			break;
		}
	}
}
