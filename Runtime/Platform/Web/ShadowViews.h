#pragma once

#include "ECS/CameraECS.h"
#include "ECS/LightingECSInternal.h"
#include "Engine/GameObject.h"
#include "Settings/GraphicsSettings.h"

namespace Sailor::Web
{
	// One transform per atlas tile. Point lights always own six contiguous
	// entries, in the same order as SelectPointShadowFace in Lighting.glsl.
	class ShadowViews
	{
	public:
		struct Frame
		{
			const glm::mat4* matrices;
			const uint32_t* indices;
			const uint32_t* sizes;
			uint32_t count;
		};

		const Frame* Update(const CameraData& camera, const LightingECS& lighting)
		{
			const auto& profile = App::GetActiveGraphicsSettings();
			const auto& lights = lighting.GetLightBuffer();
			m_matrices.Clear(false);
			m_sizes.Clear(false);
			m_candidates.Clear(false);
			m_indices.Resize(lights.Num());
			const auto cameraWorld = camera.GetInvViewMatrix();
			const auto sun = lighting.GetShadowLightIndex();
			if (sun < lights.Num())
			{
				auto* owner = static_cast<GameObject*>(lighting.GetComponentData(sun).GetOwner().GetRawPtr());
				const glm::mat4 view = glm::inverse(owner->GetTransformComponent().GetCachedWorldMatrix());
				const float range = (std::min)(camera.GetZFar(), profile.GetShadowDistance());
				const float fraction = range > profile.m_shadowDistance ? profile.m_shadowDistance / range : 0.0f;
				float start = camera.GetZNear();
				for (uint32_t i = 0; i < profile.m_shadowCascadeCount; ++i)
				{
					const float end = range * LightingECS::GetShadowCascadeLevel(i, profile.m_shadowCascadeCount, fraction);
					const auto size = profile.GetShadowCascadeResolution(i);
					const bool distant = fraction > 0.0f && i + 1 == profile.m_shadowCascadeCount;
					Math::Frustum receiver;
					receiver.ExtractFrustumPlanes(cameraWorld, camera.GetAspect(), camera.GetFov(), start,
						(std::max)(start + 0.001f, end));
					// A snapped projection can still cover the new slice after the camera
					// moves. Retain it only while all receivers and their caster margin fit.
					auto& cascade = m_cascades[i];
					const glm::vec4 lens(camera.GetAspect(), camera.GetFov(), start, end);
					if (cascade.size != size || cascade.view != view || cascade.lens != lens || !cascade.Covers(receiver))
					{
						const auto projection = receiver.CalculateOrthoMatrixByView(view, distant ? 1.05f : 10.0f,
							glm::ivec2(size), LightingECS::ShadowCasterDepthExtension);
						cascade = { view, projection * view, lens, size,
							glm::abs(projection[2][2]) * LightingECS::ShadowCasterDepthExtension };
					}
					m_matrices.Add(cascade.matrix);
					m_sizes.Add(size);
					start = glm::mix(end, start, LightingECS::ShadowCascadeBlendFraction);
				}
			}

			const Math::Frustum frustum(camera.GetProjectionMatrix() * camera.GetViewMatrix());
			for (uint32_t i = 0; i < lights.Num(); ++i)
			{
				m_indices[i] = UINT32_MAX;
				const auto& light = lights[i];
				const auto& data = lighting.GetComponentData(i);
				if (!light.m_shadowType || !LightingECS::GetLocalShadowMapCount(data.m_type) || light.m_bounds.x <= 0.05f)
				{
					continue;
				}
				const float distance = glm::distance(light.m_worldPosition, glm::vec3(cameraWorld[3]));
				if (distance < (std::min)(camera.GetZFar(), profile.GetShadowDistance()) + light.m_bounds.x &&
					frustum.OverlapsSphere(LightingECSInternal::LocalLightInfluence(data, light.m_worldPosition, light.m_direction)))
				{
					m_candidates.Add({ i, distance / light.m_bounds.x });
				}
			}
			std::sort(m_candidates.begin(), m_candidates.end(), [](const Candidate& a, const Candidate& b)
			{
				return a.distance == b.distance ? a.index < b.index : a.distance < b.distance;
			});
			for (const auto& candidate : m_candidates)
			{
				const auto& light = lighting.GetComponentData(candidate.index);
				const uint32_t count = LightingECS::GetLocalShadowMapCount(light.m_type);
				if (m_matrices.Num() + count > 64)
				{
					continue;
				}
				const uint32_t soft = profile.m_bSupportSoftShadows && light.m_shadowFilter == ELightShadowFilter::Soft ?
					LightingECS::SoftShadowMapBit : 0u;
				m_indices[candidate.index] = static_cast<uint32_t>(m_matrices.Num()) | soft;
				const glm::vec3 position = lights[candidate.index].m_worldPosition;
				const float nearPlane = (std::max)(0.01f, light.m_radius * 0.001f);
				const auto quality = Settings::ApplyShadowQualityCap(light.m_shadowQuality, profile.m_shadowQuality);
				uint32_t size = LightingECS::GetLocalShadowResolution(quality);
				while (size > 128 && candidate.distance * size > 1024.0f)
				{
					size >>= 1;
				}
				if (count == 1)
				{
					const float fov = glm::radians(glm::clamp(glm::abs(light.m_cutOff.y) * 2.0f, 1.0f, 179.0f));
					const auto& transform = static_cast<GameObject*>(light.GetOwner().GetRawPtr())->GetTransformComponent();
					const auto up = glm::normalize(glm::vec3(transform.GetCachedWorldMatrix() * Math::vec4_Up));
					m_matrices.Add(Math::PerspectiveRH(fov, 1.0f, nearPlane, light.m_radius) *
						glm::lookAtRH(position, position + lights[candidate.index].m_direction, up));
					m_sizes.Add(size);
					continue;
				}
				static constexpr glm::vec3 directions[] = { {1,0,0}, {-1,0,0}, {0,1,0}, {0,-1,0}, {0,0,1}, {0,0,-1} };
				static constexpr glm::vec3 up[] = { {0,-1,0}, {0,-1,0}, {0,0,1}, {0,0,-1}, {0,-1,0}, {0,-1,0} };
				const auto projection = Math::PerspectiveRH(glm::half_pi<float>(), 1.0f, nearPlane, light.m_radius);
				for (uint32_t face = 0; face < 6; ++face)
				{
					m_matrices.Add(projection * glm::lookAtRH(position, position + directions[face], up[face]));
					m_sizes.Add(size);
				}
			}
			m_frame = { m_matrices.GetData(), m_indices.GetData(), m_sizes.GetData(), static_cast<uint32_t>(m_sizes.Num()) };
			return &m_frame;
		}

	private:
		struct Cascade
		{
			glm::mat4 view;
			glm::mat4 matrix;
			glm::vec4 lens;
			uint32_t size = 0;
			float casterMargin = 0.0f;

			bool Covers(const Math::Frustum& receiver) const
			{
				const float edge = 1.0f - 5.0f / float(size);
				for (const auto& corner : receiver.GetCorners())
				{
					const auto clip = matrix * glm::vec4(corner, 1.0f);
					if (glm::abs(clip.x) > edge || glm::abs(clip.y) > edge ||
						clip.z < 0.0f || clip.z + casterMargin > 1.0f)
					{
						return false;
					}
				}
				return true;
			}
		};

		Cascade m_cascades[LightingECS::NumCascades]{};

		struct Candidate
		{
			uint32_t index;
			float distance;
		};

		TVector<Candidate> m_candidates;
		TVector<glm::mat4> m_matrices;
		TVector<uint32_t> m_indices;
		TVector<uint32_t> m_sizes;
		Frame m_frame{};
	};
}
