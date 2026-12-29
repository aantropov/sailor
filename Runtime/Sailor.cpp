#include "Sailor.h"
#include "AssetRegistry/AssetModules.h"
#include "AssetRegistry/World/WorldDependencies.h"
#include "Workspace/WorkspacePackage.h"
#include "Platform/Time.h"
#include "Editor/EditorRuntimeBridge.h"
#include "AssetRegistry/GlobalIllumination/GIProbesAssetInfo.h"
#include "AssetRegistry/GlobalIllumination/GIProbesImporter.h"
#include "Core/Reflection.h"
#if defined(_WIN32)
#include "Platform/Win32/ConsoleWindow.h"
#endif
#include "Platform/Win32/Input.h"
#if defined(SAILOR_BUILD_WITH_VULKAN)
#include "GraphicsDriver/Vulkan/VulkanApi.h"
#endif
#include "Tasks/Scheduler.h"
#include "Tasks/Tasks.h"
#include "Physics/JoltRuntime.h"
#include "Audio/AudioSystem.h"
#include "RHI/Renderer.h"
#include "Core/Submodule.h"
#include "Containers/Vector.h"
#include "Containers/Set.h"
#include <sstream>
#include "Containers/Map.h"
#include "Containers/List.h"
#include "Containers/Octree.h"
#include "Engine/EngineLoop.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <cstring>
#include <mutex>
#include <thread>
#include "Memory/MemoryBlockAllocator.hpp"
#include "FrameGraph/RHIFrameGraph.h"
#include "FrameGraph/EditorReadbackNode.h"
#include "ECS/TransformECS.h"
#include "Submodules/RenderDocApi.h"
#include "Submodules/ImGuiApi.h"
#include "Raytracing/PathTracer.h"
#include "Submodules/Editor.h"
#include "Engine/InstanceId.h"
#include "Workspace/WorkspaceModuleManager.h"
#include "Workspace/WorkspacePathEncoding.h"
#include "YamlExceptionBoundary.h"
#include <atomic>

#if defined(_WIN32)
#include <timeapi.h>
#elif defined(SAILOR_IOS)
#include <os/proc.h>
#include "Platform/iOS/PlayerProfile.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "RHI/GraphicsDriver.h"
#endif

using namespace Sailor;
using namespace Sailor::RHI;

App* App::s_pInstance = nullptr;
std::string App::s_workspace = "../";

namespace
{
	Settings::GraphicsSettingsState g_graphicsSettingsState{};
	bool g_updateWindowTitle = true;
	std::atomic<Settings::ERenderStatsMode> g_renderStatsMode{ Settings::ERenderStatsMode::None };
	std::atomic<RHI::ESceneViewRenderMode> g_editorRenderMode{ RHI::ESceneViewRenderMode::Lit };
}

App::App() = default;
App::~App() = default;

const char* App::GetEngineVersion()
{
	return SAILOR_ENGINE_VERSION;
}

App* App::GetInstance()
{
	return s_pInstance;
}

const std::string& App::GetWorkspace()
{
	return s_workspace;
}

const Workspace::WorkspaceContext& App::GetWorkspaceContext()
{
	check(s_pInstance);
	return s_pInstance->m_workspaceContext;
}

const Workspace::WorkspaceModuleManager* App::GetWorkspaceModuleManager()
{
	return s_pInstance ? s_pInstance->m_pWorkspaceModuleManager.GetRawPtr() : nullptr;
}

const Settings::GraphicsSettings& App::GetGraphicsSettings()
{
	return g_graphicsSettingsState.m_projectSettings;
}

const Settings::GraphicsQualityProfile& App::GetActiveGraphicsSettings()
{
	return GetGraphicsSettings().GetProfile(GetActiveGraphicsQuality());
}

Settings::EGraphicsQualitySelection App::GetSelectedGraphicsQuality()
{
	return g_graphicsSettingsState.m_editorSettings.m_selectedQuality;
}

const Settings::EditorGraphicsSettings& App::GetEditorGraphicsSettings()
{
	return g_graphicsSettingsState.m_editorSettings;
}

Settings::EGraphicsQuality App::GetActiveGraphicsQuality()
{
	return ResolveActiveQuality(g_graphicsSettingsState.m_activeQuality);
}

Settings::ERenderStatsMode App::GetRenderStatsMode()
{
	return g_renderStatsMode.load(std::memory_order_acquire);
}

bool App::SetRenderStatsMode(Settings::ERenderStatsMode mode)
{
	if (g_renderStatsMode.exchange(mode, std::memory_order_acq_rel) != mode)
	{
		if (auto renderer = GetSubmodule<RHI::Renderer>())
		{
			renderer->RefreshGpuTimings();
		}
	}
	return true;
}

RHI::ESceneViewRenderMode App::GetEditorRenderMode()
{
	return g_editorRenderMode.load(std::memory_order_acquire);
}

bool App::SetEditorRenderMode(RHI::ESceneViewRenderMode mode)
{
	g_editorRenderMode.store(mode, std::memory_order_release);
	return true;
}

namespace
{
	enum class EEngineMainLoopState : uint8_t
	{
		Pending,
		Running,
		Exited
	};

	std::mutex g_engineMainThreadDispatchMutex;
	EEngineMainLoopState g_engineMainLoopState = EEngineMainLoopState::Pending;
	bool g_engineShuttingDown = false;
	bool g_engineStopRequested = false;
	thread_local bool g_bExecutingEngineMainThreadDispatch = false;
	std::mutex g_engineShutdownMutex;
	std::condition_variable g_engineShutdownCondition;
	bool g_engineShutdownInProgress = false;
	std::thread::id g_engineShutdownOwner{};

	class TEngineShutdownCompletion final
	{
	public:
		~TEngineShutdownCompletion()
		{
			{
				const std::lock_guard<std::mutex> shutdownLock(
					g_engineShutdownMutex);
				g_engineShutdownInProgress = false;
				g_engineShutdownOwner = {};
			}
			g_engineShutdownCondition.notify_all();
		}
	};

	void ProcessPendingEngineMainThreadTasks(Tasks::Scheduler* scheduler)
	{
		if (!scheduler)
		{
			return;
		}

		const bool bWasExecutingDispatch = g_bExecutingEngineMainThreadDispatch;
		g_bExecutingEngineMainThreadDispatch = true;
		scheduler->ProcessTasksOnMainThread();
		g_bExecutingEngineMainThreadDispatch = bWasExecutingDispatch;
	}

