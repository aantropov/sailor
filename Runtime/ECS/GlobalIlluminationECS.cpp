#include "ECS/GlobalIlluminationECS.h"

#include "AssetRegistry/AssetRegistry.h"
#include "ECS/CameraECS.h"
#include "Engine/World.h"
#include "RHI/DebugContext.h"
#include "Sailor.h"
#include "Settings/GraphicsSettings.h"
#include "Tasks/Tasks.h"

#include <algorithm>
#include <cmath>

using namespace Sailor;

void GlobalIlluminationECS::BeginPlay()
{
	if (App::IsEditorMode())
	{
		const auto& editorSettings = App::GetEditorGraphicsSettings();
		m_bRuntimePreviewEnabled =
			editorSettings.m_bRuntimeGIProbesPreviewEnabled;
		m_runtimeEditorBudget = editorSettings.m_runtimeGIProbesBudget;
	}
	InitializeFromWorld();
}

void GlobalIlluminationECS::Tick(float deltaTime)
{
	SAILOR_PROFILE_FUNCTION();
	InitializeFromWorld();
	const bool bEnabled = IsEnabled();
	if (bEnabled != m_bObservedEnabled)
	{
		m_bObservedEnabled = bEnabled;
		m_bCompositionDirty = true;
	}
	const uint32_t qualityBudget = GetMaxProbeStatesPerSnapshot();
	if (qualityBudget != m_observedQualityBudget)
	{
		m_observedQualityBudget = qualityBudget;
		m_bCompositionDirty = true;
		const GlobalIlluminationSnapshotPtr snapshot = GetActiveSnapshot();
		if (snapshot && snapshot->m_states.Num() > qualityBudget)
		{
			ClearActiveSnapshot();
		}
	}
	if (!bEnabled ||
		m_worldSettings.m_mode == EGlobalIlluminationMode::NoGI)
	{
		if (HasRuntimeProviderState())
		{
			StopRuntimeProvider(true);
		}
		return;
	}
	if (m_worldSettings.m_mode == EGlobalIlluminationMode::Runtime)
	{
		TickRuntimeProvider(deltaTime);
	}
	else
	{
		TickBakedProvider();
	}
	DrawDebugVisualization();
}

void GlobalIlluminationECS::EndPlay()
{
	StopRuntimeProvider(true);
	if (GIProbesImporter* importer =
		App::GetSubmodule<GIProbesImporter>())
	{
		for (const auto& entry : m_bindings)
		{
			RuntimeBinding& binding = *entry.m_second;
			if (binding.m_bRuntimeRetained)
			{
				importer->ReleaseRuntimeGIProbes(binding.m_assetId);
				binding.m_bRuntimeRetained = false;
			}
		}
	}
	m_bindings.Clear();
	ClearActiveSnapshot();
	m_bInitialized = false;
	m_bCompositionDirty = true;
	m_observedQualityBudget = (std::numeric_limits<uint32_t>::max)();
	m_bObservedEnabled = true;
	ECS::TSystem<GlobalIlluminationECS, GlobalIlluminationECSData>::EndPlay();
}

uint32_t GlobalIlluminationECS::GetMaxProbeStatesPerSnapshot() const noexcept
{
	return App::GetActiveGraphicsSettings().m_maxGiProbeStatesPerSnapshot;
}

bool GlobalIlluminationECS::IsEnabled() const noexcept
{
	return App::GetActiveGraphicsSettings().m_bEnableGlobalIllumination;
}

bool GlobalIlluminationECS::ApplyWorldSettings(
	const GISettings& settings,
	std::string& outDiagnostic)
{
	if (!settings.Validate(outDiagnostic))
	{
		return false;
	}

	const EGlobalIlluminationMode previousMode = m_worldSettings.m_mode;
	const bool bRuntimeSettingsChanged =
		m_worldSettings.m_runtimeProbes != settings.m_runtimeProbes;
	const bool bUseBakedAssets =
		settings.m_mode == EGlobalIlluminationMode::Baked;
	TMap<std::string, RuntimeBinding> nextBindings;
	for (const auto& entry : settings.m_probes)
	{
		const std::string& name = entry.m_first;
		const GlobalIlluminationProbeBinding& source = *entry.m_second;
		RuntimeBinding binding;
		binding.m_assetId = source.m_asset;
		binding.m_mode = source.m_mode;
		binding.m_weight = source.m_initialWeight;
		binding.m_bPreload = source.m_bPreload;

		RuntimeBinding* existing = nullptr;
		const bool bNeedsResident = bUseBakedAssets && (source.m_bPreload ||
			source.m_initialWeight > 0.0f);
		if (bNeedsResident && m_bindings.Find(name, existing) &&
			existing->m_assetId == source.m_asset)
		{
			binding.m_asset = existing->m_asset;
			binding.m_loadTask = existing->m_loadTask;
			binding.m_bRuntimeRetained = existing->m_bRuntimeRetained;
			binding.m_residency = existing->m_residency;
			binding.m_observedRevision = existing->m_observedRevision;
			binding.m_diagnostic = existing->m_diagnostic;
		}
		nextBindings.Insert(name, std::move(binding));
	}

	if (GIProbesImporter* importer =
		App::GetSubmodule<GIProbesImporter>())
	{
		for (const auto& entry : m_bindings)
		{
			const RuntimeBinding& existing = *entry.m_second;
			RuntimeBinding* replacement = nullptr;
			const bool bTransferred = nextBindings.Find(
				entry.m_first,
				replacement) &&
				replacement &&
				replacement->m_assetId == existing.m_assetId &&
				replacement->m_bRuntimeRetained;
			if (existing.m_bRuntimeRetained && !bTransferred)
			{
				importer->ReleaseRuntimeGIProbes(existing.m_assetId);
			}
		}
	}

	m_bindings = std::move(nextBindings);
	m_worldSettings = settings;
	m_bInitialized = true;
	m_bCompositionDirty = true;
	if (settings.m_mode == EGlobalIlluminationMode::Runtime)
	{
		if (previousMode != settings.m_mode || bRuntimeSettingsChanged)
		{
			m_bRuntimeSceneRebuildRequested = true;
			m_bRuntimePreparationFailed = false;
			m_runtimePreparationRetrySeconds = 0.0f;
			m_runtimePreparationDiagnostic.clear();
		}
		if (previousMode != settings.m_mode)
		{
			ClearActiveSnapshot();
			m_runtimePublishedRevision = 0u;
		}
	}
	else if (previousMode == EGlobalIlluminationMode::Runtime)
	{
		StopRuntimeProvider(true);
	}
	else if (settings.m_mode == EGlobalIlluminationMode::NoGI &&
		previousMode != settings.m_mode)
	{
		ClearActiveSnapshot();
	}
	for (const auto& entry : m_bindings)
	{
		RuntimeBinding& binding = *entry.m_second;
		if (bUseBakedAssets && IsEnabled() &&
			(binding.m_bPreload || binding.m_weight > 0.0f) &&
			!binding.m_asset)
		{
			std::string loadDiagnostic;
			StartLoad(entry.m_first, binding, loadDiagnostic);
		}
	}
	outDiagnostic = "updated Global Illumination ECS world bindings";
	return true;
}

