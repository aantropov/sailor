#include "ECS/LightingECS.h"
#if defined(SAILOR_IOS)
#include "Platform/iOS/PlayerProfile.h"
#endif
#include "RHI/RenderQueue.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "ECS/LightingECSInternal.h"
#include "FrameGraph/ShadowPrepassNode.h"
#include "RHI/DebugContext.h"
#include "RHI/Material.h"
#include "RHI/RenderTarget.h"
#include "RHI/SceneView.h"
#include "Settings/GraphicsSettings.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <utility>

using namespace Sailor;
using namespace Sailor::LightingECSInternal;
using namespace Sailor::Tasks;

namespace
{
	void AppendShadowSamplers(const TVector<RHI::RHIVisibleShadowCaster>& casters, TVector<uint32_t>& samplers)
	{
		for (const auto& caster : casters)
		{
			if (const auto* shadow = caster.GetSource())
			{
				for (const auto& mesh : shadow->m_meshes)
				{
					if (mesh.m_customDepthShader)
					{
						samplers.AddRange(mesh.m_materialTextureSamplers);
					}
					else if (mesh.m_baseColorSampler)
					{
						samplers.Add(mesh.m_baseColorSampler);
					}
				}
			}
			for (const auto& group : caster.m_resource->m_proxy.m_instancedGroups)
			{
				if (!group.m_bCastShadows)
				{
					continue;
				}
				for (size_t i = 0; i < group.m_materials.Num(); ++i)
				{
					if (group.m_materials[i] && group.m_materials[i]->GetRenderState().IsRequiredCustomDepthShader() &&
						i < group.m_materialTextureSamplers.Num())
					{
						samplers.AddRange(group.m_materialTextureSamplers[i]);
					}
					else if (i < group.m_renderQueueTags.Num() && group.m_renderQueueTags[i] == RHI::RenderQueue::Masked &&
						i < group.m_baseColorSamplers.Num() && group.m_baseColorSamplers[i])
					{
						samplers.Add(group.m_baseColorSamplers[i]);
					}
				}
			}
		}
	}
}

void CSMLightState::CaptureTextureSamplers(const TVector<RHI::RHIVisibleShadowCaster>& casters)
{
	m_textureSamplers.Clear(false);
	const auto* textures = App::GetSubmodule<TextureImporter>();
	if (textures && textures->IsStreamingEnabled())
	{
		AppendShadowSamplers(casters, m_textureSamplers);
		if (!m_textureSamplers.IsEmpty())
		{
			RHI::NormalizeTextureSamplers(m_textureSamplers);
		}
	}
}

bool CSMLightState::CanReuse(uint32_t componentIndex,
	RHI::EShadowType shadowType,
	const glm::mat4& lightMatrix,
	size_t lodCameraRevision,
	uint64_t sceneRevision,
	const TSharedPtr<const TVector<RHI::RHISceneVersionPtr>>& sceneVersions,
	const Math::Frustum& shadowFrustum,
	const RHI::RHISubmissionCompletionTokenPtr& currentSubmissionToken,
	uint64_t animationRevision,
	bool bCachedCastersOnly, TVector<const RHI::RHISceneInstanceRecord*>* additions) const
{
	if (m_componentIndex != componentIndex || m_shadowType != shadowType ||
		!Math::AreExactlyEqual(m_lightMatrix, lightMatrix) || !m_submissionToken ||
		(!m_submissionToken->IsSuccessful() &&
			(!m_submissionToken->IsPending() || m_submissionToken != currentSubmissionToken)) ||
		!m_payloadCompletionToken ||
		(!m_payloadCompletionToken->IsSuccessful() &&
			(!m_payloadCompletionToken->IsPending() || m_submissionToken != currentSubmissionToken)))
	{
		return false;
	}
	if (m_bContainsDynamicCasters && m_submissionToken != currentSubmissionToken)
	{
		return false;
	}
	if (m_bContainsCameraLodCasters && m_lodCameraRevision != lodCameraRevision)
	{
		return false;
	}
	if (m_bContainsAnimatedCasters && m_animationRevision != animationRevision)
	{
		return false;
	}
	if (!bCachedCastersOnly && m_sceneRevision == sceneRevision)
	{
		return true;
	}
	if (!m_casterSceneVersions || !sceneVersions || m_casterSceneVersions->Num() != sceneVersions->Num())
	{
		return false;
	}
	if (m_casterSceneVersions == sceneVersions)
	{
		return true;
	}

	for (size_t index = 0u; index < sceneVersions->Num(); ++index)
	{
		const auto& previous = (*m_casterSceneVersions)[index];
		const auto& current = (*sceneVersions)[index];
		if (previous == current)
		{
			continue;
		}
		if (!previous || !current || current->RequiresShadowRedraw(*previous, shadowFrustum, bCachedCastersOnly, additions))
		{
			return false;
		}
	}

	return true;
}

