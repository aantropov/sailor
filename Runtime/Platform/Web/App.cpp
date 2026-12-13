#include "Sailor.h"
#include "AssetRegistry/Prefab/PrefabImporter.h"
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
#include "Platform/Web/FileSystem.h"
#include "Platform/Web/ShadowViews.h"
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

	void LoadGraphics(const YAML::Node& scene)
	{
		const auto quality = magic_enum::enum_cast<Settings::EGraphicsQuality>(scene["quality"].Scalar());
		if (!quality)
		{
			throw std::runtime_error("Unknown graphics quality preset.");
		}

		// Fill partial game presets from the same defaults as a desktop build,
		// then apply the engine's scalar, contact-shadow and cascade checks.
		using Preset = YAML::convert<Settings::GraphicsQualityProfile>;
		auto values = Preset::encode(Settings::GraphicsSettings().GetProfile(*quality));
		for (const auto& entry : scene["graphics"])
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
	}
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
	AddSubmodule(TSubmodule<ECS::ECSFactory>::Make());
	AddSubmodule(TSubmodule<AssetRegistry>::Make());
	AddSubmodule(TSubmodule<AnimationImporter>::Make());
	AddSubmodule(TSubmodule<ModelImporter>::Make());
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
	TVector<uint32_t> skeletonOffsets;
	TVector<uint32_t> sources;
	TVector<TObjectPtr<WorldStreamingComponent>> streams;
	uint32_t meshCount = 0;
	FrameState previous;
	Web::Overlay overlay;
	Web::ShadowViews shadows;

	// Borrowed views, valid until the next Tick. GPU buffer layouts are shared
	// with the desktop engine, including integer fields and std430 padding.
	struct WebCamera
	{
		RHI::UboFrameData frame;
		glm::mat4 transform;
		uint32_t target;
		const Web::ShadowViews::Frame* shadows;
		uint32_t history;
		const uint8_t* lods;
	};
	static_assert(sizeof(WebCamera) == 78 * sizeof(uint32_t));
	TVector<WebCamera> cameras;
	TVector<Web::ShadowViews> cameraShadows;
	TVector<TVector<uint8_t>> cameraLods;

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
		const glm::mat4* bones;
		uint32_t boneCount;
		const uint32_t* skeletons;
		const Web::ShadowViews::Frame* shadows;
		const uint32_t* sources;
		uint32_t objectCount;
		const Web::TerrainMesh* terrain;
		uint32_t terrainCount;
		const WebCamera* cameras;
		uint32_t cameraCount;
		uint32_t history;
		ReflectionProbeRenderState::Probe* probes;
		int32_t solarMinute;
		const uint8_t* lods;
	};
	static_assert(sizeof(WebFrame) == 22 * sizeof(uint32_t));
	static_assert(sizeof(RHI::UboFrameData) == 232);
	static_assert(offsetof(RHI::UboFrameData, m_viewportSize) == 52 * sizeof(float));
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

	void LoadWorld(const YAML::Node& scene, const uint8_t* bytes, size_t byteCount)
	{
		Web::MountFiles(scene["files"], bytes, byteCount);
		LoadGraphics(scene);
		constexpr EWorldBehaviourMask mask = static_cast<uint8_t>(EWorldBehaviourBit::Tickable)
			| static_cast<uint8_t>(EWorldBehaviourBit::CallBeginPlay) | static_cast<uint8_t>(EWorldBehaviourBit::EcsTickable);
		world = TUniquePtr<World>::Make(scene["name"].as<std::string>("Sailor"), mask);
		App::GetSubmodule<AssetRegistry>()->LoadPackage(scene["assets"], world->GetAllocator(), bytes, byteCount);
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
				if (auto mesh = object->GetComponent<MeshRendererComponent>())
				{
					mesh->GetData().m_webObject = objects.Num();
				}
				objects.Add(std::move(object));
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
		meshCount = scene["meshes"].as<uint32_t>(0);
		for (const auto& record : scene["landscapes"])
		{
			const size_t index = record["object"].as<size_t>();
			if (index >= objects.Num() || !objects[index]->GetComponent<LandscapeComponent>())
			{
				throw std::runtime_error("Missing landscape component.");
			}
			const auto component = objects[index]->GetComponent<LandscapeComponent>();
			world->GetECS<LandscapeECS>()->Configure(component->GetComponentIndex(), record, bytes, byteCount);
		}
		for (const auto& stream : scene["streams"])
		{
			const auto index = stream["object"].as<size_t>();
			if (index >= objects.Num())
			{
				throw std::runtime_error("Missing world chunk owner.");
			}
			auto component = objects[index]->GetComponent<WorldStreamingComponent>();
			if (!component)
			{
				throw std::runtime_error("Missing world streaming component.");
			}
			component->Configure(stream["manifest"].as<std::string>());
			streams.Add(std::move(component));
		}
		world->GetECS<TransformECS>()->Tick(0.0f);
	}

	const uint8_t* SelectLods(const CameraData& camera, const Web::ShadowViews::Frame& maps, TVector<uint8_t>& lods)
	{
		// Store one row per projection. A camera LOD change alone must not dirty
		// a cached shadow when the silhouette in light space is unchanged.
		lods.Resize(sources.Num() * (maps.count + 1u));
		std::fill(lods.begin(), lods.end(), 0);
		const auto& meshes = world->GetECS<StaticMeshRendererECS>()->GetMeshes();
		for (size_t i = 0; i < meshes.Num(); ++i)
		{
			const auto& mesh = meshes[i];
			if (!mesh.GetOwner() || !mesh.m_webLods)
			{
				continue;
			}
			const auto index = mesh.m_webObject == UINT32_MAX ? objects.Num() + i : mesh.m_webObject;
			auto bounds = mesh.m_webBounds;
			bounds.Apply(transforms[index]);
			const float coverage = RHI::CalculateScreenCoverage(bounds, camera.GetViewMatrix(), camera.GetProjectionMatrix());
			lods[index] = static_cast<uint8_t>(mesh.ResolveLod(coverage, mesh.m_webLods + 1));
			for (uint32_t slot = 0; slot < maps.count; ++slot)
			{
				const float projected = RHI::CalculateScreenCoverage(bounds, glm::mat4(1.0f), maps.matrices[slot]);
				lods[(slot + 1u) * sources.Num() + index] = static_cast<uint8_t>(
					mesh.ResolveLod(projected, mesh.m_webLods + 1));
			}
		}
		world->GetECS<LandscapeECS>()->SelectLods(glm::vec3(camera.GetInvViewMatrix()[3]), lods);
		return lods.GetData();
	}

	void CollectMeshes(bool hasAnimation)
	{
		// Startup slots also drive positional audio. Extra renderers are created by
		// game code or streamed prefabs and keep their ECS slot across frames.
		const auto& meshes = world->GetECS<StaticMeshRendererECS>()->GetMeshes();
		size_t count = objects.Num();
		for (size_t i = 0; i < meshes.Num(); ++i)
		{
			if (meshes[i].GetOwner() && meshes[i].m_webObject == UINT32_MAX)
			{
				count = objects.Num() + i + 1;
			}
		}
		transforms.Resize(count);
		skeletonOffsets.Resize(count);
		sources.Resize(count);
		for (size_t i = 0; i < count; ++i)
		{
			sources[i] = UINT32_MAX;
			skeletonOffsets[i] = AnimatorComponentData::InvalidGpuOffset;
			transforms[i] = i < objects.Num() && objects[i]
				? objects[i]->GetTransformComponent().GetCachedWorldMatrix() : glm::mat4(0.0f);
		}
		for (size_t i = 0; i < meshes.Num(); ++i)
		{
			const auto& mesh = meshes[i];
			if (!mesh.GetOwner() || mesh.m_webSource == UINT32_MAX)
			{
				continue;
			}
			const size_t index = mesh.m_webObject == UINT32_MAX ? objects.Num() + i : mesh.m_webObject;
			auto* owner = static_cast<GameObject*>(mesh.GetOwner().GetRawPtr());
			// The two high bits select dynamic shadow casters and vegetation
			// without shadows. The low 30 bits are the immutable mesh index.
			sources[index] = mesh.m_webSource | (owner->GetMobilityType() == EMobilityType::Static ? 0u : 0x40000000u);
			if (index >= objects.Num())
			{
				transforms[index] = owner->GetTransformComponent().GetCachedWorldMatrix();
			}
			if (hasAnimation)
			{
				if (auto animator = owner->GetComponent<AnimatorComponent>())
				{
					skeletonOffsets[index] = animator->GetSkeletonOffset();
				}
			}
		}
	}
}

