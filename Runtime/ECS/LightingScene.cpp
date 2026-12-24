#include "ECS/LightingECS.h"
#include "ECS/LightingECSInternal.h"
#include "RHI/RenderTarget.h"
#include "ECS/TransformECS.h"
#include "Components/LightComponent.h"
#include "Components/SkyComponent.h"
#include "Engine/GameObject.h"
#include "GlobalIllumination/GISettings.h"
#include "Raytracing/SkyEnvironmentGenerator.h"
#include "RHI/DebugContext.h"
#include "RHI/SceneView.h"
#include "Settings/GraphicsSettings.h"

#include <algorithm>
#include <utility>

using namespace Sailor;
using namespace Sailor::Tasks;

namespace
{
	// A spot may illuminate the viewport even when its emitter is behind the camera.
	// Test the support of its radius-limited cone against each inward clip plane.
	bool OutsideSpotVolume(const glm::vec4& plane, const glm::vec3& origin,
		const glm::vec3& axis, float radius, float cosine, float sine)
	{
		const glm::vec3 normal(plane);
		const float distance = glm::dot(normal, origin) + plane.w;
		if (distance >= 0.f)
		{
			return false;
		}
		const float length = glm::length(normal);
		const float axial = glm::dot(normal, axis);
		const float support = axial >= length * cosine ? length :
			glm::max(0.f, axial * cosine + glm::length(normal - axial * axis) * sine);
		return distance + radius * support < -0.02f * length;
	}
}