bool GlobalIlluminationECS::SetProbeWeight(
	const std::string& name,
	float weight,
	std::string& outDiagnostic)
{
	TMap<std::string, float> weights;
	weights.Insert(name, weight);
	return SetProbeWeights(weights, outDiagnostic);
}

bool GlobalIlluminationECS::SetProbeWeights(
	const TMap<std::string, float>& weights,
	std::string& outDiagnostic)
{
	InitializeFromWorld();
	outDiagnostic.clear();
	for (const auto& entry : weights)
	{
		if (!m_bindings.ContainsKey(entry.m_first))
		{
			outDiagnostic = "unknown global-illumination probe state '" +
				entry.m_first + "'";
			return false;
		}
		if (!std::isfinite(*entry.m_second) || *entry.m_second < 0.0f)
		{
			outDiagnostic = "global-illumination probe state '" +
				entry.m_first + "' requires a finite non-negative weight";
			return false;
		}
	}

	const uint32_t budget = GetMaxProbeStatesPerSnapshot();
	const uint32_t requestedCount = CountPositiveWeights(&weights);
	if (requestedCount > budget)
	{
		outDiagnostic = "requested " + std::to_string(requestedCount) +
			" global-illumination probe states, but the active quality budget is " +
			std::to_string(budget) +
			"; weights and the last complete snapshot were preserved";
		m_rejectedCompositionCount.fetch_add(1u, std::memory_order_release);
		SetDiagnostic(outDiagnostic);
		return false;
	}

	for (const auto& entry : weights)
	{
		RuntimeBinding& binding = m_bindings[entry.m_first];
		if (binding.m_weight == *entry.m_second)
		{
			continue;
		}
		binding.m_weight = *entry.m_second;
		m_bCompositionDirty = true;
		if (m_worldSettings.m_mode == EGlobalIlluminationMode::Baked &&
			binding.m_weight > 0.0f && !binding.m_asset)
		{
			std::string loadDiagnostic;
			StartLoad(entry.m_first, binding, loadDiagnostic);
		}
	}
	outDiagnostic = "accepted global-illumination probe weights";
	return true;
}

bool GlobalIlluminationECS::SetProbeMode(
	const std::string& name,
	EGlobalIlluminationProbeMode mode,
	std::string& outDiagnostic)
{
	InitializeFromWorld();
	outDiagnostic.clear();
	if (!m_bindings.ContainsKey(name))
	{
		outDiagnostic = "unknown global-illumination probe state '" + name + "'";
		return false;
	}
	RuntimeBinding& binding = m_bindings[name];
	if (binding.m_mode != mode)
	{
		binding.m_mode = mode;
		m_bCompositionDirty = true;
	}
	outDiagnostic = "updated global-illumination probe mode";
	return true;
}

bool GlobalIlluminationECS::PreloadProbe(
	const std::string& name,
	std::string& outDiagnostic)
{
	InitializeFromWorld();
	if (m_worldSettings.m_mode != EGlobalIlluminationMode::Baked)
	{
		outDiagnostic =
			"baked probe assets are inactive outside Baked GI mode";
		return false;
	}
	if (!m_bindings.ContainsKey(name))
	{
		outDiagnostic = "unknown global-illumination probe state '" + name + "'";
		return false;
	}
	RuntimeBinding& binding = m_bindings[name];
	binding.m_bPreload = true;
	return StartLoad(name, binding, outDiagnostic);
}

bool GlobalIlluminationECS::UnloadProbe(
	const std::string& name,
	std::string& outDiagnostic)
{
	InitializeFromWorld();
	if (!m_bindings.ContainsKey(name))
	{
		outDiagnostic = "unknown global-illumination probe state '" + name + "'";
		return false;
	}
	RuntimeBinding& binding = m_bindings[name];
	if (binding.m_weight > 0.0f)
	{
		outDiagnostic = "cannot unload active global-illumination probe state '" +
			name + "'; set its weight to zero first";
		return false;
	}
	binding.m_bPreload = false;
	if (binding.m_bRuntimeRetained)
	{
		if (GIProbesImporter* importer =
			App::GetSubmodule<GIProbesImporter>())
		{
			importer->ReleaseRuntimeGIProbes(binding.m_assetId);
		}
		binding.m_bRuntimeRetained = false;
	}
	binding.m_loadTask.Clear();
	binding.m_asset.Clear();
	binding.m_residency = EGlobalIlluminationProbeResidency::Unloaded;
	binding.m_observedRevision = 0u;
	binding.m_diagnostic.clear();
	outDiagnostic = "unloaded global-illumination probe state '" + name + "'";
	return true;
}

GlobalIlluminationSnapshotPtr GlobalIlluminationECS::GetActiveSnapshot() const
{
	m_snapshotLock.Lock();
	GlobalIlluminationSnapshotPtr snapshot = m_activeSnapshot;
	m_snapshotLock.Unlock();
	return snapshot;
}

TVector<GlobalIlluminationProbeState> GlobalIlluminationECS::GetProbeStates() const
{
	struct SortedBinding final
	{
		std::string m_name{};
		const RuntimeBinding* m_binding = nullptr;
	};
	TVector<SortedBinding> sortedBindings;
	sortedBindings.Reserve(m_bindings.Num());
	for (const auto& entry : m_bindings)
	{
		sortedBindings.Add({ entry.m_first, entry.m_second });
	}
	std::sort(
		sortedBindings.begin(),
		sortedBindings.end(),
		[](const SortedBinding& lhs, const SortedBinding& rhs)
		{
			return lhs.m_name < rhs.m_name;
		});
	TVector<GlobalIlluminationProbeState> states;
	states.Reserve(sortedBindings.Num());
	for (const SortedBinding& sorted : sortedBindings)
	{
		const std::string& name = sorted.m_name;
		const RuntimeBinding& binding = *sorted.m_binding;
		GlobalIlluminationProbeState state;
		state.m_name = name;
		state.m_asset = binding.m_assetId;
		state.m_mode = binding.m_mode;
		state.m_weight = binding.m_weight;
		state.m_residency = binding.m_residency;
		state.m_assetRevision = binding.m_observedRevision;
		state.m_diagnostic = binding.m_diagnostic;
		states.Add(std::move(state));
	}
	return states;
}

std::string GlobalIlluminationECS::GetDiagnostic() const
{
	m_snapshotLock.Lock();
	std::string diagnostic = m_diagnostic;
	m_snapshotLock.Unlock();
	return diagnostic;
}

