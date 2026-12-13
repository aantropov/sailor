#include "Components/Component.h"
#include "ECS/TransformECS.h"
#include "Engine/GameObject.h"
#include "Workspace/WorkspaceTypeRegistration.h"
#include <cstdio>
#include <imgui.h>

namespace WebProbe
{
	using namespace Sailor;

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
			if (m_rotating)
			{
				m_angle += m_speed * dt;
				GetOwner()->GetTransformComponent().SetRotation(glm::angleAxis(m_angle, glm::vec3(0, 1, 0)));
			}
		}

	private:
		char m_label[32] = "WebGPU";
		float m_speed = 1.0f;
		float m_angle = 0.0f;
		bool m_rotating = false;
	};
}

REFL_AUTO(type(WebProbe::Spinner, bases<Sailor::Component>))

extern "C" SAILOR_WORKSPACE_MODULE_EXPORT const Sailor::Workspace::WorkspaceModuleApiV1*
SAILOR_WORKSPACE_CALL SailorGetWorkspaceModuleApiV1() noexcept
{
	using namespace Sailor::Workspace;
	static constexpr char name[] = "WebProbe";
	static const WorkspaceModuleApiV1 api
	{
		sizeof(WorkspaceModuleApiV1), WorkspaceModuleApiVersion, name, sizeof(name) - 1,
		GetWorkspaceModuleAbiTagV1(), GetWorkspaceModuleAbiTagV1Length(),
		&RegisterWorkspaceTypesV1<TWorkspaceTypeList<WebProbe::Spinner>>
	};
	return &api;
}
