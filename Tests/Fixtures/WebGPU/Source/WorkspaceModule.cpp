#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Model/ModelImporter.h"
#include "AssetRegistry/Shader/ShaderCompiler.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "Settings/GraphicsSettings.h"
#include "RHI/Mesh.h"
#include "RHI/Material.h"
#include "RHI/Renderer.h"
#include "RHI/VertexDescription.h"
#include "Components/AudioSourceComponent.h"
#include "Components/CameraComponent.h"
#include "Components/Component.h"
#include "Components/MeshRendererComponent.h"
#include "ECS/TransformECS.h"
#include "Engine/GameObject.h"
#include "Platform/Window.h"
#include "Workspace/WorkspaceTypeRegistration.h"
#include <cstdio>
#include <stdexcept>
#include <imgui.h>

namespace WebProbe
{
	using namespace Sailor;

	class LinkedChild final : public Component
	{
		SAILOR_WORKSPACE_REFLECTABLE(LinkedChild)

	public:
		int GetMarker() const { return m_marker; }
		void SetMarker(int marker) { m_marker = marker; }
		GameObjectPtr GetTarget() const { return m_target; }
		void SetTarget(GameObjectPtr target) { m_target = target; }
		void BeginPlay() override
		{
			const auto owner = GetOwner();
			const auto& id = owner->GetInstanceId().ToString();
			const bool first = id == "AE5CDA2A3CC64BB7B98D";
			if ((!first && id != "AE5CDA2A3CC64BB7B98E") ||
				owner->GetName() != (first ? "First" : "Second") || m_marker != (first ? 7 : 11))
			{
				throw std::runtime_error("Incorrect prefab ID or overrides on " + owner->GetName());
			}
			if (!m_target || m_target->GetParent() != owner || m_target->GetName() != "Source child")
			{
				throw std::runtime_error("Incorrect child reference on " + owner->GetName());
			}
			if (GetWorld()->IsPrefabLinked(owner->GetInstanceId()))
			{
				throw std::runtime_error("Gameplay instance retained an editor link.");
			}
		}

	private:
		GameObjectPtr m_target;
		int m_marker = 0;
	};

	class RendererSwitch final : public Component
	{
		SAILOR_WORKSPACE_REFLECTABLE(RendererSwitch)

	public:
		FileId GetAlternate() const { return m_alternate; }
		void SetAlternate(FileId value) { m_alternate = value; }

		void Tick(float) override
		{
			if (GetWorld()->GetInput().IsKeyPressed('T'))
			{
				auto camera = GetOwner()->GetComponent<CameraComponent>();
				const auto previous = camera->GetRendererConfig();
				using Quality = Settings::EGraphicsQualitySelection;
				App::SetGraphicsQuality(App::GetActiveGraphicsQuality() == Settings::EGraphicsQuality::High ?
					Quality::Low : Quality::ProjectDefault);
				camera->SetRendererConfig(m_alternate);
				camera->ResetMotionHistory();
				m_alternate = previous;
			}
		}

	private:
		FileId m_alternate;
	};

	class Sound final : public Component
	{
		SAILOR_WORKSPACE_REFLECTABLE(Sound)

	public:
		void BeginPlay() override
		{
			const auto source = GetOwner()->GetComponent<AudioSourceComponent>();
			auto* registry = App::GetSubmodule<AssetRegistry>();
			const auto id = registry->GetOrLoadFile("Content/Tests/Audio/TestTone440Hz.wav");
			AudioClipPtr clip;
			if (!App::GetSubmodule<AudioImporter>()->LoadAudioClip_Immediate(id, clip) ||
				clip != source->GetClip() || clip != registry->LoadAssetFromFile<AudioClip>(id))
			{
				throw std::runtime_error("Audio component and importer must share a ready clip");
			}
		}

		void Tick(float) override
		{
			const auto& input = GetWorld()->GetInput();
			auto source = GetOwner()->GetComponent<AudioSourceComponent>();
			if (input.IsKeyPressed('K'))
			{
				source->Stop();
			}
			if (input.IsKeyPressed('P'))
			{
				source->SetPitch(1.5f);
				source->Play();
			}
			if (input.IsKeyPressed('X'))
			{
				App::Stop();
			}
		}
	};