RuntimeGIProbesStatus GlobalIlluminationECS::GetRuntimeGIProbesStatus() const
{
	RuntimeGIProbesStatus status = m_runtimeProbes.GetStatus();
	if (m_runtimeScenePreparationTask &&
		!m_runtimeScenePreparationTask->IsFinished())
	{
		status.m_bEnabled = true;
		status.m_lifecycle = ERuntimeGIProbesLifecycle::PreparingScene;
		status.m_diagnostic = m_runtimePreparationDiagnostic.empty() ?
			"preparing an immutable runtime GI scene" :
			m_runtimePreparationDiagnostic;
	}
	else if (m_bRuntimePreparationFailed)
	{
		status.m_lifecycle = ERuntimeGIProbesLifecycle::Failed;
		status.m_diagnostic = m_runtimePreparationDiagnostic;
	}
	return status;
}

bool GlobalIlluminationECS::SetRuntimeGIProbesPreviewEnabled(
	bool bEnabled,
	std::string& outDiagnostic)
{
	if (bEnabled &&
		m_worldSettings.m_mode != EGlobalIlluminationMode::Runtime)
	{
		outDiagnostic =
			"select Runtime GI mode before enabling preview";
		return false;
	}
	if (m_bRuntimePreviewEnabled == bEnabled)
	{
		outDiagnostic = bEnabled ?
			"runtime GI preview is already enabled" :
			"runtime GI preview is already disabled";
		return true;
	}
	m_bRuntimePreviewEnabled = bEnabled;
	if (bEnabled)
	{
		m_bRuntimeSceneRebuildRequested = true;
		m_bRuntimePreparationFailed = false;
		m_runtimePreparationRetrySeconds = 0.0f;
		outDiagnostic = "enabled experimental runtime GI preview";
	}
	else
	{
		StopRuntimeProvider(true);
		outDiagnostic = "disabled experimental runtime GI preview";
	}
	return true;
}

bool GlobalIlluminationECS::SetRuntimeGIProbesPaused(
	bool bPaused,
	std::string& outDiagnostic)
{
	const RuntimeGIProbesStatus status = m_runtimeProbes.GetStatus();
	if (!status.m_bEnabled)
	{
		outDiagnostic = "experimental runtime GI probes are not running";
		return false;
	}
	m_runtimeProbes.SetPaused(bPaused);
	outDiagnostic = bPaused ?
		"paused experimental runtime GI probes" :
		"resumed experimental runtime GI probes";
	return true;
}

bool GlobalIlluminationECS::SetRuntimeGIProbesEditorBudget(
	Settings::ERuntimeGIProbesEditorBudget budget,
	std::string& outDiagnostic)
{
	if (m_runtimeEditorBudget == budget)
	{
		outDiagnostic = "runtime GI preview budget is already active";
		return true;
	}
	m_runtimeEditorBudget = budget;
	if (!m_runtimePreparedScene || !m_runtimeProbes.GetStatus().m_bEnabled)
	{
		outDiagnostic = "updated runtime GI preview budget";
		return true;
	}
	glm::vec3 priorityPosition;
	if (!TryGetRuntimePriorityPosition(priorityPosition))
	{
		outDiagnostic =
			"updated runtime GI preview budget; solver is waiting for an active camera";
		return true;
	}
	const bool bStarted = StartRuntimeSolver(priorityPosition, outDiagnostic);
	if (bStarted)
	{
		m_runtimeObservedQuality = ResolveRuntimeQualitySettings();
		m_bRuntimeObservedQualityValid = true;
	}
	return bStarted;
}

bool GlobalIlluminationECS::RestartRuntimeGIProbes(
	std::string& outDiagnostic)
{
	glm::vec3 priorityPosition;
	if (!ShouldRunRuntimeProvider())
	{
		outDiagnostic =
			"runtime GI probes are disabled by mode, preview, or quality settings";
		return false;
	}
	if (!m_runtimePreparedScene)
	{
		m_bRuntimeSceneRebuildRequested = true;
		outDiagnostic =
			"runtime GI scene is not prepared; requested a scene rebuild";
		return true;
	}
	if (!TryGetRuntimePriorityPosition(priorityPosition))
	{
		outDiagnostic = "runtime GI probes require an active camera";
		return false;
	}
	return StartRuntimeSolver(priorityPosition, outDiagnostic, false);
}

bool GlobalIlluminationECS::RebuildRuntimeGIProbesScene(
	std::string& outDiagnostic)
{
	if (m_worldSettings.m_mode != EGlobalIlluminationMode::Runtime)
	{
		outDiagnostic =
			"select Runtime GI mode before rebuilding its scene snapshot";
		return false;
	}
	if (m_runtimeScenePreparationCancel)
	{
		m_runtimeScenePreparationCancel->store(
			true,
			std::memory_order_release);
	}
	m_runtimeSceneSnapshot.Clear();
	m_bRuntimeSceneRebuildRequested = true;
	m_bRuntimePreparationFailed = false;
	m_runtimePreparationRetrySeconds = 0.0f;
	m_runtimePreparationDiagnostic =
		"runtime GI scene rebuild was requested";
	outDiagnostic = m_runtimePreparationDiagnostic;
	return true;
}

void GlobalIlluminationECS::SetRuntimeGIProbesWorkAllowed(
	bool bAllowed) noexcept
{
	m_runtimeProbes.SetWorkAllowed(bAllowed);
}

void GlobalIlluminationECS::InitializeFromWorld()
{
	if (m_bInitialized || !GetWorld())
	{
		return;
	}
	m_bInitialized = true;
	for (const auto& entry : m_worldSettings.m_probes)
	{
		RuntimeBinding binding;
		binding.m_assetId = entry.m_second->m_asset;
		binding.m_mode = entry.m_second->m_mode;
		binding.m_weight = entry.m_second->m_initialWeight;
		binding.m_bPreload = entry.m_second->m_bPreload;
		m_bindings.Insert(entry.m_first, std::move(binding));
	}

	for (const auto& entry : m_bindings)
	{
		const std::string& name = entry.m_first;
		RuntimeBinding& binding = *entry.m_second;
		if (m_worldSettings.m_mode == EGlobalIlluminationMode::Baked &&
			IsEnabled() &&
			(binding.m_bPreload || binding.m_weight > 0.0f))
		{
			std::string loadDiagnostic;
			StartLoad(name, binding, loadDiagnostic);
		}
	}

	const uint32_t requestedCount = CountPositiveWeights();
	const uint32_t budget = GetMaxProbeStatesPerSnapshot();
	if (requestedCount > budget)
	{
		SetDiagnostic(
			"world requests " + std::to_string(requestedCount) +
			" active global-illumination probe states, but the quality budget is " +
			std::to_string(budget) + "; environment irradiance fallback remains active");
	}
}

void GlobalIlluminationECS::TickBakedProvider()
{
	SAILOR_PROFILE_FUNCTION();
	if (HasRuntimeProviderState())
	{
		StopRuntimeProvider(true);
	}
	RefreshResidency();
	RecomposeIfNeeded();
}

