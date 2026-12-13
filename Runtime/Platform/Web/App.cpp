#include "Sailor.h"
#include "AssetRegistry/Prefab/PrefabImporter.h"
#include "Engine/GameObject.h"
#include "Components/CameraComponent.h"
#include "Components/SkyComponent.h"
#include "Components/RigidBodyComponent.h"
#include "Components/CollisionShapeComponent.h"
#include "Components/BuoyancyComponent.h"
#include "Components/UnknownComponent.h"
#include "ECS/TransformECS.h"
#include "ECS/LightingECS.h"
#include "Physics/JoltRuntime.h"
#include "Raytracing/SkyEnvironmentGenerator.h"
#include "Workspace/WorkspaceModuleApi.h"
#include "Platform/Web/Overlay.h"
#include <cstdarg>
#include <emscripten.h>

using namespace Sailor;

void Sailor::LogMessage(ELogSeverity severity, const char* format, ...)
{
	auto* stream = severity == ELogSeverity::Error ? stderr : stdout;
	va_list args;
	va_start(args, format);
	std::vfprintf(stream, format, args);
	va_end(args);
	std::fputc('\n', stream);
}

TUniquePtr<Platform::NativeWindow>& App::GetMainWindow()
{
	return s_pInstance->m_pMainWindow;
}

Platform::Window* App::GetMainWindowPlatform()
{
	return GetMainWindow().GetRawPtr();
}

App* App::s_pInstance = nullptr;
App::App() = default;
App::~App() = default;

App* App::GetInstance()
{
	return s_pInstance;
}

const Settings::GraphicsQualityProfile& App::GetActiveGraphicsSettings()
{
	static const Settings::GraphicsQualityProfile profile = []
	{
		Settings::GraphicsQualityProfile web;
		web.m_shadowDistance = 80.0f;
		web.m_shadowCascadeResolutions[0] = 2048;
		return web;
	}();
	return profile;
}

bool App::IsEditorMode() { return false; }
bool App::HasEditor() { return false; }
bool App::IsShutdownRequested() { return !GetMainWindow()->IsRunning(); }
void App::Stop() { GetMainWindow()->SetRunning(false); }

EAppInitializationResult App::Initialize(const char**, int32_t)
{
	s_pInstance = new App();
	GetMainWindow() = TUniquePtr<Platform::NativeWindow>::Make();
	AddSubmodule(TSubmodule<ECS::ECSFactory>::Make());
	AddSubmodule(TSubmodule<Physics::JoltRuntime>::Make());
	s_pInstance->m_initializationResult = EAppInitializationResult::Ready;
	return s_pInstance->m_initializationResult;
}

#if defined(SAILOR_WORKSPACE_MODULE)
extern "C" const Workspace::WorkspaceModuleApiV1* SailorGetWorkspaceModuleApiV1() noexcept;
#endif

namespace
{
	TUniquePtr<World> world;
	TVector<GameObjectPtr> objects;
	TVector<glm::mat4> transforms;
	FrameState previous;
	Web::Overlay overlay;