	class Streaming final : public Component
	{
		SAILOR_WORKSPACE_REFLECTABLE(Streaming)

	public:
		void BeginPlay() override
		{
			auto* registry = App::GetSubmodule<AssetRegistry>();
			const auto retained = registry->GetOrLoadFile("Content/Retained.png");
			auto* textures = App::GetSubmodule<TextureImporter>();
			TexturePtr image;
			if (!textures->LoadTexture(retained, image, true) || !image || !image->HasCpuData())
			{
				throw std::runtime_error("Material image lost its CPU data");
			}
			const auto snapshots = textures->CaptureCpuTextures({ image });
			const auto& snapshot = snapshots->GetResult()[0];
			if (snapshot.m_width != 2 || snapshot.m_height != 1 || snapshot.m_source.m_fileId != retained ||
				!snapshot.m_source.IsCurrent() || !snapshot.m_pixels || snapshot.m_pixels->Num() != 8 * sizeof(float))
			{
				throw std::runtime_error("Incomplete CPU texture snapshot");
			}
			const auto* rgba = reinterpret_cast<const float*>(snapshot.m_pixels->GetData());
			if (rgba[0] != 32768.0f / 65535.0f || rgba[4] != 32769.0f / 65535.0f)
			{
				throw std::runtime_error("CPU height samples lost precision");
			}
		}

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
				CheckModelFactory();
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
		static void CheckModelFactory()
		{
			auto* registry = App::GetSubmodule<AssetRegistry>();
			auto* importer = App::GetSubmodule<ModelImporter>();
			const auto id = registry->GetOrLoadFile("Content/Runtime.gltf");
			auto model = registry->LoadAssetFromFile<Model>(id);
			ModelPtr async;
			const auto task = importer->LoadModel(id, async);
			if (!model || !model->IsStructurallyReady() || model->GetMeshes().IsEmpty() || model->IsReady() ||
				!model->IsSourceMeshIndexValid(0) || !task || !task->IsFinished() ||
				task->GetResult() != model || async != model || registry->LoadAssetFromFile<Material>(id))
			{
				throw std::runtime_error("The registry and typed model factory disagree");
			}
			if (!importer->UnloadAsset(id) || importer->UnloadAssetForce(id))
			{
				throw std::runtime_error("A retained model cannot be evicted");
			}
			importer->CollectGarbage();
			if (registry->LoadAssetFromFile<Model>(id, false) != model)
			{
				throw std::runtime_error("A queued unload lost a retained model");
			}
		}

		GameObjectPtr m_spawned;
	};

	class Spinner final : public Component
	{
		SAILOR_WORKSPACE_REFLECTABLE(Spinner)

	public:
		void BeginPlay() override
		{
			auto* registry = App::GetSubmodule<AssetRegistry>();
			const auto& graphics = App::GetActiveGraphicsSettings();
			auto* textures = App::GetSubmodule<TextureImporter>();
			const auto stats = textures->GetStreamingStats();
			if (textures->IsStreamingEnabled() != (graphics.m_textureStreamingBudgetMiB != 0) ||
				stats.m_budgetBytes != (uint64_t(graphics.m_textureStreamingBudgetMiB) << 20u) ||
				(textures->IsStreamingEnabled() && stats.m_hysteresisBytes != (uint64_t(graphics.m_textureStreamingHysteresisMiB) << 20u)))
			{
				throw std::runtime_error("Texture importer must use the active graphics profile");
			}
			textures->LoadTexture(FileId("D6731B68-EFC1-43F7-AD03-AF253166BAD2"), m_texture, true);
			auto renderer = GetOwner()->GetComponent<MeshRendererComponent>();
			const auto& model = renderer->GetModel();
			const auto& materials = renderer->GetMaterials();
			if (!model || registry->LoadAssetFromFile<Model>(model->GetFileId()) != model ||
				materials.IsEmpty() || !materials[0] ||
				registry->LoadAssetFromFile<Material>(materials[0]->GetFileId()) != materials[0])
			{
				throw std::runtime_error("A component must use the registered model and material");
			}

			const auto& material = materials[0];
			const auto asset = App::GetSubmodule<MaterialImporter>()->LoadMaterialAsset(material->GetFileId());
			const auto shader = App::GetSubmodule<ShaderCompiler>()->LoadShaderAsset(registry->GetOrLoadFile("Content/Probe.shader"));
			const TexturePtr* base = nullptr;
			const glm::vec4* tint = nullptr;
			const glm::vec4* fallback = nullptr;
			if (!asset || !shader || asset->GetShader() != registry->GetOrLoadFile("Content/Probe.shader") ||
				!shader->GetDefaultUniformsVec4().Find("material.tint", fallback) || *fallback != glm::vec4(0, 1, 0, 1) ||
				!material->GetUniformsVec4().Find("material.tint"_h, tint) || *tint != glm::vec4(1, 0, 0, 1) ||
				!material->GetSamplers().Find("baseColorSampler"_h, base) || *base != m_texture ||
				material->GetRenderState().IsRequiredCustomDepthShader() != asset->GetRenderState().IsRequiredCustomDepthShader())
			{
				throw std::runtime_error("Material properties, shader defaults and sampler references must survive packaging");
			}
		}

