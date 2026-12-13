#include "Components/SkyComponent.h"
#include "Components/LightComponent.h"
#include "Engine/GameObject.h"
#include "ECS/TransformECS.h"
#include "ECS/LightingECS.h"
#include "Math/Math.h"
#include "Raytracing/SkyEnvironmentGenerator.h"
#include <glm/gtx/quaternion.hpp>
#include <cmath>

using namespace Sailor;

namespace
{
	glm::mat4 CalculateWorldMatrix(GameObjectPtr gameObject)
	{
		if (!gameObject)
		{
			return glm::mat4(1.0f);
		}

		const glm::mat4 localMatrix =
			gameObject->GetTransformComponent().GetTransform().Matrix();
		const GameObjectPtr& parent = gameObject->GetParent();
		return parent
			? CalculateWorldMatrix(parent) * localMatrix
			: localMatrix;
	}

}

SkyComponent::SkyComponent()
{
	UpdateLightDirection();
	m_skyParams.m_sunIlluminance = glm::vec4(m_sunIlluminance, 0.0f);
}

void SkyComponent::Initialize()
{
	for (auto component : GetOwner()->GetComponents())
	{
		if (component.GetRawPtr() == this)
		{
			GetWorld()->GetECS<LightingECS>()->RegisterSky(component.StaticCast<SkyComponent>());
			break;
		}
	}
}

void SkyComponent::BeginPlay()
{
	Apply();
}

void SkyComponent::EndPlay()
{
	GetWorld()->GetECS<LightingECS>()->UnregisterSky(this);
}

void SkyComponent::Tick(float)
{
	Apply();
}

void SkyComponent::EditorTick(float)
{
	Apply();
}

float SkyComponent::GetDirectSunTransmission() const
{
	if (!m_bCloudsDimSun)
	{
		return 1.0f;
	}

	const float cover = glm::smoothstep(0.72f, 1.46f, GetCloudsCoverage());
	const float thickness = glm::smoothstep(0.28f, 0.88f, GetCloudsDensity());
	return glm::mix(1.0f, 0.004f, cover * thickness);
}

void SkyComponent::Apply()
{
	UpdateLightDirection();

	const auto selected = GetWorld()->GetECS<LightingECS>()->GetSky();
	if (!selected || selected.GetRawPtr() != this) return;

	if (!m_directionalLight)
	{
		if (m_directionalLight.IsInited())
		{
			m_directionalLight.Clear();
		}
		return;
	}

	GameObjectPtr lightOwner = m_directionalLight->GetOwner();
	if (!lightOwner)
	{
		m_directionalLight.Clear();
		return;
	}

	const glm::vec3 worldDirection = Math::SafeNormalize(
		glm::vec3(m_skyParams.m_lightDirection),
		Math::vec3_Down);
	const glm::vec3 worldPosition = -worldDirection * 9000.0f;

	glm::vec3 worldUp = Math::vec3_Up;
	if (glm::abs(glm::dot(worldDirection, worldUp)) > 0.99f)
	{
		worldUp = Math::vec3_Right;
	}

	glm::vec3 localDirection = worldDirection;
	glm::vec3 localUp = worldUp;
	glm::vec3 localPosition = worldPosition;

	if (const GameObjectPtr& parent = lightOwner->GetParent())
	{
		const glm::mat4 inverseParent = glm::inverse(CalculateWorldMatrix(parent));
		localDirection = Math::SafeNormalize(
			glm::mat3(inverseParent) * worldDirection,
			Math::vec3_Down);
		localUp = Math::SafeNormalize(
			glm::mat3(inverseParent) * worldUp,
			Math::vec3_Up);
		localPosition = glm::vec3(inverseParent * glm::vec4(worldPosition, 1.0f));
	}

	if (!Math::AllFinite(localDirection) ||
		!Math::AllFinite(localUp) ||
		!Math::AllFinite(localPosition))
	{
		return;
	}

	if (glm::abs(glm::dot(localDirection, localUp)) > 0.99f)
	{
		localUp = glm::abs(glm::dot(localDirection, Math::vec3_Right)) < 0.99f
			? Math::vec3_Right
			: Math::vec3_Up;
	}

	auto& transform = lightOwner->GetTransformComponent();
	transform.SetRotation(glm::quatLookAt(localDirection, localUp));
	transform.SetPosition(localPosition);

	m_directionalLight->SetLightType(ELightType::Directional);
	m_directionalLight->SetIntensity(
		Raytracing::CalculateDirectSunIlluminance(m_skyParams) * GetDirectSunTransmission());
}

void SkyComponent::UpdateLightDirection()
{
	const float sunAngleRadians = glm::radians(m_sunAngleDegrees);
	const float bearing = glm::radians(m_sunAzimuthDegrees);
	const glm::vec2 horizontalDirection(-std::sin(bearing), -std::cos(bearing));
	const float horizontalScale = std::cos(sunAngleRadians);
	const glm::vec4 direction(
		horizontalDirection.x * horizontalScale,
		-std::sin(sunAngleRadians),
		horizontalDirection.y * horizontalScale,
		0.0f);
	if (m_skyParams.m_lightDirection != direction)
	{
		m_skyParams.m_lightDirection = direction;
		UpdateGroundRadiance();
	}
}

void SkyComponent::UpdateGroundRadiance()
{
	// The sky integral runs only when its source or the authored albedo changes,
	// not during the per-frame component-to-renderer parameter handoff.
	m_skyParams.m_groundRadiance = glm::vec4(
		Raytracing::CalculateSkyGroundRadiance(m_skyParams, m_groundAlbedo), 0.0f);
}

