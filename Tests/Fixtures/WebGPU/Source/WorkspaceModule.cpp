#include "Components/Component.h"
#include "Components/MeshRendererComponent.h"
#include "ECS/TransformECS.h"
#include "Engine/GameObject.h"
#include "Platform/Window.h"
#include "Workspace/WorkspaceTypeRegistration.h"
#include <cstdio>
#include <imgui.h>

namespace WebProbe
{
	using namespace Sailor;

	class Streaming final : public Component
	{
		SAILOR_WORKSPACE_REFLECTABLE(Streaming)

	public:
		void Tick(float) override
		{
			const auto& input = GetWorld()->GetInput();
			constexpr float distances[] = { 0, 11, 13, 24, 34 };
			for (uint32_t i = 0; i < 5; ++i)
			{
				if (input.IsKeyDown('1' + i))
				{
					GetOwner()->GetTransformComponent().SetPosition(glm::vec3(distances[i], 0, 3));
				}
			}
			if (!m_spawned && input.IsKeyDown('N'))
			{
				m_spawned = GetWorld()->Instantiate("Runtime mesh");
				m_spawned->GetTransformComponent().SetPosition(glm::vec3(34, 0, 0));
				m_spawned->AddComponent<MeshRendererComponent>()->LoadModel("Content/Runtime.gltf");
			}
			if (m_spawned && input.IsKeyDown('M'))
			{
				m_spawned->GetComponent<MeshRendererComponent>()->LoadModel("Content/full.gltf");
			}
			if (m_spawned && input.IsKeyDown('X'))
			{
				GetWorld()->Destroy(m_spawned);
				m_spawned = nullptr;
			}
		}

	private:
		GameObjectPtr m_spawned;
	};

	class Spinner final : public Component
	{
		SAILOR_WORKSPACE_REFLECTABLE(Spinner)

	public:
		void Tick(float dt) override
		{
			ImGui::SetNextWindowPos(ImVec2(16, 16), ImGuiCond_FirstUseEver);
			ImGui::SetNextWindowSize(ImVec2(180, 110));
			char title[48];
			std::snprintf(title, sizeof(title), "%s###WebProbe", m_label);
			if (ImGui::Begin(title, nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse))
			{
				if (ImGui::Button(m_rotating ? "Pause" : "Spin", ImVec2(76, 24)))
				{
					m_rotating = !m_rotating;
				}
				ImGui::SliderFloat("Speed", &m_speed, 0.1f, 4.0f);
				ImGui::InputText("Label", m_label, sizeof(m_label));
			}
			ImGui::End();
			auto* window = App::GetMainWindowPlatform();
			const bool dragging = GetWorld()->GetInput().IsButtonDown(VK_RBUTTON);
			if (dragging != m_dragging)
			{
				m_dragging = dragging;
				window->RequestMouseCapture(dragging);
			}
			if (dragging && window->IsMouseCaptured())
			{
				m_angle += window->ConsumeMouseDelta().x * 0.005f;
			}
			if (m_rotating || dragging)
			{
				m_angle += m_rotating ? m_speed * dt : 0.0f;
				GetOwner()->GetTransformComponent().SetRotation(glm::angleAxis(m_angle, glm::vec3(0, 1, 0)));
			}
		}

	private:
		char m_label[32] = "WebGPU";
		float m_speed = 1.0f;
		float m_angle = 0.0f;
		bool m_rotating = false;
		bool m_dragging = false;
	};
}

REFL_AUTO(type(WebProbe::Spinner, bases<Sailor::Component>))
REFL_AUTO(type(WebProbe::Streaming, bases<Sailor::Component>))

extern "C" SAILOR_WORKSPACE_MODULE_EXPORT const Sailor::Workspace::WorkspaceModuleApiV1*
SAILOR_WORKSPACE_CALL SailorGetWorkspaceModuleApiV1() noexcept
{
	using namespace Sailor::Workspace;
	static constexpr char name[] = "WebProbe";
	static const WorkspaceModuleApiV1 api
	{
		sizeof(WorkspaceModuleApiV1), WorkspaceModuleApiVersion, name, sizeof(name) - 1,
		GetWorkspaceModuleAbiTagV1(), GetWorkspaceModuleAbiTagV1Length(),
		&RegisterWorkspaceTypesV1<TWorkspaceTypeList<WebProbe::Spinner, WebProbe::Streaming>>
	};
	return &api;
}