	bool ContainsWorkspaceManifest(const std::filesystem::path& root)
	{
		std::error_code error;
		if (!std::filesystem::is_directory(root, error) || error)
		{
			return false;
		}

		if (std::filesystem::is_regular_file(root / "workspace.sailor", error) && !error)
		{
			return true;
		}

		error.clear();
		for (std::filesystem::directory_iterator it(root, error), end;
			!error && it != end;
			it.increment(error))
		{
			std::string extension = Workspace::PathToUtf8(it->path().extension());
			std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char character)
				{
					return static_cast<char>(std::tolower(character));
				});
			if (it->is_regular_file(error) && !error && extension == ".sailor")
			{
				return true;
			}
		}

		return false;
	}

	std::filesystem::path SelectWorkspaceRoot(const AppArgs& params)
	{
		if (!params.m_workspace.empty())
		{
			return Workspace::PathFromUtf8(params.m_workspace);
		}

		const std::filesystem::path requestedManifest =
			Workspace::PathFromUtf8(params.m_workspaceManifest);
		if (requestedManifest.is_absolute())
		{
			return requestedManifest.parent_path();
		}

		const std::filesystem::path current = std::filesystem::current_path();
		const std::filesystem::path parent = current.parent_path();
		std::error_code contentError;
		const bool bHasLegacyContent = std::filesystem::is_directory(
			current / "Content",
			contentError) && !contentError;
		if (ContainsWorkspaceManifest(current) ||
			(!ContainsWorkspaceManifest(parent) && bHasLegacyContent))
		{
			return current;
		}

		return parent;
	}

	void WaitForAssetTasks()
	{
		if (auto* scheduler = App::GetSubmodule<Tasks::Scheduler>())
		{
			scheduler->WaitIdle({
				EThreadType::Worker,
				EThreadType::Render,
				EThreadType::RHI
			});
		}
	}

	AssetRegistry* InitializeAssetImporters(bool bCpuOnly)
	{
		auto* registry = RegisterAssetModules(bCpuOnly);
		auto* probes = App::AddSubmodule(TSubmodule<GIProbesAssetInfoHandler>::Make(registry));
		if (!bCpuOnly)
		{
			App::AddSubmodule(TSubmodule<GIProbesImporter>::Make(probes));
		}
		return registry;
	}

	bool ReloadAssetsOnEngineMainThread()
	{
		auto* assetRegistry = App::GetSubmodule<AssetRegistry>();
		if (!assetRegistry || assetRegistry->GetWorkspaceContext().IsPackaged())
		{
			return false;
		}

		WaitForAssetTasks();
		if (auto* shaderCompiler = App::GetSubmodule<ShaderCompiler>())
		{
			shaderCompiler->RecoverMissingShaderCacheStorage();
		}
		const bool bReloaded = assetRegistry->ScanContentFolder();
		WaitForAssetTasks();
		const bool bProcessingSucceeded = assetRegistry->CompleteScanProcessing();
		if (bReloaded && bProcessingSucceeded)
		{
			if (auto* renderer = App::GetSubmodule<Renderer>())
			{
				renderer->RefreshFrameGraph();
			}
		}

		return bReloaded && bProcessingSucceeded;
	}
}

bool App::DispatchOnEngineMainThread(std::function<void()> command)
{
	if (!command)
	{
		return false;
	}

	std::function<void()> guardedCommand = [command = std::move(command)]() mutable
	{
		const bool bWasExecutingDispatch = g_bExecutingEngineMainThreadDispatch;
		g_bExecutingEngineMainThreadDispatch = true;
		std::string diagnostic;
		const bool bSucceeded = External::GuardYamlExceptions(command, diagnostic);
		g_bExecutingEngineMainThreadDispatch = bWasExecutingDispatch;
		if (!bSucceeded)
		{
			SAILOR_LOG_ERROR("Editor interop command failed: %s", diagnostic.c_str());
		}
	};

	if (g_bExecutingEngineMainThreadDispatch)
	{
		guardedCommand();
		return true;
	}

	std::unique_lock<std::mutex> dispatchLock(g_engineMainThreadDispatchMutex);
	if (g_engineShuttingDown)
	{
		return false;
	}

	auto* scheduler = GetSubmodule<Tasks::Scheduler>();
	if (!scheduler)
	{
		return false;
	}

	if (scheduler->IsMainThread())
	{
		guardedCommand();
		return true;
	}

	if (g_engineMainLoopState != EEngineMainLoopState::Running)
	{
		return false;
	}

	auto task = Tasks::CreateTask(
		"Editor interop on engine main thread"_h,
		std::move(guardedCommand),
		EThreadType::Main);
	scheduler->Run(task);
	dispatchLock.unlock();

	task->Wait();
	return task->IsFinished();
}

bool App::IsEngineMainThreadReady()
{
	return DispatchOnEngineMainThread([]() {});
}

AppArgs ParseCommandLineArgs(const char** args, int32_t num)
{
	AppArgs params{};
	bool hasWorld = false;

	for (int32_t i = 1; i < num; i++)
	{
		const std::string_view arg = args[i];

		if (arg == "--port")
		{
			params.m_editorPort = atoi(Utils::GetArgValue(args, i, num).c_str());
		}
		else if (arg == "--hwnd")
		{
			const unsigned long long hwndInt = std::stoull(Utils::GetArgValue(args, i, num));
			params.m_editorHwnd = reinterpret_cast<HWND>(hwndInt);
		}
		else if (arg == "--editor")
		{
			params.m_bIsEditor = true;
		}
		else if (arg == "--waitfordebugger")
		{
			params.m_bWaitForDebugger = true;
		}
		else if (arg == "--workspace")
		{
			params.m_workspace = Utils::GetArgValue(args, i, num);
		}
		else if (arg == "--workspace-manifest")
		{
			params.m_workspaceManifest = Utils::GetArgValue(args, i, num);
		}
		else if (arg == "--noconsole")
		{
			params.m_bRunConsole = false;
		}
		else if (arg == "--no-title-stats")
		{
			params.m_bUpdateWindowTitle = false;
		}
		else if (arg == "--world")
		{
			params.m_world = Utils::GetArgValue(args, i, num);
			hasWorld = true;
		}
		else if (arg == "--new-world")
		{
			params.m_world.clear();
		}
		else if (arg == "--pathtracer")
		{
			params.m_bRunPathTracer = true;
		}
		else if (arg == "--null-audio")
		{
			params.m_bForceNullAudioDevice = true;
		}
		else if (arg == "--write-asset-catalog")
		{
			params.m_bWriteAssetCatalog = true;
		}
		else if (arg == "--validate-asset-catalog")
		{
			params.m_bValidateAssetCatalog = true;
			params.m_bRunConsole = false;
		}
		else if (arg == "--prepare-game-assets")
		{
			params.m_bPrepareGameAssets = true;
			params.m_bRunConsole = false;
		}
	}

	if ((params.m_bPrepareGameAssets || params.m_bValidateAssetCatalog) && !hasWorld)
	{
		params.m_world.clear();
	}
	return params;
}

