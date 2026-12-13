#pragma once

#include "Containers/Vector.h"
#include <algorithm>
#include <cmath>
#include <imgui.h>
#include <stdexcept>

namespace Sailor::Web
{
	// The player reads this data on the same thread before the next NewFrame.
	class Overlay
	{
		struct Draw
		{
			uint32_t count, first, vertex, x, y, width, height;
		};
	public:
		struct Frame
		{
			unsigned char* atlas;
			int width, height;
			const ImDrawVert* vertices;
			uint32_t vertexBytes;
			const ImDrawIdx* indices;
			uint32_t indexBytes;
			const Draw* draws;
			uint32_t drawCount;
		};
		static_assert(sizeof(ImDrawVert) == 20 && sizeof(ImDrawIdx) == 2);
		static_assert(sizeof(Frame) == 9 * sizeof(uint32_t) && sizeof(Draw) == 7 * sizeof(uint32_t));

		void Initialize()
		{
			ImGui::CreateContext();
			auto& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			io.LogFilename = nullptr;
			io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
			io.Fonts->GetTexDataAsRGBA32(&m_frame.atlas, &m_frame.width, &m_frame.height);
		}

		void Begin(const glm::ivec2& size, int width, int height, float dt)
		{
			auto& io = ImGui::GetIO();
			io.DisplaySize = ImVec2(float(width > 0 ? width : size.x), float(height > 0 ? height : size.y));
			io.DisplayFramebufferScale = ImVec2(size.x / io.DisplaySize.x, size.y / io.DisplaySize.y);
			io.DeltaTime = dt > 0 ? dt : 1.0f / 60.0f;
			ImGui::NewFrame();
		}

		const Frame* End(const glm::ivec2& size)
		{
			ImGui::Render();
			ImDrawData& data = *ImGui::GetDrawData();
			if (!data.TotalIdxCount)
			{
				return nullptr;
			}
			data.ScaleClipRects(data.FramebufferScale);

			m_vertices.Clear(false);
			m_indices.Clear(false);
			m_draws.Clear(false);
			for (const auto* list : data.CmdLists)
			{
				for (const auto& cmd : list->CmdBuffer)
				{
					if (cmd.UserCallback == ImDrawCallback_ResetRenderState)
					{
						continue;
					}
					if (cmd.UserCallback || cmd.GetTexID() != ImGui::GetIO().Fonts->TexID)
					{
						throw std::runtime_error("WebGPU ImGui supports the font atlas and built-in widgets only.");
					}
					const auto& clip = cmd.ClipRect;
					const float x = std::max(0.0f, clip.x), y = std::max(0.0f, clip.y);
					const float right = std::min(float(size.x), clip.z), bottom = std::min(float(size.y), clip.w);
					if (x >= right || y >= bottom)
					{
						continue;
					}
					m_draws.Add(Draw{ cmd.ElemCount, cmd.IdxOffset + uint32_t(m_indices.Num()),
						cmd.VtxOffset + uint32_t(m_vertices.Num()), uint32_t(x), uint32_t(y),
						uint32_t(std::ceil(right)) - uint32_t(x), uint32_t(std::ceil(bottom)) - uint32_t(y) });
				}
				m_vertices.AddRange(list->VtxBuffer.Data, list->VtxBuffer.Size);
				m_indices.AddRange(list->IdxBuffer.Data, list->IdxBuffer.Size);
			}
			if (m_indices.Num() % 2)
			{
				m_indices.Add(0); // WebGPU buffer writes are four-byte aligned.
			}
			m_frame.vertices = m_vertices.GetData();
			m_frame.vertexBytes = m_vertices.Num() * sizeof(ImDrawVert);
			m_frame.indices = m_indices.GetData();
			m_frame.indexBytes = m_indices.Num() * sizeof(ImDrawIdx);
			m_frame.draws = m_draws.GetData();
			m_frame.drawCount = m_draws.Num();
			return &m_frame;
		}

	private:
		TVector<ImDrawVert> m_vertices;
		TVector<ImDrawIdx> m_indices;
		TVector<Draw> m_draws;
		Frame m_frame{};
	};
}