	// Borrowed views, valid until the next Tick. GPU buffer layouts are shared
	// with the desktop engine, including integer fields and std430 padding.
	struct WebFrame
	{
		const RHI::UboFrameData* frame;
		const glm::mat4* camera;
		const glm::mat4* models;
		const SkyParameters* sky;
		const RHI::RHILightShaderData* lights;
		uint32_t lightCount;
		uint32_t shadowLight;
		const Web::Overlay::Frame* ui;
	};
	static_assert(sizeof(WebFrame) == 8 * sizeof(uint32_t));
	static_assert(sizeof(RHI::UboFrameData) == 232);
	static_assert(sizeof(SkyParameters) == 124);
	static_assert(sizeof(RHI::RHILightShaderData) == 96);
	RHI::UboFrameData frameData{};
	const SkyParameters defaultSky{};
	glm::mat4 cameraWorld{ 1.0f };
	WebFrame view{};
	glm::vec4 fogSun[2]{};

#if defined(SAILOR_WORKSPACE_MODULE)
	void RegisterProject()
	{
		using namespace Sailor::Workspace;
		using Registrations = TVector<Reflection::WorkspaceTypeRegistration>;
		Registrations registrations;
		const auto* module = SailorGetWorkspaceModuleApiV1();
		const WorkspaceHostApiV1 host
		{
			sizeof(WorkspaceHostApiV1), WorkspaceHostApiVersion, &registrations,
			[](void* context, const WorkspaceTypeDescriptorV1* type) noexcept -> uint32_t
			{
				if (!context || !type || type->structSize < sizeof(WorkspaceTypeDescriptorV1) ||
					!type->typeInfo || !type->placementFactory)
				{
					return static_cast<uint32_t>(EWorkspaceModuleResult::InvalidArgument);
				}
				Reflection::WorkspaceTypeRegistration entry;
				entry.m_typeInfo = static_cast<const TypeInfo*>(type->typeInfo);
				entry.m_alignment = type->typeAlignment;
				const auto* defaults = entry.m_typeInfo->GetDefaultValues();
				if (!defaults || type->typeSize != entry.m_typeInfo->Size() || type->typeAlignment != entry.m_typeInfo->Alignment())
				{
					return static_cast<uint32_t>(EWorkspaceModuleResult::RegistrationFailed);
				}
				entry.m_defaultObject = Reflection::CreateReflectedData(*entry.m_typeInfo, YAML::Clone(*defaults));
				entry.m_placementFactory = [create = type->placementFactory](void* address) -> IReflectable*
				{
					return static_cast<Component*>(create(address));
				};
				static_cast<Registrations*>(context)->Add(std::move(entry));
				return static_cast<uint32_t>(EWorkspaceModuleResult::Success);
			}
		};
		std::string error;
		if (!module || module->structSize < sizeof(WorkspaceModuleApiV1) || module->apiVersion != WorkspaceModuleApiVersion ||
			!module->moduleName || !module->moduleNameLength || module->moduleNameLength > 4096 ||
			!module->registerTypes || module->registerTypes(&host) != 0 ||
			!Reflection::RegisterWorkspaceTypes(std::string(module->moduleName, module->moduleNameLength), std::move(registrations), error))
		{
			throw std::runtime_error("Cannot register workspace components. " + error);
		}
	}
#endif

	void LoadWorld(const YAML::Node& scene)
	{
		constexpr EWorldBehaviourMask mask = static_cast<uint8_t>(EWorldBehaviourBit::Tickable)
			| static_cast<uint8_t>(EWorldBehaviourBit::CallBeginPlay) | static_cast<uint8_t>(EWorldBehaviourBit::EcsTickable);
		world = TUniquePtr<World>::Make(scene["name"].as<std::string>("Sailor"), mask);
		for (const auto& record : scene["prefabs"])
		{
			auto prefab = PrefabPtr::Make(world->GetAllocator(), FileId::Invalid);
			prefab->Deserialize(record);
			for (const auto& component : prefab->GetComponents())
			{
				if (!component.IsValid())
				{
					throw std::runtime_error("Unregistered component " + component.GetTypeName());
				}
			}
			if (!world->Instantiate(prefab, EPrefabInstanceIdPolicy::RequireExact))
			{
				throw std::runtime_error("Cannot instantiate browser scene.");
			}
			for (const auto& source : prefab->GetGameObjects())
			{
				auto object = world->GetObjectByInstanceId(source.m_instanceId).DynamicCast<GameObject>();
				if (!object || object->GetComponent<UnknownComponent>())
				{
					throw std::runtime_error("Cannot load object " + source.m_name);
				}
				objects.Add(std::move(object));
			}
			prefab.ForcelyDestroyObject();
		}
		world->ResolveExternalDependencies();
		world->GetECS<TransformECS>()->Tick(0.0f);
		transforms.Resize(objects.Num());
	}
}

extern "C" EMSCRIPTEN_KEEPALIVE int SailorStart(const char* data, size_t length, int width, int height)
{
	try
	{
		App::Initialize();
		App::GetMainWindow()->SetRenderArea({ width, height });
		overlay.Initialize();
#if defined(SAILOR_WORKSPACE_MODULE)
		RegisterProject();
#endif
		LoadWorld(YAML::Load(std::string(data, length)));
		return objects.Num();
	}
	catch (const std::exception& error)
	{
		SAILOR_LOG_ERROR("Sailor startup failed. %s", error.what());
		return -1;
	}
}