EAppInitializationResult App::Initialize(const char** commandLineArgs, int32_t num)
{
	SAILOR_PROFILE_FUNCTION();

	if (s_pInstance != nullptr)
	{
		return s_pInstance->m_initializationResult;
	}

#if !defined(SAILOR_IOS)
	EditorRuntime::ResetForAppLifecycle();
#endif
	Win32::GlobalInput::ProcessPendingEvents(false);
	Win32::GlobalInput::Reset();
	g_graphicsSettingsState = Settings::GraphicsSettingsState{};
	g_renderStatsMode.store(Settings::ERenderStatsMode::None, std::memory_order_release);
	g_editorRenderMode.store(RHI::ESceneViewRenderMode::Lit, std::memory_order_release);

	{
		const std::lock_guard<std::mutex> shutdownLock(g_engineShutdownMutex);
		g_engineStopRequested = false;
	}
	{
		const std::lock_guard<std::mutex> dispatchLock(g_engineMainThreadDispatchMutex);
		g_engineMainLoopState = EEngineMainLoopState::Pending;
		g_engineShuttingDown = false;
	}

#if defined(_WIN32)
	timeBeginPeriod(1);
#endif
	const AppArgs params = ParseCommandLineArgs(commandLineArgs, num);
	g_updateWindowTitle = params.m_bUpdateWindowTitle;
	if (params.m_bWaitForDebugger)
	{
		int32_t timeout = 5000;
		while (!::IsDebuggerPresent())
		{
			::Sleep(100);
			timeout -= 100;
			if (timeout < 0)
			{
				exit(0);
			}
		}
	}

	s_pInstance = new App();
	s_pInstance->m_args = params;
	g_bUseLazyAssetInfoLoading = params.m_bIsEditor;

#if defined(_WIN32)
	Win32::ConsoleWindow::Initialize(false);

	if (params.m_bRunConsole && !params.m_bIsEditor)
	{
		Win32::ConsoleWindow::GetInstance()->OpenWindow(L"Sailor Console");
	}
#endif

	const Workspace::WorkspaceContextResolveResult workspaceContextResult =
		Workspace::ResolveWorkspaceContext(
			SelectWorkspaceRoot(params),
			Workspace::PathFromUtf8(params.m_workspaceManifest));
	if (!workspaceContextResult.IsSuccess())
	{
		SAILOR_LOG_ERROR("%s", workspaceContextResult.m_message.c_str());
		SetExitCode(1);
		return EAppInitializationResult::Failed;
	}

	s_pInstance->m_workspaceContext = workspaceContextResult.m_context;
	std::string packageDiagnostic;
	if (!Workspace::MountPackageContent(s_pInstance->m_workspaceContext,
		s_pInstance->m_packageContentMounts, packageDiagnostic))
	{
		SAILOR_LOG_ERROR("%s", packageDiagnostic.c_str());
		SetExitCode(1);
		return EAppInitializationResult::Failed;
	}
	s_pInstance->s_workspace = Utils::SanitizeFilepath(
		Workspace::PathToUtf8(s_pInstance->m_workspaceContext.GetRoot()));
	if (!s_pInstance->s_workspace.ends_with("/"))
	{
		s_pInstance->s_workspace += "/";
	}

	if (params.m_bPrepareGameAssets || params.m_bValidateAssetCatalog)
	{
		if (params.m_bPrepareGameAssets == s_pInstance->m_workspaceContext.IsPackaged())
		{
			SAILOR_LOG_ERROR("Preparation requires an unpackaged copy and catalog validation requires a game package.");
			SetExitCode(1);
			return EAppInitializationResult::Failed;
		}
		auto* scheduler = AddSubmodule(TSubmodule<Tasks::Scheduler>::Make());
		scheduler->Initialize();
		auto* assetRegistry = InitializeAssetImporters(true);
		std::string diagnostic;
		bool bPrepared = false;
		if (params.m_bValidateAssetCatalog)
		{
			bPrepared = assetRegistry->LoadCatalog(s_pInstance->m_packageContentMounts, diagnostic) &&
				assetRegistry->ValidateContentForPackaging(diagnostic);
		}
		else
		{
			const bool scanned = assetRegistry->ValidateContentForPackaging(diagnostic) && assetRegistry->ScanContentFolder();
			WaitForAssetTasks();
			bPrepared = scanned && assetRegistry->CompleteScanProcessing() && assetRegistry->ValidateContentForPackaging(diagnostic);
		}
		if (bPrepared && !params.m_world.empty())
		{
			// Load reflected game types without starting the renderer or instantiating the scene.
			s_pInstance->m_pWorkspaceModuleManager = TUniquePtr<Workspace::WorkspaceModuleManager>::Make();
			const auto& module = s_pInstance->m_pWorkspaceModuleManager->Load(
				s_pInstance->m_workspaceContext, GetBuildConfig());
			if (module.IsFailure())
			{
				diagnostic = module.m_message;
				bPrepared = false;
			}
			else
			{
				AddSubmodule(TSubmodule<PrefabImporter>::Make(GetSubmodule<PrefabAssetInfoHandler>()));
				bPrepared = ValidateWorldAssets(*assetRegistry, params.m_world, diagnostic);
			}
		}
		if (bPrepared && params.m_bPrepareGameAssets && params.m_bWriteAssetCatalog)
		{
			bPrepared = assetRegistry->SaveCatalog(diagnostic);
		}
		if (!diagnostic.empty())
		{
			SAILOR_LOG_ERROR("%s", diagnostic.c_str());
		}
		SetExitCode(bPrepared ? 0 : 1);
		return bPrepared ? EAppInitializationResult::Completed : EAppInitializationResult::Failed;
	}

	g_graphicsSettingsState = Settings::LoadGraphicsSettings(
		s_pInstance->m_workspaceContext,
		params.m_bIsEditor);
	g_renderStatsMode.store(
		params.m_bIsEditor
			? g_graphicsSettingsState.m_editorSettings.m_statsMode
			: Settings::ERenderStatsMode::None,
		std::memory_order_release);
	if (g_graphicsSettingsState.m_projectLoadStatus == Settings::EGraphicsSettingsLoadStatus::Loaded ||
		g_graphicsSettingsState.m_projectLoadStatus == Settings::EGraphicsSettingsLoadStatus::Missing)
	{
		SAILOR_LOG("%s", g_graphicsSettingsState.m_projectDiagnostic.c_str());
	}
	else
	{
		SAILOR_LOG_ERROR("%s", g_graphicsSettingsState.m_projectDiagnostic.c_str());
	}
	if (params.m_bIsEditor)
	{
		if (g_graphicsSettingsState.m_editorLoadStatus == Settings::EGraphicsSettingsLoadStatus::Loaded ||
			g_graphicsSettingsState.m_editorLoadStatus == Settings::EGraphicsSettingsLoadStatus::Missing)
		{
			SAILOR_LOG("%s", g_graphicsSettingsState.m_editorDiagnostic.c_str());
		}
		else
		{
			SAILOR_LOG_ERROR("%s", g_graphicsSettingsState.m_editorDiagnostic.c_str());
		}
	}
	const std::string_view activeQualityName = magic_enum::enum_name(g_graphicsSettingsState.m_activeQuality);
	const std::string_view renderStatsModeName = magic_enum::enum_name(GetRenderStatsMode());
	SAILOR_LOG(
		"Active graphics quality: %.*s (FPS cap %u, MSAA %ux, PCF shadow bias %.3f, stats mode %.*s).",
		static_cast<int>(activeQualityName.size()), activeQualityName.empty() ? "" : activeQualityName.data(),
		g_graphicsSettingsState.GetActiveProfile().m_fpsCap,
		g_graphicsSettingsState.GetActiveProfile().m_msaaSamples,
		g_graphicsSettingsState.GetActiveProfile().m_shadowBias,
		static_cast<int>(renderStatsModeName.size()), renderStatsModeName.empty() ? "" : renderStatsModeName.data());

	bool bWorkspaceModuleActivationFailed = false;
	s_pInstance->m_pWorkspaceModuleManager = TUniquePtr<Workspace::WorkspaceModuleManager>::Make();
	const auto& workspaceModuleResult = s_pInstance->m_pWorkspaceModuleManager->Load(
		s_pInstance->m_workspaceContext,
		GetBuildConfig());
	if (workspaceModuleResult.IsSuccess())
	{
		SAILOR_LOG("%s", workspaceModuleResult.m_message.c_str());
	}
	else if (workspaceModuleResult.IsFailure())
	{
		SAILOR_LOG_ERROR("%s", workspaceModuleResult.m_message.c_str());
		bWorkspaceModuleActivationFailed = true;

		if (!params.m_bIsEditor)
		{
			SetExitCode(1);
			return EAppInitializationResult::Failed;
		}
	}

#if defined(SAILOR_BUILD_WITH_RENDER_DOC) && defined(_DEBUG)
	if (!params.m_bIsEditor)
	{
		s_pInstance->AddSubmodule(TSubmodule<RenderDocApi>::Make());
	}
#endif

	bool bEnableRenderValidationLayers = params.m_bEnableRenderValidationLayers;
#if defined(_SHIPPING)
	// We don't enable Debug validation layers for Shipping (Release) configuration
	bEnableRenderValidationLayers = false;
#endif

	s_pInstance->m_pMainWindow = TUniquePtr<Platform::NativeWindow>::Make();

	std::string className = "SailorEngine";
	if (params.m_editorHwnd != 0)
	{
		className = std::format("SailorEditor PID{}", ::GetCurrentThreadId());
	}

	// The editor renders continuously into an embedded viewport. Keep its hidden
	// swapchain synchronized so an idle Scene View does not spin at uncapped FPS.
	if (!s_pInstance->m_pMainWindow->Create(
		className.c_str(),
		className.c_str(),
		1024,
		768,
		false,
		params.m_bIsEditor,
		params.m_editorHwnd))
	{
		SAILOR_LOG_ERROR("Could not create the game window.");
		SetExitCode(1);
		return EAppInitializationResult::Failed;
	}

#if defined(_WIN32)
	if (params.m_bIsEditor)
	{
		s_pInstance->m_pMainWindow->Show(false);
	}
#endif

#if !defined(SAILOR_IOS)
	if (params.m_bIsEditor)
	{
		s_pInstance->AddSubmodule(TSubmodule<Editor>::Make(s_pInstance->m_pMainWindow.GetRawPtr()));
	}
#endif

	auto scheduler = s_pInstance->AddSubmodule(TSubmodule<Tasks::Scheduler>::Make());
	scheduler->Initialize();
	s_pInstance->AddSubmodule(TSubmodule<AudioSystem>::Make(params.m_bForceNullAudioDevice));
	s_pInstance->AddSubmodule(TSubmodule<Physics::JoltRuntime>::Make());
	auto renderer = s_pInstance->AddSubmodule(TSubmodule<Renderer>::Make(
		s_pInstance->m_pMainWindow.GetRawPtr(),
		Settings::ToMsaaSamples(GetActiveGraphicsSettings().m_msaaSamples),
		bEnableRenderValidationLayers));
	if (!renderer->IsInitialized())
	{
		SAILOR_LOG_ERROR("App initialization aborted: renderer backend failed to initialize.");
		SetExitCode(1);
		return EAppInitializationResult::Failed;
	}

	auto* assetRegistry = InitializeAssetImporters(false);

	if (s_pInstance->m_workspaceContext.IsPackaged() && !params.m_bIsEditor)
	{
		if (!assetRegistry->LoadCatalog(s_pInstance->m_packageContentMounts, packageDiagnostic))
		{
			SAILOR_LOG_ERROR("%s", packageDiagnostic.c_str());
			SetExitCode(1);
			return EAppInitializationResult::Failed;
		}
	}
	else
	{
		assetRegistry->ScanContentFolder();
	}

	if (params.m_bRunPathTracer)
	{
		Raytracing::PathTracer::Params pathTracerParams{};
		Raytracing::PathTracer::ParseCommandLineArgs(pathTracerParams, commandLineArgs, num);

		if (pathTracerParams.m_pathToModel.empty())
		{
			SAILOR_LOG_ERROR("PathTracer mode requires --in <modelPath> and --out <imagePath>.");
			SetExitCode(1);
			return EAppInitializationResult::Failed;
		}

		Raytracing::PathTracer tracer;
		tracer.Run(pathTracerParams);
		s_pInstance->m_initializationResult = EAppInitializationResult::Completed;
		return s_pInstance->m_initializationResult;
	}

	s_pInstance->AddSubmodule(TSubmodule<ImGuiApi>::Make(s_pInstance->m_pMainWindow->GetNativeHandle()));
	auto engineLoop = s_pInstance->AddSubmodule(TSubmodule<EngineLoop>::Make(
		GetActiveGraphicsSettings().m_fpsCap));

#if defined(SAILOR_EDITOR) && !defined(SAILOR_IOS)
	AssetRegistry::WriteTextFile(AssetRegistry::GetCacheFolder() + "EngineTypes.yaml", Reflection::ExportEngineTypes());
#endif

	auto worldParams = params.m_bIsEditor ? EngineLoop::EditorWorldMask : EngineLoop::DefaultWorldMask;
	TWeakPtr<World> pWorld;

	if (!params.m_world.empty() && !bWorkspaceModuleActivationFailed)
	{
		auto worldFileId = assetRegistry->GetOrLoadFile(params.m_world);
		auto worldPrefab = assetRegistry->LoadAssetFromFile<WorldPrefab>(worldFileId);
		pWorld = engineLoop->InstantiateWorld(worldPrefab, worldParams);
		if (!pWorld)
		{
			SAILOR_LOG_ERROR(
				"Failed to load world '%s'. Verify its prefab data and workspace component types.",
				params.m_world.c_str());
			SetExitCode(1);

			if (!params.m_bIsEditor)
			{
				return EAppInitializationResult::Failed;
			}
		}
	}

	if (!pWorld)
	{
		pWorld = engineLoop->CreateEmptyWorld(
			params.m_bIsEditor ? "New Scene" : "New World",
			worldParams);
	}

#if !defined(SAILOR_IOS)
	if (auto editor = App::GetSubmodule<Editor>())
	{
		editor->SetWorld(pWorld.Lock().GetRawPtr());
	}
#endif

#if defined(__APPLE__)
	if (!App::HasEditor())
#endif
	{
		renderer->EnsureFrameGraph();
	}

	SAILOR_LOG("Sailor Engine initialized");
	s_pInstance->m_initializationResult = EAppInitializationResult::Ready;
	return s_pInstance->m_initializationResult;
}