void GlobalIlluminationECS::TickRuntimeProvider(float deltaTime)
{
	SAILOR_PROFILE_FUNCTION();
	if (!ShouldRunRuntimeProvider())
	{
		if (HasRuntimeProviderState())
		{
			StopRuntimeProvider(true);
		}
		SetDiagnostic(App::IsEditorMode() && !m_bRuntimePreviewEnabled ?
			"experimental runtime GI preview is disabled in the editor" :
			"experimental runtime GI probes are disabled by the active quality profile");
		return;
	}

	glm::vec3 priorityPosition;
	RuntimeGIProbeView view;
	if (!TryGetRuntimePriorityPosition(priorityPosition, &view))
	{
		SetDiagnostic(
			"experimental runtime GI probes are waiting for an active camera");
		return;
	}
	const RuntimeGIProbesQualitySettings quality =
		ResolveRuntimeQualitySettings();
	if (!m_bRuntimeObservedQualityValid)
	{
		m_runtimeObservedQuality = quality;
		m_bRuntimeObservedQualityValid = true;
	}
	else if (m_runtimeObservedQuality != quality)
	{
		m_runtimeObservedQuality = quality;
		if (m_runtimePreparedScene &&
			!m_runtimeScenePreparationTask)
		{
			std::string diagnostic;
			if (!StartRuntimeSolver(priorityPosition, diagnostic))
			{
				SetDiagnostic(diagnostic);
			}
		}
	}

	ConsumeRuntimeScenePreparation(priorityPosition);
	m_runtimePreparationRetrySeconds = (std::max)(
		0.0f,
		m_runtimePreparationRetrySeconds - (std::max)(deltaTime, 0.0f));
	if (m_bRuntimeSceneRebuildRequested &&
		!m_runtimeScenePreparationTask &&
		m_runtimePreparationRetrySeconds <= 0.0f)
	{
		m_bRuntimeSceneRebuildRequested = false;
		m_runtimeRevisionPollSeconds = 0.0f;
		std::string diagnostic;
		if (!BeginRuntimeScenePreparation(diagnostic))
		{
			m_bRuntimePreparationFailed = true;
			m_runtimePreparationDiagnostic = diagnostic;
			SetDiagnostic(diagnostic);
			m_runtimePreparationRetrySeconds = 0.5f;
		}
	}

	if (!m_runtimeScenePreparationTask &&
		!m_bRuntimeSceneRebuildRequested)
	{
		m_runtimeRevisionPollSeconds += (std::max)(deltaTime, 0.0f);
		if (m_runtimeRevisionPollSeconds >= 0.5f)
		{
			m_runtimeRevisionPollSeconds = 0.0f;
			GIProbesSceneCaptureRequest request;
			request.m_settings = ResolveRuntimeGIProbesBakeSettings(
				m_worldSettings.m_runtimeProbes,
				quality,
				0u);
			request.m_sourceIdentity = GetWorld()->GetName();
			GIProbesSceneRevision revision;
			std::string observationDiagnostic;
			if (ObserveGIProbesSceneRevision(
					GetWorld(),
					request,
					revision,
					observationDiagnostic) &&
				(revision.HasChanges(m_runtimePreparationRevision,
					m_worldSettings.m_runtimeProbes.m_sunAngleThresholdDegrees) ||
					!m_runtimeSceneMaterialWatch.HasUnchangedMaterials()))
			{
				const auto status = m_runtimeProbes.GetStatus();
				// Let each light generation publish once before replacing it again.
				// Geometry changes must still invalidate the old transport immediately.
				if (revision.m_geometry != m_runtimePreparationRevision.m_geometry ||
					!m_runtimeSceneMaterialWatch.HasUnchangedSurfaces() ||
					!m_runtimePreparedScene || !status.m_bEnabled ||
					status.m_lifecycle == ERuntimeGIProbesLifecycle::Failed ||
					status.m_publishedRevision > m_runtimeStartedPublishedRevision)
				{
					m_bRuntimeSceneRebuildRequested = true;
					m_runtimePreparationDiagnostic =
						"runtime GI contributors changed; preparing the next scene generation";
				}
			}
		}
	}

	if (m_worldSettings.m_runtimeProbes.m_cameraRelative && m_runtimePreparedScene &&
		!m_runtimeScenePreparationTask && !m_bRuntimeSceneRebuildRequested)
	{
		const float spacing = m_worldSettings.m_runtimeProbes.m_minProbeSpacing * quality.m_spacingMultiplier;
		const bool viewChanged = std::abs(glm::dot(view.m_rotation, m_runtimeGridView.m_rotation)) < 0.999f ||
			std::abs(view.m_verticalFov - m_runtimeGridView.m_verticalFov) > 1.0f ||
			std::abs(view.m_aspect - m_runtimeGridView.m_aspect) > 0.01f ||
			view.m_near != m_runtimeGridView.m_near || view.m_far != m_runtimeGridView.m_far;
		if (viewChanged || glm::any(glm::greaterThan(glm::abs(priorityPosition - m_runtimeGridAnchor), glm::vec3(spacing * 1.5f))))
		{
			std::string diagnostic;
			if (!StartRuntimeSolver(priorityPosition, diagnostic))
			{
				SetDiagnostic(diagnostic);
			}
		}
	}
	m_runtimeProbes.Tick(deltaTime);
	PublishRuntimeSnapshotIfNeeded();
}