void SkyComponent::SetGroundAlbedo(const glm::vec3& value)
{
	const glm::vec3 albedo = Math::AllFinite(value)
		? glm::clamp(value, glm::vec3(0.0f), glm::vec3(1.0f)) : glm::vec3(0.0f);
	if (m_groundAlbedo != albedo)
	{
		m_groundAlbedo = albedo;
		UpdateGroundRadiance();
	}
}

void SkyComponent::SetSunAngle(float value)
{
	SetSunPosition(value, m_sunAzimuthDegrees);
}

void SkyComponent::SetSunAzimuth(float value)
{
	SetSunPosition(m_sunAngleDegrees, value);
}

void SkyComponent::SetSunPosition(float elevation, float azimuth, int32_t solarMinute)
{
	if (!std::isfinite(elevation) || !std::isfinite(azimuth))
	{
		return;
	}
	m_sunAngleDegrees = glm::clamp(elevation, -25.0f, 89.0f);
	m_sunAzimuthDegrees = glm::mod(azimuth, 360.0f);
	m_solarMinute = solarMinute >= 0 ? solarMinute % 1440 : -1;
	UpdateLightDirection();
}

void SkyComponent::SetCloudsDensity(float value)
{
	m_skyParams.m_cloudsDensity = glm::clamp(value, 0.0f, 1.0f);
}

void SkyComponent::SetCloudsCoverage(float value)
{
	m_skyParams.m_cloudsCoverage = glm::clamp(value, 0.0f, 2.0f);
}

void SkyComponent::SetCloudLightSamples(int32_t value)
{
	m_skyParams.m_cloudLightSamples = glm::clamp(value, 2, 4);
}

void SkyComponent::SetCloudsAttenuation1(float value)
{
	m_skyParams.m_cloudsAttenuation1 = glm::clamp(value, 0.1f, 0.3f);
}

void SkyComponent::SetCloudsAttenuation2(float value)
{
	m_skyParams.m_cloudsAttenuation2 = glm::clamp(value, 0.001f, 0.1f);
}

void SkyComponent::SetCloudsPhaseInfluence1(float value)
{
	m_skyParams.m_phaseInfluence1 = glm::clamp(value, 0.0f, 1.0f);
}

void SkyComponent::SetCloudsPhaseEccentricity1(float value)
{
	m_skyParams.m_eccentrisy1 = glm::clamp(value, 0.0f, 1.0f);
}

void SkyComponent::SetCloudsPhaseInfluence2(float value)
{
	m_skyParams.m_phaseInfluence2 = glm::clamp(value, 0.0f, 1.0f);
}

void SkyComponent::SetCloudsPhaseEccentricity2(float value)
{
	m_skyParams.m_eccentrisy2 = glm::clamp(value, 0.01f, 1.0f);
}

void SkyComponent::SetCloudsHorizonBlend(float value)
{
	m_skyParams.m_fog = glm::clamp(value, 0.0f, 20.0f);
}

void SkyComponent::SetCloudScatteringScale(float value)
{
	m_skyParams.m_cloudScatteringScale = glm::clamp(value, 0.0f, 8.0f);
}

void SkyComponent::SetNightSkyLuminance(float value)
{
	if (std::isfinite(value))
	{
		m_skyParams.m_nightSkyLuminance = glm::clamp(value, 0.0f, 0.1f);
		UpdateGroundRadiance();
	}
}

void SkyComponent::SetAmbient(float value)
{
	m_skyParams.m_ambient = glm::clamp(value, 0.0f, 10.0f);
}

void SkyComponent::SetGiIndirectIntensity(float value)
{
	m_giIndirectIntensity = std::isfinite(value) ?
		glm::clamp(value, 0.0f, 16.0f) : 0.0f;
}

void SkyComponent::SetScatteringSteps(int32_t value)
{
	m_skyParams.m_scatteringSteps = glm::clamp(value, 1, 10);
}

void SkyComponent::SetScatteringDensity(float value)
{
	m_skyParams.m_scatteringDensity = glm::clamp(value, 0.1f, 1.0f);
}

void SkyComponent::SetScatteringIntensity(float value)
{
	m_skyParams.m_scatteringIntensity = glm::clamp(value, 0.01f, 1.0f);
}

void SkyComponent::SetScatteringPhase(float value)
{
	m_skyParams.m_scatteringPhase = glm::clamp(value, 0.001f, 1.0f);
}

void SkyComponent::SetSunShaftsDistance(int32_t value)
{
	m_skyParams.m_sunShaftsDistance = glm::clamp(value, 1, 100);
}

void SkyComponent::SetSunShaftsIntensity(float value)
{
	m_skyParams.m_sunShaftsIntensity = glm::clamp(value, 0.001f, 1.0f);
}

void SkyComponent::SetDirectionalLight(
	const TObjectPtr<LightComponent>& value)
{
	m_directionalLight = value;
}

void SkyComponent::SetSunIlluminance(const glm::vec3& value)
{
	const glm::vec3 illuminance = glm::max(value, glm::vec3(0.0f));
	if (m_sunIlluminance != illuminance)
	{
		m_sunIlluminance = illuminance;
		m_skyParams.m_sunIlluminance = glm::vec4(m_sunIlluminance, 0.0f);
		UpdateGroundRadiance();
	}
}