bool CSMLightState::HasMatchingShadowLods(
	const TVector<RHI::RHIVisibleShadowCaster>& casters,
	const glm::mat4& view,
	const glm::mat4& projection,
	const glm::vec3& position) const
{
	for (const auto& caster : casters)
	{
		const auto& resource = *caster.m_resource;
		if (!resource.m_bShadowDependsOnCamera)
		{
			continue;
		}
		if (resource.m_bShadowNeedsExactCamera || !resource.m_proxy.m_instancedGroups.IsEmpty())
		{
			return false;
		}

		const auto& policy = resource.m_proxy.m_lodPolicy;
		if (policy.m_maxLod == 0u || policy.m_minLod == policy.m_maxLod)
		{
			continue;
		}
		const auto& bounds = caster.GetWorldBounds();
		const auto previous = policy.Measure(bounds, m_lodPosition, m_lodView, m_lodProjection);
		const auto current = policy.Measure(bounds, position, view, projection);

		for (const auto& mesh : caster.GetSource()->m_meshes)
		{
			const uint32_t count = mesh.m_mesh ? mesh.m_mesh->GetNumLods() : 0u;
			if (count > 1u && policy.Resolve(previous, count) != policy.Resolve(current, count))
			{
				return false;
			}
		}
	}
	return true;
}