bool GlobalIlluminationECS::BeginRuntimeScenePreparation(
	std::string& outDiagnostic)
{
	SAILOR_PROFILE_FUNCTION();
	if (!GetWorld())
	{
		outDiagnostic = "runtime GI scene capture requires an active world";
		return false;
	}
	if (m_runtimeScenePreparationTask &&
		!m_runtimeScenePreparationTask->IsFinished())
	{
		outDiagnostic = "runtime GI scene preparation is already in progress";
		return true;
	}

	const RuntimeGIProbesQualitySettings quality =
		ResolveRuntimeQualitySettings();
	const GIProbesBakeSettings bakeSettings = ResolveRuntimeGIProbesBakeSettings(
		m_worldSettings.m_runtimeProbes,
		quality,
		0u);
	GIProbesSceneCaptureRequest captureRequest;
	captureRequest.m_settings = bakeSettings;
	captureRequest.m_sourceIdentity = GetWorld()->GetName();
	GIProbesSceneSnapshot snapshot;
	TVector<std::string> warnings;
	GIProbesSceneRevision revision;
	if (!ObserveGIProbesSceneRevision(GetWorld(), captureRequest, revision, outDiagnostic))
	{
		return false;
	}
	const bool bReuseGeometry = m_runtimeSceneSnapshot && m_runtimePreparedScene &&
		revision.m_geometry == m_runtimeSceneSnapshot->m_observedRevision.m_geometry &&
		revision.m_geometry == m_runtimePreparedScene->m_observedRevision.m_geometry &&
		m_runtimeSceneMaterialWatch.HasUnchangedSurfaces();
	const auto reportWarning = [&warnings](const std::string& warning) { warnings.Add(warning); };
	if (bReuseGeometry)
	{
		snapshot = *m_runtimeSceneSnapshot;
		if (!m_runtimeSceneMaterialWatch.HasUnchangedMaterials())
		{
			snapshot.m_materials = Raytracing::PathTracer::CaptureMaterials(
				m_runtimeSceneMaterialWatch.m_slots, &m_runtimeSceneMaterialWatch.m_materials);
		}
	}
	const bool bCaptured = bReuseGeometry ?
		CaptureGIProbesSceneLighting(GetWorld(), captureRequest, snapshot, outDiagnostic, reportWarning) :
		CaptureGIProbesScene(GetWorld(), captureRequest, snapshot, outDiagnostic,
			reportWarning, &m_runtimeSceneMaterialWatch);
	if (!bCaptured)
	{
		return false;
	}
	m_runtimePreparationRevision = snapshot.m_observedRevision;
	const size_t captureWarningCount = warnings.Num();

	if (m_runtimeScenePreparationCancel)
	{
		m_runtimeScenePreparationCancel->store(
			true,
			std::memory_order_release);
	}
	m_runtimeScenePreparationCancel =
		TSharedPtr<std::atomic<bool>>::Make(false);
	const auto cancel = m_runtimeScenePreparationCancel;
	const auto immutableSnapshot =
		GIProbesSceneSnapshotPtr::Make(std::move(snapshot));
	m_runtimeSceneSnapshot = immutableSnapshot;
	const auto previous = bReuseGeometry ? m_runtimePreparedScene : GIProbesPreparedScenePtr{};
	const uint64_t requestId = ++m_runtimeScenePreparationRequestId;
	m_runtimeScenePreparationTask =
		Tasks::CreateTask<RuntimeScenePreparationResult>(
			"GlobalIlluminationECS:Prepare Runtime GI Scene"_h,
			[immutableSnapshot, previous, bakeSettings, cancel, requestId,
				captureWarningCount]()
			{
				RuntimeScenePreparationResult result;
				result.m_requestId = requestId;
				GIProbesPreparedScene preparedScene;
				TVector<std::string> preparationWarnings;
				const bool bPrepared = PrepareGIProbesScene(
					*immutableSnapshot,
					bakeSettings,
					cancel.GetRawPtr(),
					preparedScene,
					result.m_diagnostic,
					{},
					[&preparationWarnings](const std::string& warning)
					{
						preparationWarnings.Add(warning);
					}, previous.GetRawPtr());
				const size_t warningCount = captureWarningCount +
					preparationWarnings.Num();
				if (warningCount > 0u)
				{
					const std::string warningDiagnostic =
						std::to_string(warningCount) +
						" contributor warnings were reported";
					result.m_diagnostic = result.m_diagnostic.empty() ?
						warningDiagnostic :
						result.m_diagnostic + "; " + warningDiagnostic;
				}
				if (bPrepared)
				{
					result.m_scene = GIProbesPreparedScenePtr::Make(
						std::move(preparedScene));
				}
				return result;
			},
			EThreadType::Background);
	m_runtimeScenePreparationTask->Run();
	m_bRuntimeSceneRebuildRequested = false;
	m_bRuntimePreparationFailed = false;
	m_runtimePreparationDiagnostic =
		"preparing an immutable runtime GI scene";
	outDiagnostic = m_runtimePreparationDiagnostic;
	return true;
}

void GlobalIlluminationECS::ConsumeRuntimeScenePreparation(
	const glm::vec3& priorityPosition)
{
	SAILOR_PROFILE_FUNCTION();
	if (!m_runtimeScenePreparationTask ||
		!m_runtimeScenePreparationTask->IsFinished())
	{
		return;
	}
	RuntimeScenePreparationResult result =
		m_runtimeScenePreparationTask->GetResult();
	m_runtimeScenePreparationTask.Clear();
	m_runtimeScenePreparationCancel.Clear();
	const bool bSurfacesUnchanged = m_runtimeSceneMaterialWatch.HasUnchangedSurfaces();
	if (result.m_requestId != m_runtimeScenePreparationRequestId)
	{
		return;
	}
	const RuntimeGIProbesQualitySettings quality =
		ResolveRuntimeQualitySettings();
	GIProbesSceneCaptureRequest observationRequest;
	observationRequest.m_settings = ResolveRuntimeGIProbesBakeSettings(
		m_worldSettings.m_runtimeProbes,
		quality,
		0u);
	observationRequest.m_sourceIdentity = GetWorld() ?
		GetWorld()->GetName() : std::string();
	GIProbesSceneRevision currentRevision;
	std::string observationDiagnostic;
	// Mesh/landscape publication runs later in the same tick. Their observed revision
	// cannot yet report a material edit made this frame, so validate on the owner too.
	const auto attemptedRevision = result.m_scene ?
		result.m_scene->m_observedRevision : m_runtimePreparationRevision;
	if (m_bRuntimeSceneRebuildRequested || !bSurfacesUnchanged || !ObserveGIProbesSceneRevision(
			GetWorld(),
			observationRequest,
			currentRevision,
			observationDiagnostic) ||
		currentRevision.m_geometry != attemptedRevision.m_geometry ||
		(!result.m_scene && currentRevision != attemptedRevision))
	{
		m_runtimeSceneSnapshot.Clear();
		m_runtimeSceneMaterialWatch = {};
		m_bRuntimeSceneRebuildRequested = true;
		m_bRuntimePreparationFailed = false;
		m_runtimePreparationRetrySeconds = 0.1f;
		m_runtimePreparationDiagnostic = observationDiagnostic.empty() ?
			"GI contributors changed during scene preparation; retrying" :
			std::move(observationDiagnostic);
		SetDiagnostic(m_runtimePreparationDiagnostic);
		return;
	}
	if (!result.m_scene)
	{
		m_bRuntimePreparationFailed = true;
		m_runtimePreparationDiagnostic = result.m_diagnostic.empty() ?
			"runtime GI scene preparation failed" :
			std::move(result.m_diagnostic);
		SetDiagnostic(m_runtimePreparationDiagnostic);
		return;
	}

	m_runtimePreparedScene = std::move(result.m_scene);
	m_bRuntimePreparationFailed = false;
	m_runtimePreparationDiagnostic = std::move(result.m_diagnostic);
	std::string startDiagnostic;
	if (!StartRuntimeSolver(priorityPosition, startDiagnostic))
	{
		m_bRuntimePreparationFailed = true;
		m_runtimePreparationDiagnostic = std::move(startDiagnostic);
		SetDiagnostic(m_runtimePreparationDiagnostic);
	}
}