void App::Start()
{
	{
		const std::lock_guard<std::mutex> shutdownLock(g_engineShutdownMutex);
		if (!s_pInstance ||
			g_engineShutdownInProgress ||
			g_engineStopRequested)
		{
			return;
		}
	}

	if (s_pInstance->m_initializationResult != EAppInitializationResult::Ready)
	{
		const std::lock_guard<std::mutex> dispatchLock(g_engineMainThreadDispatchMutex);
		g_engineMainLoopState = EEngineMainLoopState::Exited;
		return;
	}

	auto scheduler = GetSubmodule<Tasks::Scheduler>();
	auto renderer = GetSubmodule<Renderer>();
	auto pEngineLoop = App::GetSubmodule<EngineLoop>();
	const bool bRunsInsideEditor = HasEditor();
	if (!scheduler || !renderer || !renderer->IsInitialized() || !pEngineLoop)
	{
		SAILOR_LOG_ERROR("App::Start skipped: engine subsystems are not fully initialized.");
		const std::lock_guard<std::mutex> dispatchLock(g_engineMainThreadDispatchMutex);
		g_engineMainLoopState = EEngineMainLoopState::Exited;
		return;
	}
	{
		const std::lock_guard<std::mutex> dispatchLock(g_engineMainThreadDispatchMutex);
		scheduler->AttachCurrentThreadAsMainThread();
		g_engineMainLoopState = EEngineMainLoopState::Running;
		if (s_pInstance->m_assetReloadRequestGeneration > 0 &&
			(!s_pInstance->m_pendingAssetReloadTask ||
				s_pInstance->m_pendingAssetReloadTask->IsFinished()))
		{
			QueueAssetReloadTaskLocked(scheduler);
		}
	}

	auto& pMainWindow = s_pInstance->m_pMainWindow;

	bool bStartCancelled = false;
	{
		const std::lock_guard<std::mutex> shutdownLock(g_engineShutdownMutex);
		if (g_engineShutdownInProgress || g_engineStopRequested)
		{
			bStartCancelled = true;
		}
		else
		{
			pMainWindow->SetActive(true);
			pMainWindow->SetRunning(true);
		}
	}
	if (bStartCancelled)
	{
		const std::lock_guard<std::mutex> dispatchLock(
			g_engineMainThreadDispatchMutex);
		g_engineMainLoopState = EEngineMainLoopState::Exited;
		return;
	}

	Utils::Timer timer{};
	Utils::Timer trackEditor{};
	Utils::Timer garbageCollection{};
	garbageCollection.Start();
	FrameState currentFrame{};
	FrameState lastFrame{};
	bool bCanCreateNewFrame = true;
	bool bFirstFrame = true;

	TMap<uint64_t, std::function<void()>> consoleVars;
	consoleVars["scan"_h.GetHash()] = []() { App::RequestAssetReload(); };
	consoleVars["stats.memory"_h.GetHash()] = &Sailor::RHI::Renderer::MemoryStats;

	FrameInputState systemInputState = (Sailor::FrameInputState)Win32::GlobalInput::GetInputState();

#if defined(SAILOR_IOS)
	namespace Profile = IOS::PlayerProfile;
	const bool profile = Profile::Enabled();
	const bool logPlayerStats = profile || std::getenv("SAILOR_IOS_STATS") != nullptr;
	Profile::current = {};
	const auto profileStart = Profile::Clock::now();
#endif
	while (pMainWindow->IsRunning())
	{
		bool bFrameSubmitted = false;
		timer.Start();
		trackEditor.Start();

#if defined(_WIN32)
		if (Win32::ConsoleWindow::IsExitRequested())
		{
			Stop();
			break;
		}
		Win32::ConsoleWindow::GetInstance()->Update();

		char line[Win32::ConsoleWindow::MaxCommandBytes];
		if (Win32::ConsoleWindow::GetInstance()->Read(line, sizeof(line)) != 0)
		{
			const std::string_view cmd = Utils::TrimView(line);
			auto it = consoleVars.Find(HashString(cmd));
			if (it != consoleVars.end())
			{
				it.Value()();
			}
		}
#endif

		if (!bRunsInsideEditor)
		{
			pMainWindow->ProcessSystemMessages();
		}
#if defined(SAILOR_IOS)
		if (pMainWindow->IsIconic())
		{
			Win32::GlobalInput::ProcessPendingEvents(true);
			scheduler->ProcessTasksOnMainThread();
			bFirstFrame = true;
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			continue;
		}
#endif
		Win32::GlobalInput::ProcessPendingEvents(!bRunsInsideEditor);
		if (!bRunsInsideEditor)
		{
			renderer->FixLostDevice();
		}

#if defined(SAILOR_IOS)
		const auto taskStart = profile ? Profile::Clock::now() : Profile::Clock::time_point{};
#endif
		scheduler->ProcessTasksOnMainThread();
#if defined(SAILOR_IOS)
		if (profile)
		{
			Profile::current.tasks.Record(taskStart);
		}
#else
		if (bRunsInsideEditor)
		{
			EditorRuntime::ApplyPendingEditorViewportOnEngineThread();
			EditorRuntime::DrainEditorRemoteViewportInputOnEngineThread();
			EditorRuntime::UpdateRuntimeGIWorkAllowanceOnEngineThread();
		}
#endif

		if (!pEngineLoop->GetWorlds().IsEmpty() &&
			currentFrame.GetWorld() != pEngineLoop->GetWorld().GetRawPtr())
		{
			bCanCreateNewFrame = true;
			bFirstFrame = true;
		}

		// Escape is application input. Gameplay UI must get the opportunity to
		// close its topmost window instead of the engine terminating the process.
		if (!pMainWindow->IsParentWindowValid())
		{
			Stop();
			break;
		}

		if (systemInputState.IsKeyPressed(VK_F5))
		{
			RequestAssetReload();
		}

#ifdef SAILOR_BUILD_WITH_RENDER_DOC
		if (auto renderDoc = App::GetSubmodule<RenderDocApi>())
		{
			if (systemInputState.IsKeyPressed(VK_F6) && !renderDoc->IsConnected())
			{
				renderDoc->LaunchRenderDocApp();
			}
		}
#endif

		const bool bEditorRenderAreaReady =
#if defined(__APPLE__) && !defined(SAILOR_IOS)
			!bRunsInsideEditor || EditorRuntime::HasAppliedEditorRenderArea();
#else
			true;
#endif

		if (bCanCreateNewFrame && bEditorRenderAreaReady && renderer->CanPrepareFrame())
		{
#if defined(SAILOR_IOS)
			IOS::BeginInputFrame();
#endif
			FrameInputState inputState = (Sailor::FrameInputState)Win32::GlobalInput::GetInputState();
			currentFrame = FrameState(pEngineLoop->GetWorld().GetRawPtr(),
				Utils::GetCurrentTimeMs(),
				inputState,
				pMainWindow->GetCenterPointClient(),
				bFirstFrame ? nullptr : &lastFrame);

#if defined(SAILOR_IOS)
			const auto cpuStart = profile ? Profile::Clock::now() : Profile::Clock::time_point{};
#endif
			pEngineLoop->ProcessCpuFrame(currentFrame);
#if defined(SAILOR_IOS)
			if (profile)
			{
				Profile::current.cpu.Record(cpuStart);
			}
#endif
			bCanCreateNewFrame = false;
			bFirstFrame = false;
		}

		if (!bCanCreateNewFrame && bEditorRenderAreaReady && renderer->PushFrame(currentFrame))
		{
			bFrameSubmitted = true;
			bCanCreateNewFrame = true;
			lastFrame = currentFrame;

			//Frame successfully pushed
			SAILOR_PROFILE_END_FRAME();
#if !defined(SAILOR_IOS)
			if (bRunsInsideEditor)
			{
				EditorRuntime::PumpEditorRemoteViewportsOnEngineThread();
			}
#endif
		}

		pEngineLoop->ProcessPendingWorldExits();
		if (pEngineLoop->GetWorlds().IsEmpty())
		{
			Stop();
			break;
		}

		// Polling input while a frame is pending must not repeatedly scan every importer.
		// Keep periodic cleanup when rendering is paused or the editor viewport is hidden.
		if (bFrameSubmitted || garbageCollection.ResultMs() >= 1000)
		{
			CollectGarbage();
			garbageCollection.Start();
		}

		timer.Stop();
		trackEditor.Stop();

		if (trackEditor.ResultAccumulatedMs() > 1 && pMainWindow->IsShown())
		{
#if defined(SAILOR_EDITOR) && defined(_WIN32)
			if (auto editor = App::GetSubmodule<Editor>())
			{
				auto rect = editor->GetViewport();
				pMainWindow->TrackParentWindowPosition(rect);
			}
#endif
			trackEditor.Clear();
		}

		if (timer.ResultAccumulatedMs() > 1000)
		{
			SAILOR_PROFILE_SCOPE("Track FPS");

			const Stats& stats = renderer->GetStats();

			char Buff[256];
			SAILOR_SNPRINTF(Buff, sizeof(Buff), "Sailor Render FPS: %u, Present: %u /s, CPU FPS: %u, VRAM Usage: %.2f/%.2fmb, CmdLists: %u",
				stats.m_renderFps.load(std::memory_order_relaxed),
				stats.m_presentFps.load(std::memory_order_relaxed),
				(uint32_t)pEngineLoop->GetCpuFps(),
				(float)stats.m_gpuHeapUsage / (1024.0f * 1024.0f),
				(float)stats.m_gpuHeapBudget / (1024.0f * 1024.0f),
				stats.m_numSubmittedCommandBuffers
			);

#if defined(SAILOR_IOS)
			if (logPlayerStats)
			{
				SAILOR_LOG("%s, Available memory: %zu MiB", Buff, os_proc_available_memory() / (1024 * 1024));
			}
			if (profile)
			{
				auto& window = Profile::current;
				const auto now = Profile::Clock::now();
				const auto elapsed = std::chrono::duration<double>(now - profileStart).count();
				const auto* importer = GetSubmodule<TextureImporter>();
				const auto textures = importer ? importer->GetStreamingStats() : TextureStreaming::Stats{};
				SAILOR_LOG("[Profile] t=%.3f frames=%u cpuMs=%.2f peakMs=%.2f tasksMs=%.2f taskPeakMs=%.2f "
					"chunkMs=%.2f chunkPeakMs=%.2f changes=%u published=%u unloaded=%u queued=%u "
					"textures=%u pending=%u promotions=%u demotions=%u evictions=%u",
					elapsed, window.cpu.count, window.cpu.total, window.cpu.peak, window.tasks.total, window.tasks.peak,
					window.chunks.total, window.chunks.peak, window.changes, window.published, window.unloaded, window.queued,
					textures.m_resident, textures.m_pending, textures.m_promotions, textures.m_demotions, textures.m_evictions);
				constexpr double MiB = 1024.0 * 1024.0;
				SAILOR_LOG("[Textures] t=%.3f budgetMiB=%.2f residentMiB=%.2f pinnedMiB=%.2f pendingMiB=%.2f "
					"retiringMiB=%.2f astcReads=%u astcMiB=%.2f sourceDecodes=%u failures=%u warnings=%u",
					elapsed, textures.m_effectiveBudgetBytes / MiB, textures.m_residentBytes / MiB, textures.m_pinnedBytes / MiB,
					textures.m_pendingBytes / MiB, textures.m_retiringBytes / MiB,
					Profile::astcReads.exchange(0, std::memory_order_relaxed),
					Profile::astcBytes.exchange(0, std::memory_order_relaxed) / MiB,
					Profile::sourceDecodes.exchange(0, std::memory_order_relaxed), textures.m_failures, textures.m_memoryWarnings);
				SAILOR_LOG("[Geometry] t=%.3f views=%u batches=%u instances=%u opaqueM=%.3f depthM=%.3f "
					"baseM=%.3f appendM=%.3f overlayM=%.3f base=%u append=%u overlay=%u reuse=%u",
					elapsed, Profile::opaque.packets.exchange(0, std::memory_order_relaxed),
					stats.m_numBatches.load(std::memory_order_relaxed), stats.m_numInstances.load(std::memory_order_relaxed),
					Profile::opaque.TakeMillions(), Profile::depth.TakeMillions(), Profile::shadowBase.TakeMillions(),
					Profile::shadowAppend.TakeMillions(), Profile::shadowOverlay.TakeMillions(),
					Profile::shadowBase.packets.exchange(0, std::memory_order_relaxed),
					Profile::shadowAppend.packets.exchange(0, std::memory_order_relaxed),
					Profile::shadowOverlay.packets.exchange(0, std::memory_order_relaxed),
					Profile::shadowReuse.exchange(0, std::memory_order_relaxed));
				window = {};

				const auto gpu = renderer->GetGpuTimings();
				std::string passes;
				for (const auto& timing : gpu.m_timings)
				{
					char entry[112];
					std::snprintf(entry, sizeof(entry), " %.80s=%.2f", timing.m_name.ToString().c_str(),
						timing.m_durationMilliseconds);
					passes += entry;
				}
				SAILOR_LOG("[GPU] t=%.3f supported=%d valid=%d workMs=%.2f ageMs=%.0f%s", elapsed,
					renderer->GetDriver()->SupportsGpuFrameTimeQueries(), gpu.m_bValid,
					gpu.m_gpuWorkMilliseconds, gpu.GetAgeMilliseconds(now), passes.c_str());
			}
#endif
			if (!bRunsInsideEditor && g_updateWindowTitle)
			{
				// The embedded renderer's hidden window belongs to the editor UI
				// thread on Windows. SetWindowText sends a synchronous message to
				// that thread, stalling the engine when the UI is busy and deadlocking
				// it when an editor command is waiting for the engine main thread.
				pMainWindow->SetWindowTitle(Buff);
			}

			timer.Clear();
		}

		auto oldInputState = systemInputState;
		systemInputState = Win32::GlobalInput::GetInputState();
		systemInputState.TrackForChanges(oldInputState);

		// The host may still be loading the world before it can supply a drawable.
		// Keep pumping engine commands without spinning a core during that wait.
#if defined(SAILOR_IOS)
		if (!bFrameSubmitted)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
#else
		if (!bEditorRenderAreaReady)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
#endif
	}

	pMainWindow->SetActive(false);
	pMainWindow->SetRunning(false);
	{
		const std::lock_guard<std::mutex> dispatchLock(g_engineMainThreadDispatchMutex);
		g_engineMainLoopState = EEngineMainLoopState::Exited;
	}
	ProcessPendingEngineMainThreadTasks(scheduler);
}