		void Tick(float dt) override
		{
			auto renderer = GetOwner()->GetComponent<MeshRendererComponent>();
			const auto& model = renderer->GetModel();
			if (!model->IsReady() || model->GetMeshes().Num() != 1 || !model->GetMeshes()[0]->IsReady() ||
				model->GetMeshes()[0]->m_materialIndex != 0 || model->GetMeshes()[0]->GetIndexCount() != 36 ||
				model->GetRenderInstances().Num() != 1 || !model->IsSourceMeshIndexValid(0) ||
				!model->GetBoundsAABB(0).IsValid() || model->GetBoundsSphere().m_radius <= 0.f)
			{
				throw std::runtime_error("The model must expose the uploaded mesh and its source material slot");
			}
			const auto& mesh = model->GetMeshes()[0];
			if (mesh->m_vertexBuffer != mesh->m_indexBuffer || mesh->GetFirstIndex() == 0)
			{
				throw std::runtime_error("Cooked geometry should share its vertex and index storage");
			}
			for (const auto& lod : mesh->m_lods)
			{
				if (lod->m_vertexBuffer != mesh->m_vertexBuffer || lod->m_indexBuffer != mesh->m_indexBuffer ||
					lod->GetVertexOffset() != mesh->GetVertexOffset() || lod->GetFirstIndex() < mesh->GetFirstIndex())
				{
					throw std::runtime_error("Mesh LODs must address their ranges in the same upload");
				}
			}
			auto* importer = App::GetSubmodule<TextureImporter>();
			if (!m_texture || !m_texture->IsReady())
			{
				throw std::runtime_error("Texture requested during BeginPlay never became resident");
			}
			if (GetWorld()->GetInput().IsKeyDown('T'))
			{
				TexturePtr direct;
				if (!importer->LoadTexture(m_texture->GetFileId(), direct) || direct != m_texture)
				{
					throw std::runtime_error("Promoting a material preview changed its identity");
				}
			}
			const auto image = importer->GetTextureSamplerSnapshot(m_texture->GetFileId());
			const TVector<uint32_t> indices{ 0, image.m_index };
			const auto table = importer->GetTextureSamplersSnapshot(indices);
			uint64_t revision = Fnv1aOffsetBasis;
			for (const auto& slot : table.m_slots)
			{
				HashCombine(revision, slot.m_index, slot.m_contentRevision);
			}
			if (!image.m_index || !image.m_contentRevision || image.m_texture != m_texture->GetRHI() ||
				!table.m_slots[0].m_texture || table.m_slots[0].m_texture == image.m_texture ||
				table.m_slots[1].m_contentRevision != image.m_contentRevision || table.m_slots[1].m_texture != image.m_texture ||
				importer->CalculateTextureSamplersRevision(indices) != revision || (m_slot && m_slot != image.m_index))
			{
				throw std::runtime_error("The texture and its stable sampler slot must publish the same image");
			}
			m_slot = image.m_index;
			auto material = renderer->GetMaterials()[0];
			if (!material->IsReady() || (!m_previous && !material->AreGpuDependenciesReady()) || !material->GetShader() ||
				!material->GetShaderBindings() || material->GetRenderMetadata().m_baseColorSampler != m_slot)
			{
				throw std::runtime_error("Web material has no published shader or bindings");
			}
			if (GetWorld()->GetInput().IsKeyDown('I') && !m_previous)
			{
				const TexturePtr* detail = nullptr;
				auto* registry = App::GetSubmodule<AssetRegistry>();
				auto delayed = registry->LoadAssetFromFile<Texture>(registry->GetOrLoadFile("Content/Textures/Delayed.png"));
				if (!delayed || !material->GetSamplers().Find("detailSampler"_h, detail))
				{
					throw std::runtime_error("Missing replacement sampler");
				}
				m_previous = *detail;
				material->SetSampler("detailSampler"_h, delayed);
				material->UpdateRHIResourceAndUniforms();
			}
			else if (!GetWorld()->GetInput().IsKeyDown('I') && m_previous)
			{
				material->SetSampler("detailSampler"_h, m_previous);
				m_previous.Clear();
				material->UpdateRHIResourceAndUniforms();
			}
			const bool editing = GetWorld()->GetInput().IsKeyDown('U');
			if (editing != m_editing)
			{
				auto& driver = RHI::Renderer::GetDriver();
				const auto base = material->GetOrAddRHI(driver->GetOrAddVertexDescription<RHI::VertexP3N3T3B3UV2C4>());
				const auto other = material->GetOrAddRHI(driver->GetOrAddVertexDescription<RHI::VertexP3N3T3B3UV2C4I4W4>());
				const auto previous = material->GetShaderBindings();
				if (!base || !other || base == other || base->GetBindings() != previous || other->GetBindings() != previous)
				{
					throw std::runtime_error("Different vertex layouts must share material bindings");
				}
				m_editing = editing;
				material->SetUniform("material.tint"_h, editing ? glm::vec4(0, 0, 1, 1) : glm::vec4(1, 0, 0, 1));
				material->UpdateRHIResourceAndUniforms();
				if (!material->IsReady() || material->IsDirty() || previous == material->GetShaderBindings() ||
					base->GetBindings() != material->GetShaderBindings() || other->GetBindings() != material->GetShaderBindings())
				{
					throw std::runtime_error("Runtime material edit was not published");
				}
			}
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
		TexturePtr m_texture;
		TexturePtr m_previous;
		uint32_t m_slot = 0;
		bool m_editing = false;
		bool m_dragging = false;
	};
}

REFL_AUTO(type(WebProbe::LinkedChild, bases<Sailor::Component>),
	func(GetMarker, property("marker")),
	func(SetMarker, property("marker")),
	func(GetTarget, property("target")),
	func(SetTarget, property("target")))
REFL_AUTO(type(WebProbe::Spinner, bases<Sailor::Component>))
REFL_AUTO(type(WebProbe::Streaming, bases<Sailor::Component>))
REFL_AUTO(type(WebProbe::Sound, bases<Sailor::Component>))
REFL_AUTO(type(WebProbe::RendererSwitch, bases<Sailor::Component>),
	func(GetAlternate, property("alternate")),
	func(SetAlternate, property("alternate")))

extern "C" SAILOR_WORKSPACE_MODULE_EXPORT const Sailor::Workspace::WorkspaceModuleApiV1*
SAILOR_WORKSPACE_CALL SailorGetWorkspaceModuleApiV1() noexcept
{
	using namespace Sailor::Workspace;
	static constexpr char name[] = "WebProbe";
	static const WorkspaceModuleApiV1 api
	{
		sizeof(WorkspaceModuleApiV1), WorkspaceModuleApiVersion, name, sizeof(name) - 1,
		GetWorkspaceModuleAbiTagV1(), GetWorkspaceModuleAbiTagV1Length(),
		&RegisterWorkspaceTypesV1<TWorkspaceTypeList<WebProbe::Spinner, WebProbe::Streaming, WebProbe::Sound, WebProbe::RendererSwitch, WebProbe::LinkedChild>>
	};
	return &api;
}
