#include "Sailor.h"
#include "AssetRegistry/FrameGraph/FrameGraphImporter.h"
#include "FrameGraph/FrameGraphNode.h"
#include "Platform/Web/Assets.h"
#include "AssetRegistry/Animation/AnimationControllerImporter.h"
#include "AssetRegistry/Animation/AnimationImporter.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Shader/ShaderAssetInfo.h"
#include "AssetRegistry/World/WorldPrefabImporter.h"
#include "Engine/GameObject.h"
#include "Components/CameraComponent.h"
#include "Components/WorldStreamingComponent.h"
#include "Components/LandscapeComponent.h"
#include "Components/AnimatorComponent.h"
#include "Components/MeshRendererComponent.h"
#include "Components/ReflectionProbeComponent.h"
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
#include "Platform/Web/Package.h"
#include "Settings/GraphicsSettingsReflection.h"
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

namespace
{
	Settings::GraphicsQualityProfile profile;
	Settings::EGraphicsQuality activeQuality;

	Settings::EGraphicsQuality LoadGraphics(const YAML::Node& catalog)
	{
		const auto quality = magic_enum::enum_cast<Settings::EGraphicsQuality>(catalog["quality"].Scalar());
		if (!quality)
		{
			throw std::runtime_error("Unknown graphics quality preset.");
		}

		// Fill partial game presets from the same defaults as a desktop build,
		// then apply the engine's scalar, contact-shadow and cascade checks.
		using Preset = YAML::convert<Settings::GraphicsQualityProfile>;
		profile = Settings::GraphicsSettings().GetProfile(*quality);
		auto values = Preset::encode(profile);
		// The shared decoder derives an omitted hysteresis from the texture budget.
		values.remove("textureStreamingHysteresisMiB");
		for (const auto& entry : catalog["graphics"])
		{
			const auto& name = entry.first.Scalar();
			if (name != "runtimeGIProbes" && name != "maxGiProbeStatesPerSnapshot")
			{
				values[name] = entry.second;
			}
		}
		Preset::decode(values, profile);
		profile.m_bEnableGlobalIllumination = false;
		if (profile.m_shadowCascadeCount > 4u)
		{
			throw std::runtime_error("WebGPU supports up to four shadow cascades.");
		}
		return *quality;
	}
}

Settings::EGraphicsQuality App::GetActiveGraphicsQuality()
{
	return activeQuality;
}

const Settings::GraphicsQualityProfile& App::GetActiveGraphicsSettings()
{
	return profile;
}

const Workspace::WorkspaceContext& App::GetWorkspaceContext()
{
	static const Workspace::WorkspaceContext workspace;
	return workspace;
}

bool App::IsEditorMode() { return false; }
bool App::HasEditor() { return false; }
bool App::IsShutdownRequested() { return !GetMainWindow()->IsRunning(); }
void App::Stop() { GetMainWindow()->SetRunning(false); }