bool GlobalIlluminationECS::StartRuntimeSolver(
	const glm::vec3& priorityPosition,
	std::string& outDiagnostic,
	bool bReuseExistingProbes)
{
	SAILOR_PROFILE_FUNCTION();
	if (!m_runtimePreparedScene || !m_runtimePreparedScene->m_sampler)
	{
		outDiagnostic = "runtime GI scene has no prepared ray sampler";
		return false;
	}
	RuntimeGIProbesStartRequest request;
	request.m_bReuseExistingProbes = bReuseExistingProbes;
	request.m_worldSettings = m_worldSettings.m_runtimeProbes;
	request.m_qualitySettings = ResolveRuntimeQualitySettings();
	request.m_sampler = m_runtimePreparedScene->m_sampler;
	request.m_priorityPosition = priorityPosition;
	TryGetRuntimePriorityPosition(request.m_priorityPosition, &request.m_view);
	request.m_geometryBounds = m_runtimePreparedScene->m_worldBounds;
	request.m_geometryGeneration =
		m_runtimePreparedScene->m_geometryHash;
	request.m_lightingGeneration =
		m_runtimePreparedScene->m_lightingHash;
	request.m_randomSeed = static_cast<uint32_t>(
		m_runtimePreparedScene->m_geometryHash ^
		(m_runtimePreparedScene->m_geometryHash >> 32u));
	if (!m_runtimeProbes.Start(request, outDiagnostic))
	{
		return false;
	}
	const float spacing = request.m_worldSettings.m_minProbeSpacing * request.m_qualitySettings.m_spacingMultiplier;
	m_runtimeGridView = request.m_view;
	m_runtimeGridAnchor = (glm::floor(priorityPosition / spacing) + 0.5f) * spacing;
	m_runtimeStartedPublishedRevision = m_runtimeProbes.GetStatus().m_publishedRevision;
	SetDiagnostic(outDiagnostic);
	return true;
}

void GlobalIlluminationECS::PublishRuntimeSnapshotIfNeeded()
{
	SAILOR_PROFILE_FUNCTION();
	const RuntimeGIProbesStatus status = m_runtimeProbes.GetStatus();
	if (status.m_publishedRevision == 0u ||
		status.m_publishedRevision == m_runtimePublishedRevision)
	{
		return;
	}
	GIProbesDataPtr data = m_runtimeProbes.GetPublishedData();
	if (!data)
	{
		return;
	}

	GlobalIlluminationSnapshotPtr snapshot =
		GlobalIlluminationSnapshotPtr::Make();
	snapshot->m_generation = ++m_generation;
	snapshot->m_lightingHash = data->m_lightingHash;
	snapshot->m_layout = data;
	RHI::RHIGlobalIlluminationState state;
	state.m_name = data->m_stateName;
	state.m_data = data;
	state.m_effectiveWeight = 1.0f;
	state.m_mode = EGlobalIlluminationProbeMode::Blend;
	snapshot->m_states.Add(std::move(state));
	snapshot->m_qualityBudget = 1u;
	m_snapshotLock.Lock();
	m_activeSnapshot = std::move(snapshot);
	m_diagnostic = status.m_diagnostic;
	m_snapshotLock.Unlock();
	m_runtimePublishedRevision = status.m_publishedRevision;
	m_compositionCount.fetch_add(1u, std::memory_order_release);
}

void GlobalIlluminationECS::StopRuntimeProvider(bool bClearSnapshot)
{
	if (m_runtimeScenePreparationCancel)
	{
		m_runtimeScenePreparationCancel->store(
			true,
			std::memory_order_release);
	}
	m_runtimeScenePreparationTask.Clear();
	m_runtimeScenePreparationCancel.Clear();
	m_runtimeSceneMaterialWatch = {};
	m_runtimeSceneSnapshot.Clear();
	m_runtimePreparedScene.Clear();
	m_runtimePreparationRevision = {};
	m_runtimeProbes.Disable();
	m_runtimePublishedRevision = 0u;
	m_runtimeStartedPublishedRevision = 0u;
	m_bRuntimeObservedQualityValid = false;
	m_bRuntimeSceneRebuildRequested = true;
	m_bRuntimePreparationFailed = false;
	m_runtimeRevisionPollSeconds = 0.0f;
	m_runtimePreparationRetrySeconds = 0.0f;
	m_runtimePreparationDiagnostic.clear();
	if (bClearSnapshot)
	{
		ClearActiveSnapshot();
	}
}

bool GlobalIlluminationECS::HasRuntimeProviderState() const
{
	return m_runtimeScenePreparationTask ||
		m_runtimeScenePreparationCancel ||
		m_runtimePreparedScene ||
		m_runtimeProbes.GetStatus().m_bEnabled ||
		m_runtimePublishedRevision != 0u ||
		m_bRuntimeObservedQualityValid ||
		m_bRuntimePreparationFailed;
}

bool GlobalIlluminationECS::ShouldRunRuntimeProvider() const noexcept
{
	const auto& quality =
		App::GetActiveGraphicsSettings().m_runtimeGIProbes;
	return m_worldSettings.m_mode == EGlobalIlluminationMode::Runtime &&
		(App::IsEditorMode() ? m_bRuntimePreviewEnabled : quality.m_bEnabled) &&
		GetMaxProbeStatesPerSnapshot() > 0u;
}

RuntimeGIProbesQualitySettings
GlobalIlluminationECS::ResolveRuntimeQualitySettings() const noexcept
{
	RuntimeGIProbesQualitySettings quality =
		App::GetActiveGraphicsSettings().m_runtimeGIProbes;
	if (!App::IsEditorMode())
	{
		return quality;
	}
	quality.m_bEnabled = true;
	if (m_runtimeEditorBudget ==
		Settings::ERuntimeGIProbesEditorBudget::Eco)
	{
		quality.m_maxActiveProbes = (std::min)(
			quality.m_maxActiveProbes,
			2048u);
		quality.m_workerCount = 1u;
		quality.m_cpuDutyFraction = (std::min)(
			quality.m_cpuDutyFraction,
			0.1f);
		quality.m_cpuBudgetMilliseconds = (std::min)(
			quality.m_cpuBudgetMilliseconds,
			2.0f);
		quality.m_maxPublicationsPerSecond = (std::min)(
			quality.m_maxPublicationsPerSecond,
			1.0f);
	}
	return quality;
}

bool GlobalIlluminationECS::TryGetRuntimePriorityPosition(
	glm::vec3& outPosition, RuntimeGIProbeView* view) const
{
	CameraECS* camera = GetWorld() ? GetWorld()->GetECS<CameraECS>() : nullptr;
	if (!camera)
	{
		return false;
	}
	Math::Transform transform;
	CameraData cameraData;
	if (!camera->TryGetActiveCamera(transform, cameraData))
	{
		return false;
	}
	if (view)
	{
		*view = { transform.GetRotation(), cameraData.GetFov(), cameraData.GetAspect(), cameraData.GetZNear(), cameraData.GetZFar() };
	}
	outPosition = glm::vec3(transform.m_position);
	return std::isfinite(outPosition.x) &&
		std::isfinite(outPosition.y) &&
		std::isfinite(outPosition.z);
}