bool App::IsShutdownRequested()
{
	const std::lock_guard<std::mutex> shutdownLock(g_engineShutdownMutex);
	return g_engineStopRequested;
}

void App::Stop()
{
	const std::lock_guard<std::mutex> shutdownLock(g_engineShutdownMutex);
	g_engineStopRequested = true;
	if (g_engineShutdownInProgress)
	{
		return;
	}
	if (!s_pInstance || !s_pInstance->m_pMainWindow)
	{
		return;
	}

	s_pInstance->m_pMainWindow->SetActive(false);
	s_pInstance->m_pMainWindow->SetRunning(false);
}

bool App::RequestAssetReload()
{
	const std::lock_guard<std::mutex> dispatchLock(g_engineMainThreadDispatchMutex);
	if (!s_pInstance || g_engineShuttingDown ||
		g_engineMainLoopState == EEngineMainLoopState::Exited)
	{
		return false;
	}

	auto* scheduler = GetSubmodule<Tasks::Scheduler>();
	if (!scheduler)
	{
		return false;
	}

	++s_pInstance->m_assetReloadRequestGeneration;
	if (s_pInstance->m_pendingAssetReloadTask &&
		!s_pInstance->m_pendingAssetReloadTask->IsFinished())
	{
		return true;
	}

	QueueAssetReloadTaskLocked(scheduler);
	return true;
}