EAppInitializationResult App::Initialize(const char**, int32_t)
{
	s_pInstance = new App();
	GetMainWindow() = TUniquePtr<Platform::NativeWindow>::Make();
	AddSubmodule(TSubmodule<Tasks::Scheduler>::Make());
	AddSubmodule(TSubmodule<ECS::ECSFactory>::Make());
	AddSubmodule(TSubmodule<AssetRegistry>::Make());
	AddSubmodule(TSubmodule<Framegraph::FrameGraphBuilder>::Make());
	auto* registry = GetSubmodule<AssetRegistry>();
	AddSubmodule(TSubmodule<ShaderAssetInfoHandler>::Make(registry));
	AddSubmodule(TSubmodule<TextureAssetInfoHandler>::Make(registry));
	AddSubmodule(TSubmodule<FrameGraphAssetInfoHandler>::Make(registry));
	AddSubmodule(TSubmodule<ModelAssetInfoHandler>::Make(registry));
	AddSubmodule(TSubmodule<MaterialAssetInfoHandler>::Make(registry));
	AddSubmodule(TSubmodule<AnimationAssetInfoHandler>::Make(registry));
	AddSubmodule(TSubmodule<AnimationControllerAssetInfoHandler>::Make(registry));
	AddSubmodule(TSubmodule<AnimationSetAssetInfoHandler>::Make(registry));
	AddSubmodule(TSubmodule<PrefabAssetInfoHandler>::Make(registry));
	AddSubmodule(TSubmodule<WorldPrefabAssetInfoHandler>::Make(registry));
	AddSubmodule(TSubmodule<PrefabImporter>::Make(GetSubmodule<PrefabAssetInfoHandler>()));
	AddSubmodule(TSubmodule<WorldPrefabImporter>::Make(GetSubmodule<WorldPrefabAssetInfoHandler>()));
	AddSubmodule(TSubmodule<ShaderCompiler>::Make(GetSubmodule<ShaderAssetInfoHandler>()));
	AddSubmodule(TSubmodule<TextureImporter>::Make(GetSubmodule<TextureAssetInfoHandler>()));
	AddSubmodule(TSubmodule<FrameGraphImporter>::Make(GetSubmodule<FrameGraphAssetInfoHandler>(),
		[](const FileId& id, RHI::RHIFrameGraph& graph) { Web::Package::Get().BindSamplers(id, graph); }));
	AddSubmodule(TSubmodule<MaterialImporter>::Make(GetSubmodule<MaterialAssetInfoHandler>()));
	AddSubmodule(TSubmodule<AnimationImporter>::Make(GetSubmodule<AnimationAssetInfoHandler>()));
	AddSubmodule(TSubmodule<AnimationControllerImporter>::Make(GetSubmodule<AnimationControllerAssetInfoHandler>(),
		GetSubmodule<AnimationSetAssetInfoHandler>()));
	AddSubmodule(TSubmodule<ModelImporter>::Make(GetSubmodule<ModelAssetInfoHandler>(), GetSubmodule<Tasks::Scheduler>(), registry));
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
	uint32_t objectCount = 0;
	TVector<GameObjectPtr> speakers;
	TVector<glm::mat4> speakerTransforms;
	TVector<glm::mat4> transforms;
	TVector<uint32_t> sources;
	TVector<TObjectPtr<WorldStreamingComponent>> streams;
	FrameState previous;
	Web::Overlay overlay;
	glm::mat4 cameraWorld{ 1.0f };

	struct AudioTransforms
	{
		const glm::mat4* listener;
		const glm::mat4* sources;
	};
	AudioTransforms audio{};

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
		TVector<TPair<GameObjectPtr, InstanceId>> parents;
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
			auto root = world->Instantiate(prefab, EPrefabInstanceIdPolicy::RequireExact);
			if (!root)
			{
				throw std::runtime_error("Cannot instantiate browser scene.");
			}
			if (const auto parent = record["parentInstanceId"].as<InstanceId>(InstanceId::Invalid))
			{
				parents.Add({ root, parent });
			}
			for (const auto& source : prefab->GetGameObjects())
			{
				auto object = world->GetObjectByInstanceId(source.m_instanceId).DynamicCast<GameObject>();
				if (!object || object->GetComponent<UnknownComponent>())
				{
					throw std::runtime_error("Cannot load object " + source.m_name);
				}
				if (auto stream = object->GetComponent<WorldStreamingComponent>())
				{
					if (!stream->PrepareManifest())
					{
						throw std::runtime_error("Invalid world chunk manifest " + stream->GetManifestPath());
					}
					streams.Add(std::move(stream));
				}
				++objectCount;
			}
			prefab.ForcelyDestroyObject();
		}
		for (auto& pair : parents)
		{
			const auto parent = world->GetObjectByInstanceId(pair.m_second).DynamicCast<GameObject>();
			if (!parent || pair.m_first == parent)
			{
				throw std::runtime_error("Invalid prefab parent " + pair.m_second.ToString());
			}
			pair.m_first->SetParent(parent);
			if (pair.m_first->GetParent() != parent)
			{
				throw std::runtime_error("Cannot attach prefab to " + pair.m_second.ToString());
			}
		}
		world->ResolveExternalDependencies();
	}

	void StartGame(const YAML::Node& scene, const YAML::Node& catalog)
	{
		constexpr EWorldBehaviourMask mask = static_cast<uint8_t>(EWorldBehaviourBit::Tickable)
			| static_cast<uint8_t>(EWorldBehaviourBit::CallBeginPlay) | static_cast<uint8_t>(EWorldBehaviourBit::EcsTickable);
		world = TUniquePtr<World>::Make(scene["name"].as<std::string>("Sailor"), mask);
		AssetRegistry::Source::Get().LoadPackage(catalog["assets"], world->GetAllocator());
		ShaderCompiler::Source::Get().LoadAssets(catalog["shaders"]);
		LoadWorld(scene);
		for (const auto& owner : catalog["audioOwners"])
		{
			speakers.Add(world->GetObjectByInstanceId(owner.as<InstanceId>()).DynamicCast<GameObject>());
		}
		speakerTransforms.Resize(speakers.Num());
		for (const auto& record : catalog["landscapes"])
		{
			auto owner = world->GetObjectByInstanceId(record["owner"].as<InstanceId>()).DynamicCast<GameObject>();
			auto component = owner ? owner->GetComponent<LandscapeComponent>() : TObjectPtr<LandscapeComponent>{};
			if (!component)
			{
				throw std::runtime_error("Missing landscape component.");
			}
			world->GetECS<LandscapeECS>()->Configure(component->GetComponentIndex(), record);
		}
		world->GetECS<TransformECS>()->Tick(0.0f);
	}

}