void LightingECS::FillLightingData(RHI::RHISceneViewPtr& sceneView, uint32_t shadowSlot)
{
	SAILOR_PROFILE_FUNCTION();
	// This only prepares CPU commands and immutable bindings. Shadow image writes
	// execute in render-queue order; their cache ring need not acquire a GPU flight.
	const uint32_t flightSlot = shadowSlot;
	if (m_shadows.m_flights.Num() <= flightSlot)
	{
		m_shadows.m_flights.Resize(static_cast<size_t>(flightSlot) + 1u);
	}
	auto& flightResources = m_shadows.m_flights[flightSlot];
	m_shadows.m_writableLocalAtlases.reset();
	uint32_t numCsmSnapshots = 0u;
	const glm::ivec2 viewportExtent = App::GetMainWindow()->GetRenderArea();
	const auto renderExtent = App::GetActiveGraphicsSettings().GetRenderExtent({
		static_cast<uint32_t>((std::max)(viewportExtent.x, 1)),
		static_cast<uint32_t>((std::max)(viewportExtent.y, 1)) });
	const uint32_t cascadeCount = (std::clamp)(
		App::GetActiveGraphicsSettings().m_shadowCascadeCount, 1u, NumCascades);
	const size_t numCameras = sceneView->m_cameraTransforms.Num();
	sceneView->m_shadowMapsToUpdate.Resize(numCameras);
	sceneView->m_shadowTextureSamplers.Clear(false);
	sceneView->m_shadowMapsToBlit.Resize(numCameras);
	sceneView->m_shadowIndices.Resize(numCameras);
	sceneView->m_shadowAtlasTiles.Resize(numCameras);
	sceneView->m_shadowMatrices.Resize(numCameras);
	sceneView->m_rhiLightsDataPerCamera.Resize(numCameras);

	for (uint32_t pass = 0; pass < numCameras; pass++)
	{
		// Offscreen captures execute before the normal view. Its local shadows
		// remain independent so a deferred capture cannot suppress their writes.
		const uint32_t i = static_cast<uint32_t>((pass + sceneView->m_firstShadowCamera) % numCameras);
		auto& updateShadowMaps = sceneView->m_shadowMapsToUpdate[i];
		auto& shadowMapsToBlit = sceneView->m_shadowMapsToBlit[i];
		auto& shadowIndices = sceneView->m_shadowIndices[i];
		auto& shadowAtlasTiles = sceneView->m_shadowAtlasTiles[i];
		auto& shadowMatrices = sceneView->m_shadowMatrices[i];
		if (i < sceneView->m_snapshots.Num())
		{
			auto& previous = sceneView->m_snapshots[i];
			updateShadowMaps = std::move(previous.m_shadowMapsToUpdate);
			shadowMapsToBlit = std::move(previous.m_shadowMapsToBlit);
			shadowIndices = std::move(previous.m_shadowIndices);
			shadowAtlasTiles = std::move(previous.m_shadowAtlasTiles);
			shadowMatrices = std::move(previous.m_shadowMatrices);
		}
		updateShadowMaps.Clear(false);
		shadowMapsToBlit.Clear(false);
		shadowIndices.Resize(m_numLights);
		shadowAtlasTiles.Resize(NumCascades);
		shadowMatrices.Resize(NumCascades);
		for (auto& shadowIndex : shadowIndices)
		{
			shadowIndex = InvalidShadowMapIndex;
		}
		for (auto& atlasTile : shadowAtlasTiles)
		{
			atlasTile = 0u;
		}
		for (auto& matrix : shadowMatrices)
		{
			matrix = glm::mat4(1.0f);
		}

		const auto& camera = sceneView->m_cameras[i];
		const uint32_t viewportHeight = i < sceneView->m_cameraRenderExtents.Num() &&
			sceneView->m_cameraRenderExtents[i].y > 0 ?
			static_cast<uint32_t>(sceneView->m_cameraRenderExtents[i].y) : renderExtent.m_height;

		Math::Frustum frustum;
		frustum.ExtractFrustumPlanes(sceneView->m_cameraTransforms[i].Matrix(),
			camera.GetAspect(),
			camera.GetFov(),
			camera.GetZNear(),
			camera.GetZFar());

		// Sort all the lights per camera
		m_shadows.m_directionalLightsScratch.Clear(false);
		m_shadows.m_pointLightsScratch.Clear(false);
		m_shadows.m_spotLightsScratch.Clear(false);

		GetLightsInFrustum(frustum,
			sceneView->m_cameraTransforms[i],
			camera.AreLocalShadowsEnabled(),
			m_shadows.m_directionalLightsScratch,
			m_shadows.m_pointLightsScratch,
			m_shadows.m_spotLightsScratch);

		if (!m_shadows.m_spotLightsScratch.IsEmpty())
		{
			// Refine the sphere broad phase before allocating tiles or tracing casters.
			const auto rows = glm::transpose(camera.GetProjectionMatrix() *
				glm::inverse(sceneView->m_cameraTransforms[i].Matrix()));
			m_shadows.m_spotLightsScratch.RemoveAll([&](const auto& proxy)
			{
				const auto& light = m_components[proxy.m_index];
				const float angle = glm::radians(glm::abs(light.m_cutOff.y));
				if (!light.m_owner || angle >= glm::radians(90.f))
				{
					return false;
				}
				const auto& transform = static_cast<GameObject*>(light.m_owner.GetRawPtr())->GetTransformComponent();
				const glm::vec3 origin = transform.GetWorldPosition();
				const glm::vec3 axis = glm::normalize(transform.GetForwardVector());
				const float cosine = glm::cos(angle);
				const float sine = glm::sin(angle);
				for (const auto& plane : { rows[3] + rows[0], rows[3] - rows[0],
					rows[3] + rows[1], rows[3] - rows[1], rows[2], rows[3] - rows[2] })
				{
					if (OutsideSpotVolume(plane, origin, axis, light.m_radius, cosine, sine))
					{
						return true;
					}
				}
				return false;
			});
		}

		// Capture views are processed first, but the normal camera's cache slot
		// must stay put when cameras for reflection probes come and go.
		const uint32_t cameraCsmSnapshotStart = i * cascadeCount;
		uint32_t snapshotIndex = cameraCsmSnapshotStart;
		if (!m_shadows.m_directionalLightsScratch.IsEmpty())
		{
			PrepareCSMPasses(sceneView,
				sceneView->m_cameraTransforms[i],
				camera,
				m_shadows.m_directionalLightsScratch[0],
				flightSlot,
				flightResources,
				snapshotIndex,
				updateShadowMaps);
			numCsmSnapshots = (std::max)(numCsmSnapshots, snapshotIndex);
		}
		for (uint32_t cascadeIndex = 0u;
			cascadeIndex < snapshotIndex - cameraCsmSnapshotStart &&
				cameraCsmSnapshotStart + cascadeIndex < flightResources.m_csmSnapshots.Num();
			++cascadeIndex)
		{
			shadowMatrices[cascadeIndex] =
				flightResources.m_csmSnapshots[cameraCsmSnapshotStart + cascadeIndex].m_lightMatrix;
		}
		const bool hasLocalShadows = !m_shadows.m_spotLightsScratch.IsEmpty() || !m_shadows.m_pointLightsScratch.IsEmpty();
		if (hasLocalShadows)
		{
			PrepareLocalShadowPasses(sceneView,
				m_shadows.m_spotLightsScratch,
				m_shadows.m_pointLightsScratch,
				sceneView->m_cameraTransforms[i],
				camera,
				viewportHeight,
				flightSlot,
				flightResources,
				shadowIndices,
				shadowAtlasTiles,
				updateShadowMaps,
				i >= sceneView->m_firstShadowCamera);
		}
		if (m_shadows.m_bBindingsDirty)
		{
			PublishShadowMapBindings();
		}
		sceneView->m_rhiLightsDataPerCamera[i] = m_shadows.m_bindings;
		if (!hasLocalShadows)
		{
			continue;
		}
		for (const auto& allocation : m_shadows.m_localAllocations)
		{
			if (allocation.m_componentIndex == InvalidShadowMapIndex ||
				allocation.m_componentIndex >= shadowIndices.Num() ||
				shadowIndices[allocation.m_componentIndex] == InvalidShadowMapIndex)
			{
				continue;
			}
			if (flightResources.m_localShadowSnapshots.Num() <= allocation.m_componentIndex)
			{
				continue;
			}
			const auto& flightSnapshots = flightResources.m_localShadowSnapshots[allocation.m_componentIndex];
			const uint32_t numFaces =
				static_cast<uint32_t>((std::min)(allocation.m_slots.Num(), flightSnapshots.Num()));
			for (uint32_t face = 0u; face < numFaces; ++face)
			{
				const uint32_t slot = allocation.m_slots[face];
				if (shadowMatrices.Num() <= slot)
				{
					const size_t previousSize = shadowMatrices.Num();
					shadowMatrices.Resize(static_cast<size_t>(slot) + 1u);
					for (size_t matrixIndex = previousSize; matrixIndex < shadowMatrices.Num(); ++matrixIndex)
					{
						shadowMatrices[matrixIndex] = glm::mat4(1.0f);
					}
				}
				shadowMatrices[slot] = flightSnapshots[face].m_lightMatrix;
			}
		}
	}

	if (flightResources.m_csmSnapshots.Num() > numCsmSnapshots)
	{
		flightResources.m_csmSnapshots.Resize(numCsmSnapshots);
	}
	// Captures add temporary cameras. Their submitted snapshots retain the maps;
	// the reusable flight cache returns to the ordinary camera count on its next use.
	for (size_t index = numCsmSnapshots; index < flightResources.m_csmShadowMaps.Num(); ++index)
	{
		const auto map = flightResources.m_csmShadowMaps[index];
		const auto& overlay = flightResources.m_csmOverlayTargets[index];
		const float memoryMb = LightingECSInternal::CalculateShadowMapMemoryMb(map) +
			LightingECSInternal::CalculateShadowMapMemoryMb(overlay.m_cachedDepth) +
			LightingECSInternal::CalculateShadowMapMemoryMb(overlay.m_composite);
		m_shadows.m_csmMapsMb = (std::max)(0.0f, m_shadows.m_csmMapsMb - memoryMb);
		m_shadows.m_mapsMb = (std::max)(0.0f, m_shadows.m_mapsMb - memoryMb);
		for (size_t cascade = 0u; cascade < m_shadows.m_csmMaps.Num(); ++cascade)
		{
			if ((map && m_shadows.m_csmMaps[cascade] == map) ||
				(overlay.m_composite && m_shadows.m_csmMaps[cascade] == overlay.m_composite))
			{
				m_shadows.m_csmMaps[cascade].Clear();
				m_shadows.m_textures[cascade] = m_shadows.m_defaultMap;
				m_shadows.m_bBindingsDirty = true;
			}
		}
	}
	if (flightResources.m_csmShadowMaps.Num() > numCsmSnapshots)
	{
		flightResources.m_csmShadowMaps.Resize(numCsmSnapshots);
		flightResources.m_csmOverlayTargets.Resize(numCsmSnapshots);
	}

	ReleaseUnusedLocalShadowAllocations(GetWorld()->GetCurrentFrame());
	ReleaseUnusedLocalShadowAtlases();
	if (m_shadows.m_bBindingsDirty)
	{
		PublishShadowMapBindings();
	}

	sceneView->m_totalNumLights = m_numLights;
	sceneView->m_rhiLightsData = m_shadows.m_bindings;
	sceneView->m_cpuLightsData = m_publishedLightsData;
	sceneView->m_lightingRevision = m_lightingRevision;
}