bool GlobalIlluminationECS::StartLoad(
	const std::string& name,
	RuntimeBinding& binding,
	std::string& outDiagnostic)
{
	if (binding.m_asset && binding.m_asset->IsReady())
	{
		binding.m_residency = EGlobalIlluminationProbeResidency::Resident;
		outDiagnostic = "global-illumination probe state is already resident";
		return true;
	}
	if (binding.m_loadTask && !binding.m_loadTask->IsFinished())
	{
		binding.m_residency = EGlobalIlluminationProbeResidency::Loading;
		outDiagnostic = "global-illumination probe state is already loading";
		return true;
	}
	GIProbesImporter* importer = App::GetSubmodule<GIProbesImporter>();
	if (!importer || !binding.m_assetId)
	{
		binding.m_residency = EGlobalIlluminationProbeResidency::Failed;
		binding.m_diagnostic = "no GI probe importer or asset reference is available";
		outDiagnostic = binding.m_diagnostic;
		return false;
	}
	if (!binding.m_bRuntimeRetained)
	{
		importer->RetainRuntimeGIProbes(binding.m_assetId);
		binding.m_bRuntimeRetained = true;
	}
	binding.m_loadTask = importer->LoadGIProbes(
		binding.m_assetId,
		binding.m_asset);
	if (!binding.m_loadTask)
	{
		binding.m_residency = EGlobalIlluminationProbeResidency::Failed;
		binding.m_diagnostic = "cannot start loading .probes asset for state '" +
			name + "'";
		outDiagnostic = binding.m_diagnostic;
		return false;
	}
	binding.m_residency = EGlobalIlluminationProbeResidency::Loading;
	binding.m_diagnostic.clear();
	outDiagnostic = "started loading global-illumination probe state '" + name + "'";
	return true;
}

void GlobalIlluminationECS::RefreshResidency()
{
	SAILOR_PROFILE_FUNCTION();
	for (const auto& entry : m_bindings)
	{
		RuntimeBinding& binding = *entry.m_second;
		if (!binding.m_asset)
		{
			continue;
		}
		if (binding.m_asset->IsReady())
		{
			binding.m_residency = EGlobalIlluminationProbeResidency::Resident;
			const uint64_t revision = binding.m_asset->GetRevision();
			if (revision != binding.m_observedRevision)
			{
				binding.m_observedRevision = revision;
				binding.m_diagnostic = binding.m_asset->GetSnapshot().m_diagnostic;
				m_bCompositionDirty = true;
			}
		}
		else if (binding.m_loadTask && binding.m_loadTask->IsFinished())
		{
			binding.m_residency = EGlobalIlluminationProbeResidency::Failed;
			binding.m_diagnostic = binding.m_asset->GetSnapshot().m_diagnostic;
		}
		else
		{
			binding.m_residency = EGlobalIlluminationProbeResidency::Loading;
		}
	}
}

void GlobalIlluminationECS::RecomposeIfNeeded()
{
	SAILOR_PROFILE_FUNCTION();
	if (!m_bCompositionDirty)
	{
		return;
	}
	const uint32_t budget = GetMaxProbeStatesPerSnapshot();
	if (budget == 0u)
	{
		ClearActiveSnapshot();
		m_bCompositionDirty = false;
		SetDiagnostic("Global Illumination ECS is disabled by the active quality preset");
		return;
	}

	struct SortedBinding final
	{
		std::string m_name{};
		RuntimeBinding* m_binding = nullptr;
	};
	TVector<SortedBinding> sortedBindings;
	sortedBindings.Reserve(m_bindings.Num());
	for (const auto& entry : m_bindings)
	{
		sortedBindings.Add({ entry.m_first, entry.m_second });
	}
	std::sort(
		sortedBindings.begin(),
		sortedBindings.end(),
		[](const SortedBinding& lhs, const SortedBinding& rhs)
		{
			return lhs.m_name < rhs.m_name;
		});
	TVector<GIProbesCompositionInput> inputs;
	inputs.Reserve(sortedBindings.Num());
	for (const SortedBinding& sorted : sortedBindings)
	{
		const std::string& name = sorted.m_name;
		RuntimeBinding& binding = *sorted.m_binding;
		if (binding.m_weight <= 0.0f)
		{
			continue;
		}
		if (!binding.m_asset)
		{
			std::string loadDiagnostic;
			StartLoad(name, binding, loadDiagnostic);
			return;
		}
		if (!binding.m_asset->IsReady())
		{
			if (binding.m_residency == EGlobalIlluminationProbeResidency::Failed)
			{
				SetDiagnostic(
					"cannot compose Global Illumination ECS snapshot because state '" +
					name + "' failed: " + binding.m_diagnostic);
			}
			return;
		}
		GIProbesCompositionInput input;
		input.m_name = name;
		input.m_data = binding.m_asset->GetSnapshot().m_data;
		input.m_mode = binding.m_mode;
		input.m_weight = binding.m_weight;
		input.m_asset = binding.m_assetId;
		inputs.Add(std::move(input));
	}

	GIProbesCompositionPlan plan = GIProbesComposer::BuildPlan(
		inputs,
		budget,
		EGIProbesCompositionValidation::TrustedAssetMetadata);
	if (plan.m_status == EGIProbesCompositionStatus::Disabled)
	{
		ClearActiveSnapshot();
		m_bCompositionDirty = false;
		SetDiagnostic("no active baked probe states; using environment irradiance fallback");
		return;
	}
	if (!plan.IsSuccess())
	{
		m_rejectedCompositionCount.fetch_add(1u, std::memory_order_release);
		m_bCompositionDirty = false;
		const GlobalIlluminationSnapshotPtr activeSnapshot = GetActiveSnapshot();
		if (activeSnapshot && activeSnapshot->m_states.Num() <= budget)
		{
			SetDiagnostic(
				"Global Illumination ECS preserved the last complete snapshot: " +
				plan.m_diagnostic);
		}
		else
		{
			ClearActiveSnapshot();
			SetDiagnostic(
				"Global Illumination ECS is using environment irradiance fallback: " +
				plan.m_diagnostic);
		}
		return;
	}

	GlobalIlluminationSnapshotPtr snapshot =
		GlobalIlluminationSnapshotPtr::Make();
	snapshot->m_generation = ++m_generation;
	snapshot->m_lightingHash = plan.m_lightingHash;
	snapshot->m_layout = plan.m_layout;
	snapshot->m_states.Reserve(plan.m_states.Num());
	for (size_t stateIndex = 0u;
		stateIndex < plan.m_states.Num();
		++stateIndex)
	{
		RHI::RHIGlobalIlluminationState state;
		state.m_name = std::move(plan.m_names[stateIndex]);
		state.m_asset = plan.m_assets[stateIndex];
		state.m_data = std::move(plan.m_states[stateIndex]);
		state.m_effectiveWeight = plan.m_effectiveWeights[stateIndex];
		state.m_mode = plan.m_modes[stateIndex];
		snapshot->m_states.Add(std::move(state));
	}
	snapshot->m_qualityBudget = budget;
	m_snapshotLock.Lock();
	m_activeSnapshot = std::move(snapshot);
	m_diagnostic = plan.m_diagnostic;
	m_snapshotLock.Unlock();
	m_compositionCount.fetch_add(1u, std::memory_order_release);
	m_bCompositionDirty = false;
}