bool App::UpdateAsset(const char* strFileId, bool bReimport)
{
	if (strFileId == nullptr || strFileId[0] == '\0')
	{
		return false;
	}

	const std::string fileIdValue = strFileId;
	return ExecuteOnEngineMainThread<bool>(false, [fileIdValue, bReimport]()
		{
			AssetRegistry* assetRegistry = GetSubmodule<AssetRegistry>();
			if (assetRegistry == nullptr)
			{
				return false;
			}

			const FileId fileId(fileIdValue);
			if (!fileId)
			{
				return false;
			}

			// Importers update live resources across these queues. Keep world capture
			// outside the reload, just as for a full content scan.
			WaitForAssetTasks();
			FrameGraphAssetInfoPtr frameGraphAssetInfo =
				assetRegistry->GetAssetInfoPtr<FrameGraphAssetInfoPtr>(fileId);
			const bool bRefreshFrameGraph =
				frameGraphAssetInfo != nullptr &&
				(bReimport || frameGraphAssetInfo->IsMetaExpired() ||
					frameGraphAssetInfo->IsAssetExpired() ||
					assetRegistry->IsAssetExpired(frameGraphAssetInfo));
			TVector<AssetInfoPtr> affectedAssets;
			const bool bUpdated = assetRegistry->UpdateAsset(fileId, affectedAssets, bReimport);
			WaitForAssetTasks();
			const bool bSucceeded = bUpdated && assetRegistry->CompleteAssetUpdate(affectedAssets);
			if (bSucceeded && bRefreshFrameGraph)
			{
				if (Renderer* renderer = GetSubmodule<Renderer>())
				{
					renderer->RefreshFrameGraph();
				}
			}

			return bSucceeded;
		});
}

