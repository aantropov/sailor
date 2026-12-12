#include "GlobalIllumination/RuntimeGIProbesGrid.h"

#include "Math/Math.h"
#include "RHI/GlobalIllumination.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Sailor::RuntimeGIProbesInternal
{
	namespace
	{
		// One lighting state, the first brick and its BVH leaf. Additional bricks add two BVH nodes each.
		constexpr uint64_t PublicationFixedBytes = sizeof(RHI::RHIGlobalIlluminationGpuHeader) +
			sizeof(RHI::RHIGlobalIlluminationGpuBvhNode) + sizeof(RHI::RHIGlobalIlluminationGpuBrick) +
			sizeof(RHI::RHIGlobalIlluminationGpuState);
		constexpr uint64_t PublicationProbeBytes = sizeof(RHI::RHIGlobalIlluminationGpuProbe) +
			sizeof(RHI::RHIGlobalIlluminationGpuCoefficients);
	}

	bool TryResolveProbeGrid(const ProbeGridBounds& bounds,
		float spacing,
		uint32_t capacity,
		ProbeGrid& outGrid) noexcept
	{
		if (!std::isfinite(spacing) || spacing <= 0.0f || capacity < 8u)
		{
			return false;
		}

		const glm::vec3 snappedMin = (glm::floor(bounds.m_min / spacing - 0.5f) + 0.5f) * spacing;
		if (!Math::AllFinite(snappedMin))
		{
			return false;
		}

		glm::uvec3 counts(2u);
		uint64_t probeCount = 1u;
		for (uint32_t axis = 0u; axis < 3u; ++axis)
		{
			const double extent =
				(std::max)(0.0, static_cast<double>(bounds.m_max[axis]) - static_cast<double>(snappedMin[axis]));
			const double count = std::ceil(extent / static_cast<double>(spacing)) + 1.0;
			if (!std::isfinite(count) || count > static_cast<double>((std::numeric_limits<uint32_t>::max)()))
			{
				return false;
			}
			counts[axis] = (std::max)(2u, static_cast<uint32_t>(count));
			const float axisMax = snappedMin[axis] + static_cast<float>(counts[axis] - 1u) * spacing;
			if (axisMax < bounds.m_max[axis])
			{
				if (counts[axis] == (std::numeric_limits<uint32_t>::max)())
				{
					return false;
				}
				++counts[axis];
			}
			if (probeCount > capacity / counts[axis])
			{
				return false;
			}
			probeCount *= counts[axis];
		}

		const glm::vec3 gridMax = snappedMin + glm::vec3(counts - glm::uvec3(1u)) * spacing;
		if (!Math::AllFinite(gridMax))
		{
			return false;
		}
		outGrid.m_min = snappedMin;
		outGrid.m_max = gridMax;
		outGrid.m_counts = counts;
		outGrid.m_spacing = spacing;
		return true;
	}

	// Each leaf contains 2x2x2 cells (27 probes). Only split a leaf when all
	// of its visible children fit, so exhausting the budget never opens a hole.
	TVector<ProbeGrid> BuildFrustumProbeGrids(const ProbeGridBounds& geometry, const Math::Frustum& frustum,
		const glm::vec3& eye, float minimumSpacing, uint32_t brickBudget)
	{
		TVector<ProbeGrid> leaves;
		if (brickBudget == 0u)
		{
			return leaves;
		}
		const glm::vec3 origin = glm::floor(geometry.m_min / minimumSpacing) * minimumSpacing;
		float step = minimumSpacing;
		while (glm::any(glm::lessThan(origin + 2.0f * step, geometry.m_max)))
		{
			step *= 2.0f;
			if (!std::isfinite(step))
			{
				return leaves;
			}
		}
		struct Candidate { ProbeGrid grid; float priority; };
		auto compare = [](const Candidate& a, const Candidate& b) { return a.priority < b.priority; };
		TVector<Candidate> queue;
		auto enqueue = [&](const ProbeGrid& grid)
		{
			const glm::vec3 nearest = glm::clamp(eye, grid.m_min, grid.m_max);
			const float priority = grid.m_spacing / (minimumSpacing + glm::distance(eye, nearest));
			queue.Add({grid, priority});
			std::push_heap(queue.begin(), queue.end(), compare);
		};
		enqueue({origin, origin + 2.0f * step, glm::uvec3(3u), step});
		while (!queue.IsEmpty())
		{
			std::pop_heap(queue.begin(), queue.end(), compare);
			const ProbeGrid parent = queue.Last()->grid;
			queue.RemoveLast();
			if (parent.m_spacing > minimumSpacing)
			{
				ProbeGrid children[8];
				uint32_t count = 0;
				for (uint32_t i = 0; i < 8; ++i)
				{
					const glm::vec3 offset(i & 1u, (i >> 1u) & 1u, i >> 2u);
					const glm::vec3 lo = parent.m_min + parent.m_spacing * offset;
					const glm::vec3 hi = lo + parent.m_spacing;
					if (glm::any(glm::lessThan(hi, geometry.m_min)) || glm::any(glm::greaterThan(lo, geometry.m_max)))
					{
						continue;
					}
					// Guard cells accommodate camera motion between grid updates.
					const float guard = minimumSpacing * 1.5f + 0.1f * glm::distance(eye, glm::clamp(eye, lo, hi));
					Math::AABB bounds;
					bounds.m_min = lo - guard;
					bounds.m_max = hi + guard;
					if (frustum.OverlapsAABB(bounds))
					{
						children[count++] = {lo, hi, glm::uvec3(3u), parent.m_spacing * 0.5f};
					}
				}
				if (leaves.Num() + queue.Num() + count <= brickBudget)
				{
					for (uint32_t i = 0; i < count; ++i)
					{
						enqueue(children[i]);
					}
					continue;
				}
			}
			leaves.Add(parent);
		}
		return leaves;
	}

	bool TryBuildSceneProbeGrid(const ProbeGridBounds& bounds,
		float minimumSpacing,
		uint32_t capacity,
		ProbeGrid& outGrid) noexcept
	{
		if (TryResolveProbeGrid(bounds, minimumSpacing, capacity, outGrid))
		{
			return true;
		}

		float lowerSpacing = minimumSpacing;
		float upperSpacing = minimumSpacing;
		ProbeGrid upperGrid;
		bool bFoundUpperBound = false;
		for (uint32_t iteration = 0u; iteration < 31u; ++iteration)
		{
			lowerSpacing = upperSpacing;
			upperSpacing *= 2.0f;
			if (!std::isfinite(upperSpacing))
			{
				return false;
			}
			if (TryResolveProbeGrid(bounds, upperSpacing, capacity, upperGrid))
			{
				bFoundUpperBound = true;
				break;
			}
		}
		if (!bFoundUpperBound)
		{
			return false;
		}

		for (uint32_t iteration = 0u; iteration < 24u; ++iteration)
		{
			const float candidateSpacing =
				static_cast<float>(std::sqrt(static_cast<double>(lowerSpacing) * upperSpacing));
			ProbeGrid candidateGrid;
			if (TryResolveProbeGrid(bounds, candidateSpacing, capacity, candidateGrid))
			{
				upperSpacing = candidateSpacing;
				upperGrid = candidateGrid;
			}
			else
			{
				lowerSpacing = candidateSpacing;
			}
		}
		outGrid = upperGrid;
		return true;
	}

	uint32_t ResolvePublicationLimitedCapacity(const RuntimeGIProbesQualitySettings& settings) noexcept
	{
		if (settings.m_maxDirtyUploadBytesPerFrame <= PublicationFixedBytes)
		{
			return 0u;
		}
		const uint64_t capacityFromPublication =
			(settings.m_maxDirtyUploadBytesPerFrame - PublicationFixedBytes) / PublicationProbeBytes;
		return static_cast<uint32_t>(
			(std::min)(static_cast<uint64_t>(settings.m_maxActiveProbes), capacityFromPublication));
	}

	uint64_t GetPublicationUploadBytes(uint32_t probeCount, uint32_t brickCount) noexcept
	{
		if (brickCount == 0u)
		{
			return sizeof(RHI::RHIGlobalIlluminationGpuHeader);
		}
		return PublicationFixedBytes + probeCount * PublicationProbeBytes +
			(brickCount - 1u) * (sizeof(RHI::RHIGlobalIlluminationGpuBrick) + 2u * sizeof(RHI::RHIGlobalIlluminationGpuBvhNode));
	}
}