extern "C" EMSCRIPTEN_KEEPALIVE int SailorStart(const char* data, size_t length, int width, int height,
	const uint8_t* bytes, size_t byteCount)
{
	try
	{
		App::Initialize();
		App::GetMainWindow()->SetRenderArea({ width, height });
		overlay.Initialize();
#if defined(SAILOR_WORKSPACE_MODULE)
		RegisterProject();
#endif
		LoadWorld(YAML::Load(std::string(data, length)), bytes, byteCount);
		return objects.Num();
	}
	catch (const std::exception& error)
	{
		SAILOR_LOG_ERROR("Sailor startup failed. %s", error.what());
		return -1;
	}
}

extern "C" EMSCRIPTEN_KEEPALIVE const WorldStreamingComponent::Request* SailorChunkRequests(size_t stream)
{
	return stream < streams.Num() && streams[stream] ? streams[stream]->GetRequests() : nullptr;
}

extern "C" EMSCRIPTEN_KEEPALIVE bool SailorPublishChunk(size_t stream, size_t index, uint32_t detail,
	const char* data, size_t length)
{
	try
	{
		return stream < streams.Num() && streams[stream] && streams[stream]->Publish(index, detail,
			data ? std::string_view(data, length) : std::string_view());
	}
	catch (const std::exception& error)
	{
		SAILOR_LOG_ERROR("Sailor chunk failed. %s", error.what());
		return false;
	}
}