void LightingECS::GetLightProxies(TVector<Raytracing::LightProxy>& outLights) const
{
	CollectLightProxies(outLights, false);
}

void LightingECS::GetGlobalIlluminationBakeLightProxies(TVector<Raytracing::LightProxy>& outLights,
	const LightData* excludedLight) const
{
	CollectLightProxies(outLights, true, excludedLight);
}

void LightingECS::CollectLightProxies(TVector<Raytracing::LightProxy>& outLights,
	bool bGlobalIlluminationBakeContributorsOnly, const LightData* excludedLight) const
{
	outLights.Clear();
	const size_t numGpuLightSlots = GetGpuLightSlotsCount(m_components.Num());
	outLights.Reserve(numGpuLightSlots);
	TObjectPtr<SkyComponent> sky;
	const LightData* skyLight = nullptr;
	if (bGlobalIlluminationBakeContributorsOnly)
	{
		sky = GetSky();
		if (sky && sky->GetDirectionalLight())
		{
			skyLight = &sky->GetDirectionalLight()->GetData();
		}
	}

	for (size_t index = 0; index < numGpuLightSlots; ++index)
	{
		const auto& light = m_components[index];
		if (!light.m_bIsActive || &light == excludedLight)
		{
			continue;
		}
		const bool bContributes = bGlobalIlluminationBakeContributorsOnly
									  ? ContributesToBakedGlobalIllumination(light.m_globalIlluminationMode)
									  : ContributesToRealtimeLighting(light.m_globalIlluminationMode);
		if (!bContributes)
		{
			continue;
		}

		GameObject* pOwner = light.m_owner ? static_cast<GameObject*>(light.m_owner.GetRawPtr()) : nullptr;
		if (!pOwner)
		{
			continue;
		}
		if (bGlobalIlluminationBakeContributorsOnly && !IsGlobalIlluminationBakeContributor(pOwner->GetMobilityType()))
		{
			continue;
		}

		const auto& transform = pOwner->GetTransformComponent();

		Raytracing::LightProxy lightProxy{};
		lightProxy.m_type = light.m_type;
		lightProxy.m_worldPosition = transform.GetWorldPosition();
		lightProxy.m_direction = glm::normalize(transform.GetForwardVector());
		lightProxy.m_intensity = light.m_intensity;
		if (&light == skyLight)
		{
			// Capture the sun and sky from the same authored state, even before
			// SkyComponent and TransformECS have applied this tick's light pose.
			const auto& parameters = sky->GetSkyParameters();
			lightProxy.m_direction = glm::vec3(parameters.m_lightDirection);
			lightProxy.m_worldPosition = -lightProxy.m_direction * 9000.0f;
			lightProxy.m_intensity = Raytracing::CalculateDirectSunIlluminance(parameters);
		}
		if (!glm::any(glm::greaterThan(lightProxy.m_intensity, glm::vec3(0.0f))))
		{
			continue;
		}
		lightProxy.m_indirectLightingIntensity = light.m_indirectLightingIntensity;
		lightProxy.m_bounds = glm::vec3(light.m_radius);
		lightProxy.m_cutOff = vec2(glm::cos(glm::radians(light.m_cutOff.x)), glm::cos(glm::radians(light.m_cutOff.y)));
		lightProxy.m_bCastShadows = light.m_shadowType != RHI::EShadowType::None;

		outLights.Add(lightProxy);
	}
}
