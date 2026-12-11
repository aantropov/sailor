#pragma once

#include "GlobalIllumination/RuntimeGIProbesSettings.h"

#include "Containers/Vector.h"
#include "Math/Bounds.h"

#include <cstdint>

namespace Sailor::RuntimeGIProbesInternal
{
	struct ProbeGridBounds final
	{
		glm::vec3 m_min{};
		glm::vec3 m_max{};
	};

	struct ProbeGrid final
	{
		glm::vec3 m_min{};
		glm::vec3 m_max{};
		glm::uvec3 m_counts{2u};
		float m_spacing = 1.0f;
	};

	TVector<ProbeGrid> BuildFrustumProbeGrids(const ProbeGridBounds& geometry, const Math::Frustum& frustum,
		const glm::vec3& eye, float minimumSpacing, uint32_t brickBudget);

	bool TryBuildSceneProbeGrid(const ProbeGridBounds& bounds,
		float minimumSpacing,
		uint32_t capacity,
		ProbeGrid& outGrid) noexcept;

	uint32_t ResolvePublicationLimitedCapacity(const RuntimeGIProbesQualitySettings& settings) noexcept;
	uint64_t GetPublicationUploadBytes(uint32_t probeCount, uint32_t brickCount = 1u) noexcept;
}