extern "C" EMSCRIPTEN_KEEPALIVE int SailorStartPackage(const char* data, size_t length, int width, int height,
	const char* catalog, size_t catalogLength, const char* resources, size_t resourceLength)
{
	try
	{
		const auto manifest = YAML::Load(std::string(catalog, catalogLength));
		if (manifest["version"].as<uint32_t>(0) != 5)
		{
			throw std::runtime_error("Unsupported asset catalog version.");
		}
		activeQuality = LoadGraphics(manifest);
		App::Initialize();
		Web::Package::Get().Prepare(Web::Json::parse(resources, resources + resourceLength));
		App::GetMainWindow()->SetRenderArea({ width, height });
		overlay.Initialize();
#if defined(SAILOR_WORKSPACE_MODULE)
		RegisterProject();
#endif
		StartGame(YAML::Load(std::string(data, length)), manifest);
		return objectCount;
	}
	catch (const std::exception& error)
	{
		SAILOR_LOG_ERROR("Sailor startup failed. %s", error.what());
		return -1;
	}
}

// Polled only while the initial loading screen is visible.
extern "C" EMSCRIPTEN_KEEPALIVE const uint32_t* SailorStreamProgress()
{
	static uint32_t progress[3];
	progress[0] = progress[1] = progress[2] = 0;
	for (const auto& stream : streams)
	{
		if (stream)
		{
			const auto stats = stream->GetStatistics();
			progress[0] += stats.m_fullChunks + stats.m_proxyChunks;
			progress[1] += stats.m_bHasObserver ? stats.m_queuedChunks : 1;
			progress[2] |= stats.m_bFailed;
		}
	}
	return streams.IsEmpty() ? nullptr : progress;
}

// The build validator publishes the effective settings, including engine defaults.
extern "C" EMSCRIPTEN_KEEPALIVE bool SailorInitRenderer(const uint8_t* data, size_t length,
	const uint8_t* geometry, size_t bytes, const uint8_t* clouds, size_t cloudBytes)
{
	try
	{
		Web::Initialize(*world, data, length, geometry, bytes, clouds, cloudBytes);
		return true;
	}
	catch (const std::exception& error)
	{
		SAILOR_LOG_ERROR("Renderer startup failed. %s", error.what());
		return false;
	}
}

extern "C" EMSCRIPTEN_KEEPALIVE const float* SailorGraphics()
{
	const auto& c = profile.m_contactShadows;
	static const float graphics[] = {
		profile.m_resolutionFactor, float(profile.m_fpsCap), float(profile.m_msaaSamples), float(profile.m_skyResolution),
		profile.m_cloudsResolutionMultiplier, float(profile.m_bCloudsDithering), float(profile.m_vegetationInstanceBudget),
		float(profile.m_lodBias), c.m_strength, c.m_distance, c.m_rayLength, float(c.m_steps), c.m_thickness, c.m_bias,
		float(profile.GetShadowCascadeResolution(0)), float(profile.GetShadowCascadeResolution(1)),
		float(profile.GetShadowCascadeResolution(2)), float(profile.GetShadowCascadeResolution(3)),
		float(profile.m_maxResolution.m_width), float(profile.m_maxResolution.m_height)
	};
	return graphics;
}

extern "C" EMSCRIPTEN_KEEPALIVE const AudioTransforms* SailorTick(int time, int clientWidth, int clientHeight, bool warming)
{
	try
	{
		auto& window = App::GetMainWindow();
		FrameState current(world.GetRawPtr(), time, Win32::GlobalInput::GetInputState(), window->GetCenterPointClient(), &previous);
		overlay.Begin(window->GetRenderArea(), clientWidth, clientHeight, current.GetDeltaTime());
		world->ResolveExternalDependencies();
		world->Tick(current);
		const auto* ui = overlay.End(window->GetRenderArea());
		if (App::IsShutdownRequested())
		{
			return nullptr;
		}
		App::GetSubmodule<WorldPrefabImporter>()->CollectGarbage();
		App::GetSubmodule<ModelImporter>()->CollectGarbage();
		App::GetSubmodule<MaterialImporter>()->CollectGarbage();
		App::GetSubmodule<TextureImporter>()->CollectGarbage();
		App::GetSubmodule<AnimationImporter>()->CollectGarbage();
		previous = std::move(current);
		if (warming)
		{
			// BeginPlay and world streaming still tick behind the loading screen.
			return &audio;
		}
		Math::Transform cameraTransform;
		CameraData camera;
		if (!world->GetECS<CameraECS>()->TryGetActiveCamera(cameraTransform, camera))
		{
			throw std::runtime_error("A game camera is required.");
		}

		cameraWorld = camera.GetInvViewMatrix();
		sources.Clear(false);
		transforms.Clear(false);
		const auto& terrain = world->GetECS<LandscapeECS>()->Collect(glm::vec3(cameraWorld[3]), Web::Package::Get().GetModelCount(), sources, transforms);
		Web::Render({ *world, previous, sources, transforms, terrain, ui });
		for (size_t i = 0; i < speakers.Num(); ++i)
		{
			speakerTransforms[i] = speakers[i] ? speakers[i]->GetTransformComponent().GetCachedWorldMatrix() : glm::mat4(0.0f);
		}
		audio = { &cameraWorld, speakerTransforms.GetData() };
		return &audio;
	}
	catch (const std::exception& error)
	{
		SAILOR_LOG_ERROR("Sailor frame failed. %s", error.what());
		return nullptr;
	}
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
	if (down)
	{
		App::GetMainWindow()->ConsumeMouseDelta();
	}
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