void LightingECS::PrepareCSMPasses(const RHI::RHISceneViewPtr& sceneView,
	const Math::Transform& cameraTransform,
	const CameraData& cameraData,
	const RHI::RHILightProxy& directionalLight,
	uint32_t flightSlot,
	LightingShadowFlightResources& flightResources,
	uint32_t& snapshotIndex,
	TVector<RHI::RHIUpdateShadowMapCommand>& outUpdateShadowMaps)
{
	SAILOR_PROFILE_FUNCTION();

	const auto casterSceneVersions = sceneView->GetRetainedSceneVersions();
	const size_t lodCameraRevision = CalculateShadowLodCameraRevision(cameraData);
	const auto submissionToken = sceneView->GetOrCreateSubmissionCompletionToken();
	const auto& graphicsProfile = App::GetActiveGraphicsSettings();
	auto& driver = RHI::Renderer::GetDriver();

	const uint32_t numCascades = std::clamp(graphicsProfile.m_shadowCascadeCount, 1u, NumCascades);
	const uint32_t cameraIndex = snapshotIndex / numCascades;
	const bool bPersistentView = sceneView->m_firstShadowCamera == 0u || cameraIndex < sceneView->m_firstShadowCamera;
	// Each reflection probe adds six temporary cameras. Snap and allocate their
	// cascades at the capture resolution, independently of the main view.
	uint32_t resolutionLimit = UINT32_MAX;
	if (!bPersistentView && cameraIndex < sceneView->m_cameraRenderExtents.Num())
	{
		const auto extent = sceneView->m_cameraRenderExtents[cameraIndex];
		resolutionLimit = static_cast<uint32_t>((std::max)({ 32, extent.x, extent.y }));
	}
	auto& snapshots = flightResources.m_csmSnapshots;
	std::array<glm::mat4, NumCascades> retainedProjections;
	retainedProjections.fill(glm::mat4(0.0f));
	size_t cascadeSettingsRevision = 0u;
	HashCombine(cascadeSettingsRevision, numCascades, graphicsProfile.m_shadowDistance,
		graphicsProfile.m_distantShadowDistance, cameraData.GetAspect(), cameraData.GetFov(),
		cameraData.GetZNear(), cameraData.GetZFar());
	for (uint32_t cascade = 0u; cascade < numCascades; ++cascade)
	{
		HashCombine(cascadeSettingsRevision, graphicsProfile.GetShadowCascadeResolution(cascade, resolutionLimit));
	}
	if (bPersistentView)
	{
		// Follow one projection history across the submission ring. Only the
		// matrices cross slots, never the writable attachments or completion tokens.
		const size_t previousSlot = flightSlot ? flightSlot - 1u : m_shadows.m_flights.Num() - 1u;
		const auto& history = m_shadows.m_flights[previousSlot].m_csmSnapshots;
		for (uint32_t cascade = 0u; cascade < numCascades && snapshotIndex + cascade < history.Num(); ++cascade)
		{
			const auto& previous = history[snapshotIndex + cascade];
			if (previous.m_shadowMap && previous.m_componentIndex == directionalLight.m_index &&
				previous.m_cascadeSettingsRevision == cascadeSettingsRevision &&
				Math::AreExactlyEqual(previous.m_cascadeLightView, directionalLight.m_lightMatrix))
			{
				retainedProjections[cascade] = previous.m_cascadeProjection;
			}
		}
	}

	Math::AABB worldCasterBounds;
	for (const auto& version : sceneView->m_sceneVersions)
	{
		if (version && version->m_staticShadowCasterBounds.IsValid())
		{
			worldCasterBounds.Extend(version->m_staticShadowCasterBounds);
		}
	}
	ShadowPrepassNode::CalculateLightProjectionForCascades(directionalLight.m_lightMatrix,
		cameraTransform.Matrix(), cameraData.GetAspect(), cameraData.GetFov(),
		cameraData.GetZNear(), cameraData.GetZFar(), m_shadows.m_cascadeProjectionScratch,
		m_shadows.m_cascadeReceiverScratch, worldCasterBounds, retainedProjections, resolutionLimit);

	const auto& projections = m_shadows.m_cascadeProjectionScratch;
#if defined(SAILOR_WEBGPU)
	// Packaged material variants are immutable. Texture residency has no bearing on shadow visibility.
	size_t resourceRevision = 0u;
#else
	size_t resourceRevision = Material::GetGlobalContentRevision();
#endif
	const auto* textures = App::GetSubmodule<TextureImporter>();
	if (bPersistentView)
	{
		HashCombine(resourceRevision, graphicsProfile.m_shadowBias, graphicsProfile.m_lodBias);
	}
	const size_t endSnapshot = snapshotIndex + numCascades;
	auto& cachedMaps = flightResources.m_csmShadowMaps;
	auto& overlayTargets = flightResources.m_csmOverlayTargets;
	if (snapshots.Num() < endSnapshot)
	{
		snapshots.Resize(endSnapshot);
		cachedMaps.Resize(endSnapshot);
		overlayTargets.Resize(endSnapshot);
	}
	outUpdateShadowMaps.Reserve(outUpdateShadowMaps.Num() + numCascades * (bPersistentView ? 2u : 1u));

	const auto bindOutput = [&](uint32_t cascadeIndex, const RHI::RHIRenderTargetPtr& output)
	{
		if (m_shadows.m_csmMaps[cascadeIndex] != output)
		{
			m_shadows.m_csmMaps[cascadeIndex] = output;
			m_shadows.m_textures[cascadeIndex] = output ? output : m_shadows.m_defaultMap;
			m_shadows.m_bBindingsDirty = true;
		}
	};
	const auto releaseTarget = [&](RHI::RHIRenderTargetPtr& target)
	{
		const float mb = CalculateShadowMapMemoryMb(target);
		m_shadows.m_csmMapsMb = (std::max)(0.0f, m_shadows.m_csmMapsMb - mb);
		m_shadows.m_mapsMb = (std::max)(0.0f, m_shadows.m_mapsMb - mb);
		target.Clear();
	};

	for (uint32_t k = 0u; k < numCascades; ++k, ++snapshotIndex)
	{
		const glm::mat4 lightMatrix = projections[k] * directionalLight.m_lightMatrix;
		const Math::Frustum frustum(lightMatrix);
		const auto shadowType = k == 0u ? directionalLight.m_shadowType : RHI::EShadowType::PCF;
		const bool bEvsm = shadowType == RHI::EShadowType::EVSM;
		const auto format = GetCsmShadowMapFormat(shadowType);
		const glm::ivec2 extent(graphicsProfile.GetShadowCascadeResolution(k, resolutionLimit));
		auto& snapshot = snapshots[snapshotIndex];
		auto& cacheColor = cachedMaps[snapshotIndex];
		auto& overlay = overlayTargets[snapshotIndex];

		const auto colorUsage = RHI::ETextureUsageBit::ColorAttachment_Bit |
			RHI::ETextureUsageBit::TextureTransferSrc_Bit | RHI::ETextureUsageBit::TextureTransferDst_Bit |
			RHI::ETextureUsageBit::Sampled_Bit;
		const auto depthUsage = RHI::ETextureUsageBit::DepthStencilAttachment_Bit |
			RHI::ETextureUsageBit::TextureTransferSrc_Bit;
		const auto ensureTarget = [&](RHI::RHIRenderTargetPtr& target, RHI::EFormat targetFormat,
			RHI::ETextureUsageFlags usage, RHI::ETextureFiltration filtration, const char* name)
		{
			if (target && (target->GetFormat() != targetFormat || target->GetExtent() != extent))
			{
				releaseTarget(target);
			}
			if (!target)
			{
				target = driver->CreateRenderTarget(extent, 1, targetFormat, filtration,
					RHI::ETextureClamping::Clamp, usage);
				if (target)
				{
					char debugName[112];
					sprintf_s(debugName, sizeof(debugName), "CSM %s Flight %u Snapshot %u Cascade %u",
						name, flightSlot, snapshotIndex, k);
					driver->SetDebugName(target, debugName);
					const float mb = CalculateShadowMapMemoryMb(target);
					m_shadows.m_csmMapsMb += mb;
					m_shadows.m_mapsMb += mb;
				}
			}
			return target.IsValid();
		};
		const auto filtration = bEvsm ? RHI::ETextureFiltration::Linear : RHI::ETextureFiltration::Nearest;
		if (!ensureTarget(cacheColor, format, colorUsage, filtration, "cached color"))
		{
			snapshot = {};
			snapshot.m_lightMatrix = lightMatrix;
			bindOutput(k, {});
			continue;
		}

		// Populate the static layer as soon as a persistent view needs a new
		// projection. Moving casters are drawn only over that completed layer.
		RHI::RHIUpdateShadowMapCommand composite;
		if (bPersistentView)
		{
			sceneView->TraceShadowCasters(frustum, composite.m_meshList, RHI::EShadowCasterLayer::Overlay);
			if (!bEvsm && !composite.m_meshList.IsEmpty())
			{
				// Only the overlay follows the current camera slice. Keep the entire static map
				// for later camera motion and allow three texels for filtered PCF samples.
				const auto& receiver = m_shadows.m_cascadeReceiverScratch[k];
				const glm::mat4 lightToWorld = glm::inverse(lightMatrix);
				const glm::vec3 padding = glm::abs(glm::vec3(lightToWorld[0])) * (6.0f / extent.x) +
					glm::abs(glm::vec3(lightToWorld[1])) * (6.0f / extent.y);
				composite.m_meshList.RemoveAll([&](const auto& caster)
					{
						auto bounds = caster.GetWorldBounds();
						if (!bounds.IsValid())
						{
							return false;
						}
						bounds.m_min -= padding;
						bounds.m_max += padding;
						return !receiver.OverlapsSweptAABB(bounds, -glm::vec3(lightToWorld[2]));
					});
			}
		}
		const bool bHasOverlay = !composite.m_meshList.IsEmpty();
		// A stencil aspect would add a second transfer to every overlay.
		const auto depthFormat = driver->GetDepthOnlyFormat();
		const bool bSplit = bHasOverlay && depthFormat != RHI::EFormat::UNDEFINED &&
			ensureTarget(overlay.m_cachedDepth, depthFormat, depthUsage,
				RHI::ETextureFiltration::Nearest, "cached depth") &&
			ensureTarget(overlay.m_composite, format, colorUsage, filtration, "resolved color");
		if (!bHasOverlay && overlay.m_composite &&
			(overlay.m_composite->GetFormat() != format || overlay.m_composite->GetExtent() != extent))
		{
			releaseTarget(overlay.m_composite);
			releaseTarget(overlay.m_cachedDepth);
		}

		const auto initPass = [&](RHI::RHIUpdateShadowMapCommand& pass)
		{
			pass.m_lightMatrix = lightMatrix;
			pass.m_lighMatrixIndex = k;
			pass.m_shadowType = shadowType;
			pass.m_blurRadius = ShadowCascadeBlur[k];
		};
		const bool bDrawAllCasters = !bPersistentView || (bHasOverlay && !bSplit);
		// An unfiltered PCF base can be sampled directly when the overlay empties.
		// Keep its depth so returning casters can reuse the same static raster.
		const bool bKeepCachedDepth = bPersistentView && !bHasOverlay && !bEvsm &&
			snapshot.m_cachedDepthAttachment == overlay.m_cachedDepth;
		const auto cachedDepth = bSplit || bKeepCachedDepth ?
			overlay.m_cachedDepth : RHI::RHIRenderTargetPtr{};
		const bool bLodCameraChanged = snapshot.m_bContainsCameraLodCasters &&
			snapshot.m_lodCameraRevision != lodCameraRevision;
		TVector<const RHI::RHISceneInstanceRecord*> additions;
		const bool bCanAppend = !bDrawAllCasters && !bEvsm && cachedDepth &&
			snapshot.m_submissionToken && snapshot.m_submissionToken->IsSuccessful() &&
			snapshot.m_payloadCompletionToken && snapshot.m_payloadCompletionToken->IsSuccessful();
		bool bReuse = !bDrawAllCasters && snapshot.m_shadowMap == cacheColor &&
			snapshot.m_cachedDepthAttachment == cachedDepth && snapshot.m_resourceRevision == resourceRevision &&
			(!bLodCameraChanged || !snapshot.m_bRequiresExactLodCamera) &&
			snapshot.CanReuse(directionalLight.m_index, shadowType, lightMatrix, snapshot.m_lodCameraRevision,
				sceneView->m_shadowCastersRevision, casterSceneVersions, frustum, submissionToken,
				sceneView->m_animationRevision, true, bCanAppend ? &additions : nullptr);
		const bool bOuterCascade = k > 0u && k + 2u >= numCascades &&
			graphicsProfile.m_distantShadowDistance > graphicsProfile.m_shadowDistance;
		const auto& lodView = cameraData.GetViewMatrix();
		const auto& lodProjection = cameraData.GetProjectionMatrix();
		const glm::vec3 lodPosition(cameraTransform.m_position);
		bool bRetainLodAnchor = false;
		if (bOuterCascade && bReuse && bLodCameraChanged &&
			Math::AreExactlyEqual(snapshot.m_lodProjection, lodProjection))
		{
			// A retained distant projection can keep its static silhouette
			// across small camera changes near an authored LOD threshold.
			const auto& projection = projections[k];
			const glm::vec2 worldTexelSize = 2.0f /
				(glm::vec2(projection[0][0], projection[1][1]) * glm::vec2(extent));
			const float maxOffset = glm::clamp(8.0f * glm::max(worldTexelSize.x, worldTexelSize.y), 0.25f, 8.0f);
			const glm::vec3 currentDirection(lodView[0].z, lodView[1].z, lodView[2].z);
			const auto& anchorView = snapshot.m_lodView;
			const glm::vec3 anchorDirection(anchorView[0].z, anchorView[1].z, anchorView[2].z);
			const glm::vec3 offset = lodPosition - snapshot.m_lodPosition;
			bRetainLodAnchor = glm::dot(offset, offset) <= maxOffset * maxOffset &&
				glm::dot(currentDirection, anchorDirection) >= std::cos(glm::radians(4.0f));
		}
		RHI::RHIUpdateShadowMapCommand cachedPass;
		const bool bCompareLods = bReuse && bLodCameraChanged && !bRetainLodAnchor;
		if (bCompareLods)
		{
			// Keep the static raster while camera movement selects the same geometry.
			sceneView->TraceShadowCasters(frustum, cachedPass.m_meshList, RHI::EShadowCasterLayer::Cached);
			bReuse = snapshot.HasMatchingShadowLods(cachedPass.m_meshList, lodView, lodProjection, lodPosition);
		}
		if (bReuse && additions.IsEmpty())
		{
#if defined(SAILOR_IOS)
			if (IOS::PlayerProfile::Enabled())
			{
				IOS::PlayerProfile::shadowReuse.fetch_add(1, std::memory_order_relaxed);
			}
#endif
			snapshot.m_sceneRevision = sceneView->m_shadowCastersRevision;
			snapshot.m_casterSceneVersions = casterSceneVersions;
		}
		else
		{
			initPass(cachedPass);
			if (!bCompareLods)
			{
				sceneView->TraceShadowCasters(frustum, cachedPass.m_meshList,
					bDrawAllCasters ? RHI::EShadowCasterLayer::All : RHI::EShadowCasterLayer::Cached);
			}
			cachedPass.m_shadowMap = cacheColor;
			cachedPass.m_cachedDepthAttachment = cachedDepth;
			cachedPass.m_bUnfiltered = bSplit;
			cachedPass.m_payloadCompletionToken = AcquireShadowPayloadToken(snapshot.m_payloadCompletionToken);

			snapshot.m_componentIndex = directionalLight.m_index;
			snapshot.m_shadowType = shadowType;
			snapshot.m_lightMatrix = lightMatrix;
			snapshot.m_cascadeProjection = projections[k];
			snapshot.m_cascadeLightView = directionalLight.m_lightMatrix;
			snapshot.m_cascadeSettingsRevision = cascadeSettingsRevision;
			snapshot.m_sceneRevision = sceneView->m_shadowCastersRevision;
			snapshot.m_animationRevision = sceneView->m_animationRevision;
			snapshot.m_resourceRevision = resourceRevision;
			snapshot.CaptureTextureSamplers(cachedPass.m_meshList);
			snapshot.m_casterSceneVersions = casterSceneVersions;
			snapshot.m_cachedDepthAttachment = cachedDepth;
			snapshot.m_bContainsDynamicCasters = bDrawAllCasters &&
				std::any_of(cachedPass.m_meshList.begin(), cachedPass.m_meshList.end(),
					[](const auto& caster) { return caster.m_record->UsesShadowOverlay(); });
			snapshot.m_bContainsCameraLodCasters = false;
			snapshot.m_bRequiresExactLodCamera = false;
			for (const auto& caster : cachedPass.m_meshList)
			{
				const auto& resource = *caster.m_resource;
				if (resource.m_bShadowDependsOnCamera)
				{
					snapshot.m_bContainsCameraLodCasters = true;
					if (resource.m_bShadowNeedsExactCamera || !resource.m_proxy.m_instancedGroups.IsEmpty())
					{
						snapshot.m_bRequiresExactLodCamera = true;
						break;
					}
				}
			}
			snapshot.m_shadowMap = cacheColor;
			snapshot.m_submissionToken = submissionToken;
			snapshot.m_payloadCompletionToken = cachedPass.m_payloadCompletionToken;
			// Keep metadata for the entire base, but depth-test only streamed additions
			// against the previous unfiltered PCF depth and colour attachments.
			if (bReuse && !snapshot.m_bRequiresExactLodCamera)
			{
				const std::less<const RHI::RHISceneInstanceRecord*> less;
				std::sort(additions.begin(), additions.end(), less);
				TVector<RHI::RHIVisibleShadowCaster> streamed;
				streamed.Reserve(additions.Num());
				for (const auto& caster : cachedPass.m_meshList)
				{
					if (std::binary_search(additions.begin(), additions.end(), caster.m_record, less))
					{
						streamed.Add(caster);
					}
				}
				// A retained anchor must describe every silhouette, including new ones.
				if (!bRetainLodAnchor || snapshot.HasMatchingShadowLods(streamed, lodView, lodProjection, lodPosition))
				{
					cachedPass.m_meshList = std::move(streamed);
					cachedPass.m_bAppendCasters = true;
				}
				else
				{
					bRetainLodAnchor = false;
				}
			}
			else
			{
				bRetainLodAnchor = false;
			}
			outUpdateShadowMaps.Add(std::move(cachedPass));
		}
		sceneView->m_shadowTextureSamplers.AddRange(snapshot.m_textureSamplers);
		if (!bRetainLodAnchor)
		{
			snapshot.m_lodCameraRevision = lodCameraRevision;
			if (snapshot.m_bContainsCameraLodCasters && !snapshot.m_bRequiresExactLodCamera)
			{
				snapshot.m_lodView = lodView;
				snapshot.m_lodProjection = lodProjection;
				snapshot.m_lodPosition = lodPosition;
			}
		}

		if (bSplit)
		{
			if (textures && textures->IsStreamingEnabled())
			{
				AppendShadowSamplers(composite.m_meshList, sceneView->m_shadowTextureSamplers);
			}
			initPass(composite);
			composite.m_shadowMap = overlay.m_composite;
#if !defined(SAILOR_WEBGPU)
			// Only receivers in this camera slice sample the overlay. Keep the
			// full viewport and allow three extra texels for the PCF footprint.
			if (!bEvsm)
			{
				glm::vec2 lo(extent), hi(0.0f);
				for (const auto& corner : m_shadows.m_cascadeReceiverScratch[k].GetCorners())
				{
					const auto clip = lightMatrix * glm::vec4(corner, 1.0f);
					const auto pixel = (glm::vec2(clip.x, -clip.y) * 0.5f + 0.5f) * glm::vec2(extent);
					lo = glm::min(lo, pixel);
					hi = glm::max(hi, pixel);
				}
				const auto start = glm::clamp(glm::ivec2(glm::floor(lo)) - 3, glm::ivec2(0), extent);
				const auto end = glm::clamp(glm::ivec2(glm::ceil(hi)) + 3, glm::ivec2(0), extent);
				if (glm::all(glm::greaterThan(end, start)))
				{
					composite.m_renderArea = glm::ivec4(start, end - start);
				}
			}
#endif
			composite.m_shadowBaseColor = cacheColor;
			composite.m_shadowBaseDepth = overlay.m_cachedDepth;
			composite.m_shadowBasePayload = snapshot.m_payloadCompletionToken;
			bindOutput(k, composite.m_shadowMap);
			outUpdateShadowMaps.Add(std::move(composite));
		}
		else
		{
			bindOutput(k, cacheColor);
		}
	}
}