// The build validator publishes the effective settings, including engine defaults.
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

		const auto size = window->GetRenderArea();
		const auto extent = profile.GetRenderExtent({ static_cast<uint32_t>(size.x), static_cast<uint32_t>(size.y) });
		cameraWorld = camera.GetInvViewMatrix();
		frameData = { camera.GetViewMatrix(), camera.GetProjectionMatrix(), camera.GetInvProjection(),
			cameraWorld[3], glm::ivec2(extent.m_width, extent.m_height), { camera.GetZNear(), camera.GetZFar() },
			world->GetTime(), previous.GetDeltaTime() };
		const auto& bones = world->GetECS<AnimationECS>()->GetBoneMatrices();
		CollectMeshes(!bones.IsEmpty());
		const auto& terrain = world->GetECS<LandscapeECS>()->Collect(glm::vec3(cameraWorld[3]), meshCount, sources, transforms);
		while (skeletonOffsets.Num() < sources.Num())
		{
			skeletonOffsets.Add(AnimatorComponentData::InvalidGpuOffset);
		}
		const auto* lighting = world->GetECS<LightingECS>();
		const auto& views = world->GetECS<CameraECS>()->GetActiveCameras();
		cameras.Clear(false);
		cameraShadows.Resize(views.Num());
		cameraLods.Resize(views.Num() + 1);
		for (const auto& other : views)
		{
			if (const auto target = other.GetRenderTarget())
			{
				const auto* projections = cameraShadows[cameras.Num()].Update(other, *lighting);
				const auto transform = other.GetInvViewMatrix();
				const glm::ivec2 extent(target->GetWidth(), target->GetHeight());
				cameras.Add({ { other.GetViewMatrix(), other.GetProjectionMatrix(), other.GetInvProjection(), transform[3],
					extent, { other.GetZNear(), other.GetZFar() }, world->GetTime(), previous.GetDeltaTime() },
					transform, target->m_webIndex, projections,
					static_cast<uint32_t>(other.GetMotionHistoryRevision()), SelectLods(other, *projections, cameraLods[cameras.Num() + 1]) });
			}
		}
		const auto* projections = shadows.Update(camera, *lighting);
		const auto& lights = lighting->GetLightBuffer();
		const auto sky = lighting->GetSky();
		view = { &frameData, &cameraWorld, transforms.GetData(),
			sky ? &sky->GetSkyParameters() : &defaultSky, lights.GetData(),
			static_cast<uint32_t>(lights.Num()), lighting->GetShadowLightIndex(), ui,
			bones.GetData(), static_cast<uint32_t>(bones.Num()), skeletonOffsets.GetData(),
			projections, sources.GetData(), static_cast<uint32_t>(transforms.Num()),
			terrain.GetData(), static_cast<uint32_t>(terrain.Num()), cameras.GetData(),
			static_cast<uint32_t>(cameras.Num()), static_cast<uint32_t>(camera.GetMotionHistoryRevision()),
			world->GetECS<ReflectionsECS>()->GetRenderState()->GetProbes(), sky ? sky->GetSolarMinute() : -1,
			SelectLods(camera, *projections, cameraLods[0]) };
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