void GlobalIlluminationECS::DrawDebugVisualization() const
{
	SAILOR_PROFILE_FUNCTION();
	if (!GetWorld())
	{
		return;
	}
	const RHI::ESceneViewRenderMode mode = App::GetEditorRenderMode();
	if (mode != RHI::ESceneViewRenderMode::GlobalIlluminationProbes &&
		mode != RHI::ESceneViewRenderMode::GlobalIlluminationBricks &&
		mode != RHI::ESceneViewRenderMode::GlobalIlluminationValidity &&
		mode != RHI::ESceneViewRenderMode::GlobalIlluminationVisibility)
	{
		return;
	}

	const GlobalIlluminationSnapshotPtr snapshot = GetActiveSnapshot();
	if (!snapshot || !snapshot->m_layout)
	{
		return;
	}
	RHI::DebugContext* debugContext =
		GetWorld()->GetDebugContext().GetRawPtr();
	if (!debugContext)
	{
		return;
	}

	const GIProbesData& layout = *snapshot->m_layout;
	if (mode == RHI::ESceneViewRenderMode::GlobalIlluminationBricks)
	{
		constexpr size_t MaxDebugBricks = 2048u;
		const size_t stride = (std::max)(
			static_cast<size_t>(1u),
			(layout.m_bricks.Num() + MaxDebugBricks - 1u) / MaxDebugBricks);
		for (size_t brickIndex = 0u;
			brickIndex < layout.m_bricks.Num();
			brickIndex += stride)
		{
			const GIProbeBrick& brick = layout.m_bricks[brickIndex];
			const float level = layout.m_bakeSettings.m_maxSubdivisionLevel > 0u ?
				static_cast<float>(brick.m_subdivisionLevel) /
				static_cast<float>(layout.m_bakeSettings.m_maxSubdivisionLevel) : 0.0f;
			const glm::vec4 color = glm::mix(
				glm::vec4(0.1f, 0.45f, 1.0f, 1.0f),
				glm::vec4(1.0f, 0.25f, 0.05f, 1.0f),
				level);
			Math::AABB bounds;
			bounds.m_min = brick.m_min;
			bounds.m_max = brick.m_max;
			debugContext->DrawAABB(bounds, color);
		}
		return;
	}

	constexpr size_t MaxDebugProbes = 4096u;
	const size_t stride = (std::max)(
		static_cast<size_t>(1u),
		(layout.m_probes.Num() + MaxDebugProbes - 1u) / MaxDebugProbes);
	const float markerSize = glm::clamp(
		layout.m_bakeSettings.m_minProbeSpacing * 0.08f,
		0.02f,
		0.25f);
	for (size_t probeIndex = 0u;
		probeIndex < layout.m_probes.Num();
		probeIndex += stride)
	{
		const GIProbe& probe = layout.m_probes[probeIndex];
		const bool bValid = (probe.m_flags & static_cast<uint32_t>(
			EGIProbeFlag::Valid)) != 0u;
		const bool bRelocated = (probe.m_flags & static_cast<uint32_t>(
			EGIProbeFlag::Relocated)) != 0u;
		glm::vec4 color = bValid ?
			glm::vec4(0.15f, 1.0f, 0.25f, 1.0f) :
			glm::vec4(1.0f, 0.1f, 0.05f, 1.0f);
		if (mode == RHI::ESceneViewRenderMode::GlobalIlluminationValidity)
		{
			color = glm::mix(
				glm::vec4(1.0f, 0.05f, 0.02f, 1.0f),
				glm::vec4(0.05f, 1.0f, 0.15f, 1.0f),
				glm::clamp(probe.m_validity, 0.0f, 1.0f));
		}

		if (mode == RHI::ESceneViewRenderMode::GlobalIlluminationVisibility)
		{
			for (uint32_t directionIndex = 0u;
				directionIndex < GIProbeVisibilityDirectionCount;
				++directionIndex)
			{
				const glm::vec2 moments = probe.m_visibility[directionIndex];
				const float length = glm::clamp(
					moments.x,
					markerSize,
					layout.m_bakeSettings.m_minProbeSpacing * 2.0f);
				const float variance = (std::max)(
					moments.y - moments.x * moments.x,
					0.0f);
				const float uncertainty = glm::clamp(
					variance / (length * length + 0.0001f),
					0.0f,
					1.0f);
				debugContext->DrawLine(
					probe.m_position,
					probe.m_position +
						GIProbeVisibilityDirections[directionIndex] * length,
					glm::mix(
						glm::vec4(0.05f, 0.9f, 1.0f, 1.0f),
						glm::vec4(1.0f, 0.2f, 0.05f, 1.0f),
						uncertainty));
			}
			continue;
		}

		debugContext->DrawLine(
			probe.m_position - glm::vec3(markerSize, 0.0f, 0.0f),
			probe.m_position + glm::vec3(markerSize, 0.0f, 0.0f),
			color);
		debugContext->DrawLine(
			probe.m_position - glm::vec3(0.0f, markerSize, 0.0f),
			probe.m_position + glm::vec3(0.0f, markerSize, 0.0f),
			color);
		debugContext->DrawLine(
			probe.m_position - glm::vec3(0.0f, 0.0f, markerSize),
			probe.m_position + glm::vec3(0.0f, 0.0f, markerSize),
			color);
		if (bRelocated)
		{
			debugContext->DrawArrow(
				probe.m_position - probe.m_relocationOffset,
				probe.m_position,
				glm::vec4(1.0f, 0.65f, 0.05f, 1.0f));
		}
	}
}

uint32_t GlobalIlluminationECS::CountPositiveWeights(
	const TMap<std::string, float>* overrides) const
{
	uint32_t count = 0u;
	for (const auto& entry : m_bindings)
	{
		float weight = entry.m_second->m_weight;
		const float* overrideWeight = nullptr;
		if (overrides && overrides->Find(entry.m_first, overrideWeight))
		{
			weight = *overrideWeight;
		}
		count += weight > 0.0f ? 1u : 0u;
	}
	return count;
}

void GlobalIlluminationECS::SetDiagnostic(std::string diagnostic)
{
	m_snapshotLock.Lock();
	m_diagnostic = std::move(diagnostic);
	m_snapshotLock.Unlock();
}

void GlobalIlluminationECS::ClearActiveSnapshot()
{
	m_snapshotLock.Lock();
	m_activeSnapshot.Clear();
	m_snapshotLock.Unlock();
}
