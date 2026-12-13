#pragma once

#include "ECS/LightingECS.h"

namespace Sailor::LightingECSInternal
{
	TSharedPtr<const TVector<LightingECS::LightShaderData>> AcquireLightsSnapshot(
		TVector<TSharedPtr<TVector<LightingECS::LightShaderData>>>& pool,
		const TVector<LightingECS::LightShaderData>& source);

	Math::Sphere LocalLightInfluence(const LightData& light, const glm::vec3& position, const glm::vec3& direction);

	void ResolveShadowCasterUpdatePolicy(const TVector<RHI::RHIVisibleShadowCaster>& casters,
		bool& outContainsDynamicCasters,
		bool& outContainsAnimatedCasters,
		bool& outContainsCameraLodCasters);

	size_t CalculateShadowLodCameraRevision(const CameraData& camera);

	RHI::RHISubmissionCompletionTokenPtr AcquireShadowPayloadToken(
		const RHI::RHISubmissionCompletionTokenPtr& cachedToken);

	float CalculateCsmShadowMapMemoryMb(const RHI::RHIRenderTargetPtr& shadowMap);
}