extern "C" EMSCRIPTEN_KEEPALIVE const WebFrame* SailorTick(int time, int clientWidth, int clientHeight)
{
	try
	{
		auto& window = App::GetMainWindow();
		FrameState current(world.GetRawPtr(), time, Win32::GlobalInput::GetInputState(), window->GetCenterPointClient(), &previous);
		overlay.Begin(window->GetRenderArea(), clientWidth, clientHeight, current.GetDeltaTime());
		world->Tick(current);
		const auto* ui = overlay.End(window->GetRenderArea());
		if (App::IsShutdownRequested())
		{
			return nullptr;
		}
		previous = std::move(current);
		Math::Transform cameraTransform;
		CameraData camera;
		if (!world->GetECS<CameraECS>()->TryGetActiveCamera(cameraTransform, camera))
		{
			throw std::runtime_error("A game camera is required.");
		}

		cameraWorld = camera.GetInvViewMatrix();
		frameData = { camera.GetViewMatrix(), camera.GetProjectionMatrix(), camera.GetInvProjection(),
			cameraWorld[3], window->GetRenderArea(), { camera.GetZNear(), camera.GetZFar() },
			world->GetTime(), previous.GetDeltaTime() };
		for (size_t i = 0; i < objects.Num(); ++i)
		{
			transforms[i] = objects[i] ? objects[i]->GetTransformComponent().GetCachedWorldMatrix() : glm::mat4(0.0f);
		}
		const auto* lighting = world->GetECS<LightingECS>();
		const auto& lights = lighting->GetLightBuffer();
		const auto sky = lighting->GetSky();
		view = { &frameData, &cameraWorld, transforms.GetData(),
			sky ? &sky->GetSkyParameters() : &defaultSky, lights.GetData(),
			static_cast<uint32_t>(lights.Num()), lighting->GetShadowLightIndex(), ui };
		return &view;
	}
	catch (const std::exception& error)
	{
		SAILOR_LOG_ERROR("Sailor frame failed. %s", error.what());
		return nullptr;
	}
}

// Match AtmosphericFogNode's choice of sunlight after this frame's sky and lights have updated.
extern "C" EMSCRIPTEN_KEEPALIVE const glm::vec4* SailorFogSun(float red, float green, float blue)
{
	const glm::vec3 weight = glm::clamp(glm::vec3(red, green, blue), 0.0f, 1.0f);
	glm::vec3 direction = Math::vec3_Up;
	glm::vec3 illuminance{};
	if (glm::any(glm::greaterThan(weight, glm::vec3(0.0f))))
	{
		for (uint32_t i = 0; i < view.lightCount; ++i)
		{
			const auto& light = view.lights[i];
			if (light.m_type == static_cast<uint32_t>(ELightType::Directional))
			{
				direction = Math::SafeNormalize(-light.m_direction, Math::vec3_Up);
				illuminance = light.m_intensity * weight;
				break;
			}
		}
	}
	else
	{
		direction = Math::SafeNormalize(-glm::vec3(view.sky->m_lightDirection), Math::vec3_Up);
		illuminance = Raytracing::CalculateDirectSunIlluminance(*view.sky);
	}
	fogSun[0] = glm::vec4(direction, 0.0f);
	fogSun[1] = glm::vec4(illuminance, 0.0f);
	return fogSun;
}

extern "C" EMSCRIPTEN_KEEPALIVE bool SailorRunning()
{
	return !App::IsShutdownRequested();
}

extern "C" EMSCRIPTEN_KEEPALIVE void SailorResize(int width, int height)
{
	App::GetMainWindow()->SetRenderArea({ width, height });
}

extern "C" EMSCRIPTEN_KEEPALIVE bool SailorKey(uint32_t key, bool down)
{
	Win32::GlobalInput::ApplyEvent({ .m_type = Platform::InputEvent::Type::Key, .m_key = key, .m_bIsPressed = down });
	return ImGui::GetIO().WantCaptureKeyboard;
}

extern "C" EMSCRIPTEN_KEEPALIVE void SailorCharacter(uint32_t character)
{
	Win32::GlobalInput::ApplyEvent({ .m_type = Platform::InputEvent::Type::CharacterUtf16, .m_key = character });
}

extern "C" EMSCRIPTEN_KEEPALIVE void SailorButton(uint32_t button, bool down)
{
	const auto cursor = Win32::GlobalInput::GetInputState().GetCursorPos();
	Win32::GlobalInput::ApplyEvent({ .m_type = Platform::InputEvent::Type::MouseButton,
		.m_x = float(cursor.x), .m_y = float(cursor.y), .m_button = int(button), .m_bIsPressed = down });
}

extern "C" EMSCRIPTEN_KEEPALIVE void SailorMouse(int x, int y, float dx, float dy, float wheel)
{
	Win32::GlobalInput::ApplyEvent({ .m_type = Platform::InputEvent::Type::MousePos, .m_x = float(x), .m_y = float(y) });
	App::GetMainWindow()->AddMouseDelta({ dx, dy });
	if (wheel != 0)
	{
		Win32::GlobalInput::ApplyEvent({ .m_type = Platform::InputEvent::Type::MouseWheel, .m_y = wheel });
	}
}

extern "C" EMSCRIPTEN_KEEPALIVE void SailorFocus(bool active)
{
	App::GetMainWindow()->SetActive(active);
	Win32::GlobalInput::ApplyEvent({ .m_type = Platform::InputEvent::Type::Focus, .m_bIsPressed = active });
}