bool App::GetAssetReloadState(
	uint64_t& outRequestGeneration,
	uint64_t& outCompletedGeneration,
	uint64_t& outSuccessfulGeneration)
{
	outRequestGeneration = 0;
	outCompletedGeneration = 0;
	outSuccessfulGeneration = 0;

	const std::lock_guard<std::mutex> dispatchLock(g_engineMainThreadDispatchMutex);
	if (!s_pInstance || g_engineShuttingDown)
	{
		return false;
	}

	outRequestGeneration = s_pInstance->m_assetReloadRequestGeneration;
	outCompletedGeneration = s_pInstance->m_assetReloadCompletedGeneration;
	outSuccessfulGeneration = s_pInstance->m_assetReloadSuccessfulGeneration;
	return true;
}

void App::QueueAssetReloadTaskLocked(Tasks::Scheduler* scheduler)
{
	check(s_pInstance && scheduler);
	auto task = Tasks::CreateTask(
		"Reload assets on engine main thread"_h,
		[]() { ProcessAssetReloadRequestOnEngineMainThread(); },
		EThreadType::Main);
	s_pInstance->m_pendingAssetReloadTask = task;
	scheduler->Run(task);
}

void App::ProcessAssetReloadRequestOnEngineMainThread()
{
	uint64_t requestGeneration = 0;
	{
		const std::lock_guard<std::mutex> dispatchLock(g_engineMainThreadDispatchMutex);
		if (!s_pInstance || g_engineShuttingDown ||
			g_engineMainLoopState != EEngineMainLoopState::Running)
		{
			if (s_pInstance)
			{
				s_pInstance->m_pendingAssetReloadTask.Clear();
			}
			return;
		}
		requestGeneration = s_pInstance->m_assetReloadRequestGeneration;
	}

	const bool bReloaded = ReloadAssetsOnEngineMainThread();

	const std::lock_guard<std::mutex> dispatchLock(g_engineMainThreadDispatchMutex);
	if (!s_pInstance || g_engineShuttingDown ||
		g_engineMainLoopState != EEngineMainLoopState::Running)
	{
		if (s_pInstance)
		{
			s_pInstance->m_pendingAssetReloadTask.Clear();
		}
		return;
	}
	s_pInstance->m_assetReloadCompletedGeneration = (std::max)(
		s_pInstance->m_assetReloadCompletedGeneration,
		requestGeneration);
	if (bReloaded)
	{
		s_pInstance->m_assetReloadSuccessfulGeneration = (std::max)(
			s_pInstance->m_assetReloadSuccessfulGeneration,
			requestGeneration);
	}

	if (s_pInstance->m_assetReloadRequestGeneration == requestGeneration)
	{
		s_pInstance->m_pendingAssetReloadTask.Clear();
		return;
	}

	auto* scheduler = GetSubmodule<Tasks::Scheduler>();
	if (!scheduler)
	{
		s_pInstance->m_pendingAssetReloadTask.Clear();
		return;
	}

	QueueAssetReloadTaskLocked(scheduler);
}

bool App::Shutdown()
{
	{
		std::unique_lock<std::mutex> shutdownLock(g_engineShutdownMutex);
		if (g_engineShutdownInProgress)
		{
			if (g_engineShutdownOwner == std::this_thread::get_id())
			{
				return false;
			}
			g_engineShutdownCondition.wait(
				shutdownLock,
				[]()
				{
					return !g_engineShutdownInProgress;
				});
			return s_pInstance == nullptr;
		}
		if (!s_pInstance)
		{
			return true;
		}

		g_engineStopRequested = true;
		g_engineShutdownInProgress = true;
		g_engineShutdownOwner = std::this_thread::get_id();
	}
	const TEngineShutdownCompletion shutdownCompletion{};

	auto scheduler = GetSubmodule<Tasks::Scheduler>();
	auto renderer = GetSubmodule<Renderer>();

	{
		const std::lock_guard<std::mutex> dispatchLock(g_engineMainThreadDispatchMutex);
		g_engineShuttingDown = true;
		g_engineMainLoopState = EEngineMainLoopState::Exited;
	}
	if (scheduler)
	{
		scheduler->AttachCurrentThreadAsMainThread();
		ProcessPendingEngineMainThreadTasks(scheduler);
#if !defined(SAILOR_IOS)
		// Cancel preparation before draining Background; an atomic save finishes normally.
		if (auto* editor = GetSubmodule<Editor>())
		{
			std::string diagnostic;
			editor->CancelGIProbesBake(diagnostic);
		}
#endif
		scheduler->WaitIdle({ EThreadType::Main, EThreadType::Worker, EThreadType::RHI, EThreadType::Render,
			EThreadType::Editor, EThreadType::Background, EThreadType::Physics, EThreadType::Audio, EThreadType::GI, EThreadType::Present });
	}

#if !defined(SAILOR_IOS)
	EditorRuntime::ResetForAppLifecycle();
#endif
	if (renderer && !renderer->BeginConditionalDestroy())
	{
		SAILOR_LOG_ERROR("Engine shutdown could not drain GPU work; resources are retained for another shutdown attempt.");
		return false;
	}

#if !defined(SAILOR_IOS)
	if (auto* editor = GetSubmodule<Editor>())
	{
		editor->SetWorld(nullptr);
	}
#endif

	if (scheduler)
	{
		scheduler->WaitIdle({ EThreadType::Main, EThreadType::Worker, EThreadType::RHI, EThreadType::Render,
			EThreadType::Editor, EThreadType::Background, EThreadType::Physics, EThreadType::Audio, EThreadType::GI, EThreadType::Present });
		s_pInstance->m_pendingAssetReloadTask.Clear();
	}

	SAILOR_LOG("Sailor Engine Releasing");

#if defined(SAILOR_BUILD_WITH_RENDER_DOC)
	if (App::GetSubmodule<RenderDocApi>())
	{
		RemoveSubmodule<RenderDocApi>();
	}
#endif

	RemoveSubmodule<EngineLoop>();
	if (scheduler)
	{
		// EndPlay may queue work that still uses the remaining submodules.
		scheduler->WaitIdle({ EThreadType::Main, EThreadType::Worker, EThreadType::RHI, EThreadType::Render,
			EThreadType::Editor, EThreadType::Background, EThreadType::Physics, EThreadType::Audio, EThreadType::GI, EThreadType::Present });
	}
	RemoveSubmodule<Physics::JoltRuntime>();
	RemoveSubmodule<ECS::ECSFactory>();
	RemoveSubmodule<FrameGraphBuilder>();

	RemoveSubmodule<ImGuiApi>();

	RemoveSubmodule<FrameGraphImporter>();
	RemoveSubmodule<GIProbesImporter>();
	RemoveSubmodule<MaterialImporter>();
	RemoveSubmodule<ModelImporter>();
	RemoveSubmodule<AnimationImporter>();
	RemoveSubmodule<AnimationControllerImporter>();
	RemoveSubmodule<AudioImporter>();
	RemoveSubmodule<ShaderCompiler>();
	RemoveSubmodule<TextureImporter>();
	RemoveSubmodule<PrefabImporter>();
	RemoveSubmodule<WorldPrefabImporter>();

	RemoveSubmodule<AssetRegistry>();
	RemoveSubmodule<AudioSystem>();

	RemoveSubmodule<Tasks::Scheduler>();
	RemoveSubmodule<Renderer>();

	// Remove all left submodules
	for (auto& pSubmodule : s_pInstance->m_submodules)
	{
		if (pSubmodule)
		{
			pSubmodule.Clear();
		}
	}

	// Window destruction may marshal back to the platform UI thread. Release it
	// while App storage and the (now empty) submodule table are still valid so
	// platform callbacks can safely inspect the application during teardown.
	s_pInstance->m_pMainWindow.Clear();

	delete s_pInstance;
	s_pInstance = nullptr;
	g_graphicsSettingsState = Settings::GraphicsSettingsState{};
	g_renderStatsMode.store(Settings::ERenderStatsMode::None, std::memory_order_release);
	g_editorRenderMode.store(RHI::ESceneViewRenderMode::Lit, std::memory_order_release);
#if defined(_WIN32)
	// A console-close callback may return (and terminate the process) only after engine teardown.
	Win32::ConsoleWindow::Shutdown();
#endif
	return true;
}

bool App::IsRendererInitialized()
{
	if (!s_pInstance)
	{
		return false;
	}

	if (auto renderer = s_pInstance->GetSubmodule<RHI::Renderer>())
	{
		return renderer->IsInitialized();
	}

	return false;
}

bool App::HasEditor()
{
	if (!s_pInstance)
	{
		return false;
	}

	return s_pInstance->GetSubmodule<Editor>() != nullptr;
}

bool App::IsEditorMode()
{
	return s_pInstance && s_pInstance->m_args.m_bIsEditor;
}

const std::string& App::GetLoadedWorldPath()
{
	static const std::string empty;
	return s_pInstance ? s_pInstance->m_args.m_world : empty;
}

TUniquePtr<Sailor::Platform::NativeWindow>& App::GetMainWindow()
{
	return s_pInstance->m_pMainWindow;
}

Sailor::Platform::Window* App::GetMainWindowPlatform()
{
	return s_pInstance ? static_cast<Sailor::Platform::Window*>(s_pInstance->m_pMainWindow.GetRawPtr()) : nullptr;
}

int32_t App::GetExitCode()
{
	return s_pInstance ? s_pInstance->m_exitCode : 0;
}

const char* App::GetBuildConfig()
{
#if defined(SAILOR_BUILD_CONFIG)
	return SAILOR_BUILD_CONFIG;
#else
	return "Unknown";
#endif
}

void App::SetExitCode(int32_t exitCode)
{
	if (s_pInstance)
	{
		s_pInstance->m_exitCode = (std::max)(s_pInstance->m_exitCode, exitCode);
	}
}
