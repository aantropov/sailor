#include "GlobalIllumination/RuntimeGIProbesServiceInternal.h"

#include "Containers/Hash.h"
#include "GlobalIllumination/RuntimeGIProbesGrid.h"
#include "Math/Math.h"

#include <algorithm>
#include <array>
#include <map>
#include <chrono>
#include <cmath>
#include <utility>
#include <vector>

namespace Sailor
{
	using namespace RuntimeGIProbesInternal;

	namespace
	{
		constexpr uint32_t IrradianceBatchSize = 16u;

		uint32_t HashRuntimeProbeCell(const RuntimeGIProbesInternal::ProbeCellKey& key, uint32_t randomSeed) noexcept
		{
			uint64_t hash = Fnv1aOffsetBasis;
			HashValues(
				hash, randomSeed, key.m_worldCell.x, key.m_worldCell.y, key.m_worldCell.z, key.m_geometryGeneration);
			const uint32_t folded = static_cast<uint32_t>(hash ^ (hash >> 32u));
			return folded != 0u ? folded : 0x6d2b79f5u;
		}
	}

	uint32_t RuntimeGIProbesService::Impl::GetProgressSampleCount(const Generation& generation,
		const ProbeWork& probe) noexcept
	{
		return probe.m_bRefined ? generation.m_request.m_qualitySettings.m_targetSamplesPerProbe
								: probe.m_accumulator.m_sampleCount;
	}

	bool RuntimeGIProbesService::Impl::AreTransportSettingsCompatible(const GIProbesBakeSettings& lhs,
		const GIProbesBakeSettings& rhs) noexcept
	{
		return lhs.m_randomSeed == rhs.m_randomSeed && lhs.m_minProbeSpacing == rhs.m_minProbeSpacing &&
			   lhs.m_normalBias == rhs.m_normalBias && lhs.m_viewBias == rhs.m_viewBias &&
			   lhs.m_maxRayDistance == rhs.m_maxRayDistance;
	}

	bool RuntimeGIProbesService::Impl::AreIrradianceSettingsCompatible(const GIProbesBakeSettings& lhs,
		const GIProbesBakeSettings& rhs) noexcept
	{
		return AreTransportSettingsCompatible(lhs, rhs) && lhs.m_raysPerProbe == rhs.m_raysPerProbe &&
			   lhs.m_bounceCount == rhs.m_bounceCount && lhs.m_skyIndirectIntensity == rhs.m_skyIndirectIntensity &&
			   lhs.m_bIncludeSky == rhs.m_bIncludeSky && lhs.m_bIncludeEmissive == rhs.m_bIncludeEmissive &&
			   lhs.m_bIncludeDirectLighting == rhs.m_bIncludeDirectLighting;
	}

	std::vector<uint32_t> RuntimeGIProbesService::Impl::BuildProgressiveProbeOrder(const Generation& generation)
	{
		SAILOR_PROFILE_FUNCTION();
		std::vector<uint32_t> result;
		result.reserve(generation.m_probes.size());
		if (generation.m_workingData->m_bricks.IsEmpty())
		{
			return result;
		}

		struct OrderedCell final
		{
			glm::uvec3 m_cell{};
			uint32_t m_brick;
			float m_distanceSquared = 0.0f;
		};

		std::vector<OrderedCell> cells;
		cells.reserve(generation.m_probes.size());
		for (uint32_t brickIndex = 0; brickIndex < generation.m_workingData->m_bricks.Num(); ++brickIndex)
		{
			const auto& brick = generation.m_workingData->m_bricks[brickIndex];
			const glm::uvec3 cellCounts = brick.m_probeCounts - glm::uvec3(1u);
			const glm::vec3 cellSpacing = (brick.m_max - brick.m_min) / glm::vec3(cellCounts);
			for (uint32_t z = 0u; z < cellCounts.z; ++z)
			{
				for (uint32_t y = 0u; y < cellCounts.y; ++y)
				{
					for (uint32_t x = 0u; x < cellCounts.x; ++x)
					{
						const glm::vec3 center = brick.m_min + (glm::vec3(x, y, z) + glm::vec3(0.5f)) * cellSpacing;
						const glm::vec3 delta = center - generation.m_request.m_priorityPosition;
						cells.push_back(OrderedCell{glm::uvec3(x, y, z), brickIndex, glm::dot(delta, delta)});
					}
				}
			}
		}
		std::sort(cells.begin(),
			cells.end(),
			[](const OrderedCell& lhs, const OrderedCell& rhs)
			{
				if (lhs.m_distanceSquared != rhs.m_distanceSquared)
				{
					return lhs.m_distanceSquared < rhs.m_distanceSquared;
				}
				if (lhs.m_brick != rhs.m_brick)
				{
					return lhs.m_brick < rhs.m_brick;
				}
				if (lhs.m_cell.z != rhs.m_cell.z)
				{
					return lhs.m_cell.z < rhs.m_cell.z;
				}
				if (lhs.m_cell.y != rhs.m_cell.y)
				{
					return lhs.m_cell.y < rhs.m_cell.y;
				}
				return lhs.m_cell.x < rhs.m_cell.x;
			});

		std::vector<uint8_t> scheduled(generation.m_probes.size(), 0u);
		const auto appendProbe = [&result, &scheduled](const GIProbeBrick& brick, uint32_t x, uint32_t y, uint32_t z)
		{
			const uint32_t probeIndex =
				brick.m_firstProbeIndex + x + brick.m_probeCounts.x * (y + brick.m_probeCounts.y * z);
			if (!scheduled[probeIndex])
			{
				scheduled[probeIndex] = 1u;
				result.push_back(probeIndex);
			}
		};
		for (const OrderedCell& cell : cells)
		{
			for (uint32_t z = 0u; z < 2u; ++z)
			{
				for (uint32_t y = 0u; y < 2u; ++y)
				{
					for (uint32_t x = 0u; x < 2u; ++x)
					{
						appendProbe(generation.m_workingData->m_bricks[cell.m_brick], cell.m_cell.x + x, cell.m_cell.y + y, cell.m_cell.z + z);
					}
				}
			}
		}
		return result;
	}

	TSharedPtr<RuntimeGIProbesService::Impl::Generation> RuntimeGIProbesService::Impl::BuildGeneration(
		const RuntimeGIProbesStartRequest& request,
		uint64_t generationId,
		std::string& outDiagnostic)
	{
		SAILOR_PROFILE_FUNCTION();
		outDiagnostic.clear();
		if (!Math::AllFinite(request.m_priorityPosition))
		{
			outDiagnostic = "runtime GI probes require a finite priority position";
			return {};
		}
		const float spacing = request.m_worldSettings.m_minProbeSpacing * request.m_qualitySettings.m_spacingMultiplier;
		if (!std::isfinite(spacing) || spacing <= 0.0f)
		{
			outDiagnostic = "runtime GI probes resolved to invalid probe spacing";
			return {};
		}
		if (!request.m_geometryBounds.IsValid() ||
			glm::any(glm::lessThanEqual(request.m_geometryBounds.m_max, request.m_geometryBounds.m_min)))
		{
			outDiagnostic = "runtime GI probes require finite prepared-scene geometry bounds";
			return {};
		}

		auto generation = TSharedPtr<Generation>::Make();
		generation->m_request = request;
		generation->m_id = generationId;
		generation->m_started = std::chrono::steady_clock::now();
		generation->m_workingData = GIProbesDataPtr::Make();
		GIProbesData& data = *generation->m_workingData;
		data.m_stateName = "Runtime Experimental";
		data.m_bakerVersion = std::string(GIProbesCurrentBakerVersion);
		data.m_sourceWorldHash = request.m_geometryGeneration;
		data.m_representationHash =
			ComputeGIProbesRepresentationHash(data.m_formatVersion, data.m_shOrder, data.m_compression);
		data.m_bakeSettings = ResolveRuntimeGIProbesBakeSettings(
			request.m_worldSettings, request.m_qualitySettings, request.m_randomSeed);

		const uint32_t publicationLimitedCapacity = ResolvePublicationLimitedCapacity(request.m_qualitySettings);
		if (publicationLimitedCapacity < 8u)
		{
			outDiagnostic = "runtime GI probe upload budget cannot hold the minimum eight-probe grid";
			return {};
		}
		generation->m_effectiveCapacity = publicationLimitedCapacity;
		data.m_probes.Reserve(publicationLimitedCapacity);
		generation->m_probes.reserve(publicationLimitedCapacity);
		generation->m_initialQueue.reserve(publicationLimitedCapacity);
		const float geometryPadding =
			(std::max)(request.m_worldSettings.m_normalBias + request.m_worldSettings.m_viewBias, spacing * 0.01f);
		const ProbeGridBounds geometryBounds{request.m_geometryBounds.m_min - glm::vec3(geometryPadding),
			request.m_geometryBounds.m_max + glm::vec3(geometryPadding)};
		TVector<ProbeGrid> grids;
		const auto& view = request.m_view;
		const bool hasView = request.m_worldSettings.m_cameraRelative && view.m_verticalFov > 0.0f &&
			view.m_verticalFov < 179.0f && view.m_aspect > 0.0f && view.m_far > view.m_near && view.m_near > 0.0f;
		if (hasView)
		{
			uint32_t brickBudget = publicationLimitedCapacity / 27u;
			while (brickBudget && GetPublicationUploadBytes(27u * brickBudget, brickBudget) >
				request.m_qualitySettings.m_maxDirtyUploadBytesPerFrame)
			{
				--brickBudget;
			}
			glm::mat4 world = glm::mat4_cast(view.m_rotation);
			world[3] = glm::vec4(request.m_priorityPosition, 1.0f);
			Math::Frustum frustum;
			frustum.ExtractFrustumPlanes(world, view.m_aspect, view.m_verticalFov, view.m_near, view.m_far);
			grids = BuildFrustumProbeGrids(geometryBounds, frustum, request.m_priorityPosition, spacing, brickBudget);
		}
		const bool adaptive = !grids.IsEmpty();
		ProbeGrid grid;
		if (grids.IsEmpty() && request.m_worldSettings.m_cameraRelative)
		{
			// Give a landscape more horizontal coverage than vertical coverage.
			uint32_t width = 2u;
			for (uint32_t n = 3u; n * n * (std::max)(2u, n / 2u) <= publicationLimitedCapacity; ++n)
			{
				width = n;
			}
			grid.m_counts = {width, (std::max)(2u, width / 2u), width};
			grid.m_spacing = spacing;
			grid.m_min = (glm::floor(request.m_priorityPosition / spacing) -
				glm::vec3(grid.m_counts / 2u) + 0.5f) * spacing;
			grid.m_max = grid.m_min + glm::vec3(grid.m_counts - 1u) * spacing;
			grids.Add(grid);
		}
		else if (grids.IsEmpty() && !TryBuildSceneProbeGrid(geometryBounds, spacing, publicationLimitedCapacity, grid))
		{
			outDiagnostic = "runtime GI probes could not fit the scene bounds into the active capacity";
			return {};
		}
		if (grids.IsEmpty())
		{
			grids.Add(grid);
		}
		data.m_bakeSettings.m_maxSubdivisionLevel = adaptive ? GIProbesMaxSubdivisionLevel : 0u;
		data.m_bakeSettings.m_minProbeSpacing = adaptive ? spacing : grids[0].m_spacing;
		data.m_volumeMin = grids[0].m_min;
		data.m_volumeMax = grids[0].m_max;

		for (uint32_t brickIndex = 0; brickIndex < grids.Num(); ++brickIndex)
		{
			const auto& grid = grids[brickIndex];
			data.m_volumeMin = glm::min(data.m_volumeMin, grid.m_min);
			data.m_volumeMax = glm::max(data.m_volumeMax, grid.m_max);
			const uint32_t probeCount = grid.m_counts.x * grid.m_counts.y * grid.m_counts.z;
			GIProbeBrick brick;
			brick.m_min = grid.m_min;
			brick.m_max = grid.m_max;
			brick.m_subdivisionLevel = adaptive ? GIProbesMaxSubdivisionLevel - (std::min)(GIProbesMaxSubdivisionLevel,
				static_cast<uint32_t>(std::round(std::log2(grid.m_spacing / spacing)))) : 0u;
			brick.m_firstProbeIndex = static_cast<uint32_t>(data.m_probes.Num());
			brick.m_probeCounts = grid.m_counts;
			brick.m_probeCount = probeCount;
			data.m_bricks.Add(brick);
			for (uint32_t z = 0u; z < grid.m_counts.z; ++z)
			{
				for (uint32_t y = 0u; y < grid.m_counts.y; ++y)
				{
					for (uint32_t x = 0u; x < grid.m_counts.x; ++x)
					{
						GIProbe probe;
						probe.m_position = brick.m_min + glm::vec3(x, y, z) * grid.m_spacing;
						probe.m_validity = 0.0f;
						probe.m_flags = 0u;
						data.m_probes.Add(probe);

						ProbeWork work;
						work.m_probe = probe;
						work.m_brickIndex = brickIndex;
						work.m_layoutPosition = probe.m_position;
						work.m_key.m_worldCell = request.m_worldSettings.m_cameraRelative ?
							glm::ivec3(glm::floor(probe.m_position / spacing)) : glm::ivec3(x, y, z);
						work.m_key.m_geometryGeneration = request.m_geometryGeneration;
						generation->m_probes.push_back(std::move(work));
					}
				}
			}
		}

		generation->m_initialQueue = BuildProgressiveProbeOrder(*generation);

		data.m_layoutHash = ComputeGIProbesLayoutHash(data);
		generation->m_initialLayoutHash = data.m_layoutHash;
		data.m_diagnostics.m_invalidProbeCount = static_cast<uint32_t>(data.m_probes.Num());
		data.m_diagnostics.m_message = "runtime GI probes are warming; missing cells use environment fallback";
		return generation;
	}

	void RuntimeGIProbesService::Impl::ReuseGenerationState(Generation& next, const Generation& previous)
	{
		SAILOR_PROFILE_FUNCTION();
		std::vector<uint32_t> progressiveOrder = std::move(next.m_initialQueue);
		next.m_initialQueue.reserve(progressiveOrder.size());
		next.m_warmingQueue.clear();
		next.m_refinementQueue.clear();
		next.m_initialCursor = 0u;
		next.m_readyCount = 0u;
		next.m_dataRevision = 0u;
		next.m_publishedDataRevision = 0u;
		next.m_progressSampleCount = 0u;
		const bool bLayoutCompatible =
			next.m_request.m_geometryGeneration == previous.m_request.m_geometryGeneration &&
			next.m_initialLayoutHash == previous.m_initialLayoutHash &&
			next.m_probes.size() == previous.m_probes.size() &&
			AreTransportSettingsCompatible(previous.m_workingData->m_bakeSettings, next.m_workingData->m_bakeSettings);
		const bool bReuseOverlap = next.m_request.m_worldSettings.m_cameraRelative &&
			previous.m_request.m_worldSettings.m_cameraRelative &&
			next.m_request.m_geometryGeneration == previous.m_request.m_geometryGeneration &&
			AreTransportSettingsCompatible(previous.m_workingData->m_bakeSettings, next.m_workingData->m_bakeSettings);
		// Identical world-space bricks retain both transport and illumination across camera turns.
		using BrickKey = std::array<float, 6>;
		auto brickKey = [](const GIProbeBrick& b) -> BrickKey { return {b.m_min.x, b.m_min.y, b.m_min.z, b.m_max.x, b.m_max.y, b.m_max.z}; };
		const auto& oldBricks = previous.m_workingData->m_bricks;
		TVector<uint32_t> oldOffsets;
		constexpr uint32_t missing = std::numeric_limits<uint32_t>::max();
		if (bReuseOverlap && !bLayoutCompatible)
		{
			std::map<BrickKey, uint32_t> offsets;
			for (const auto& brick : oldBricks)
			{
				offsets.emplace(brickKey(brick), brick.m_firstProbeIndex);
			}
			for (const auto& brick : next.m_workingData->m_bricks)
			{
				const auto it = offsets.find(brickKey(brick));
				oldOffsets.Add(it == offsets.end() ? missing : it->second);
			}
		}
		const GIProbeBrick& oldBrick = oldBricks[0];
		for (uint32_t probeIndex = 0u; probeIndex < next.m_probes.size(); ++probeIndex)
		{
			ProbeWork& probe = next.m_probes[probeIndex];
			const GIProbeBrick& brick = next.m_workingData->m_bricks[probe.m_brickIndex];
			const ProbeWork* previousProbe = bLayoutCompatible ? &previous.m_probes[probeIndex] : nullptr;
			if (!previousProbe && bReuseOverlap)
			{
				const uint32_t offset = oldOffsets[probe.m_brickIndex];
				if (offset != missing)
				{
					previousProbe = &previous.m_probes[offset + probeIndex - brick.m_firstProbeIndex];
				}
			}
			if (!previousProbe && bReuseOverlap && previous.m_workingData->m_bakeSettings.m_maxSubdivisionLevel == 0u &&
				next.m_workingData->m_bakeSettings.m_maxSubdivisionLevel == 0u)
			{
				const glm::ivec3 cell = probe.m_key.m_worldCell - previous.m_probes.front().m_key.m_worldCell;
				if (glm::all(glm::greaterThanEqual(cell, glm::ivec3(0))) &&
					glm::all(glm::lessThan(cell, glm::ivec3(oldBrick.m_probeCounts))))
				{
					previousProbe = &previous.m_probes[cell.x + oldBrick.m_probeCounts.x *
						(cell.y + oldBrick.m_probeCounts.y * cell.z)];
				}
			}
			const bool bSamePosition =
				previousProbe &&
				glm::all(glm::lessThanEqual(glm::abs(previousProbe->m_layoutPosition - probe.m_layoutPosition),
					glm::vec3(next.m_workingData->m_bakeSettings.m_minProbeSpacing * 0.0001f)));
			const bool bPreviousProbeFitsTraceVolume =
				previousProbe && Math::AllFinite(previousProbe->m_probe.m_position) &&
				glm::all(glm::greaterThanEqual(previousProbe->m_probe.m_position, brick.m_min)) &&
				glm::all(glm::lessThanEqual(previousProbe->m_probe.m_position, brick.m_max));
			const bool bReuseTransport =
				previousProbe && previousProbe->m_bHasTransport && bSamePosition && bPreviousProbeFitsTraceVolume;
			if (bReuseTransport)
			{
				probe.m_probe = previousProbe->m_probe;
				probe.m_bHasTransport = true;
				const bool bReuseIrradiance =
					next.m_request.m_lightingGeneration == previous.m_request.m_lightingGeneration &&
					AreIrradianceSettingsCompatible(previous.m_workingData->m_bakeSettings, next.m_workingData->m_bakeSettings);
				if (bReuseIrradiance)
				{
					probe.m_accumulator = previousProbe->m_accumulator;
					probe.m_bReady =
						probe.m_probe.m_validity <= 0.05f ||
						probe.m_accumulator.m_sampleCount >= next.m_request.m_qualitySettings.m_initialSamplesPerProbe;
					probe.m_bRefined =
						probe.m_probe.m_validity <= 0.05f ||
						probe.m_accumulator.m_sampleCount >= next.m_request.m_qualitySettings.m_targetSamplesPerProbe;
				}
				else if (probe.m_probe.m_validity <= 0.05f)
				{
					probe.m_bReady = true;
					probe.m_bRefined = true;
				}
				else
				{
					probe.m_probe.m_irradiance = {};
				}
			}

			if (probe.m_bReady)
			{
				next.m_workingData->m_probes[probeIndex] = probe.m_probe;
				++next.m_readyCount;
				++next.m_dataRevision;
			}
			next.m_progressSampleCount += GetProgressSampleCount(next, probe);
		}
		for (const uint32_t probeIndex : progressiveOrder)
		{
			const ProbeWork& probe = next.m_probes[probeIndex];
			if (!probe.m_bHasTransport)
			{
				next.m_initialQueue.push_back(probeIndex);
			}
			else if (!probe.m_bReady)
			{
				next.m_warmingQueue.push_back(probeIndex);
			}
			else if (!probe.m_bRefined)
			{
				next.m_refinementQueue.push_back(probeIndex);
			}
		}
	}

	bool RuntimeGIProbesService::Impl::ExecuteJob(Job& job, std::string& outDiagnostic)
	{
		SAILOR_PROFILE_FUNCTION();
		Generation& generation = *job.m_generation;
		ProbeWork& work = job.m_work;
		GIProbeTraceRequest traceRequest;
		traceRequest.m_settings = generation.m_workingData->m_bakeSettings;
		const GIProbeBrick& brick = generation.m_workingData->m_bricks[work.m_brickIndex];
		traceRequest.m_volumeMin = brick.m_min;
		traceRequest.m_volumeMax = brick.m_max;
		traceRequest.m_cancel = &generation.m_cancel;
		const uint32_t probeSeed = HashRuntimeProbeCell(work.m_key, generation.m_request.m_randomSeed);
		if (!work.m_bHasTransport)
		{
			const float visibilityMaxDistance = CalculateGIProbeVisibilityMaxDistance(
				*generation.m_workingData, generation.m_workingData->m_bricks[work.m_brickIndex]);
			if (!TraceGIProbeTransport(traceRequest,
					*generation.m_request.m_sampler,
					probeSeed,
					visibilityMaxDistance,
					work.m_probe,
					outDiagnostic))
			{
				return false;
			}
			work.m_bHasTransport = true;
			if (work.m_probe.m_validity <= 0.05f)
			{
				work.m_bReady = true;
				work.m_bRefined = true;
				return true;
			}
		}

		const uint32_t targetSamples = generation.m_request.m_qualitySettings.m_targetSamplesPerProbe;
		const uint32_t initialSamples = generation.m_request.m_qualitySettings.m_initialSamplesPerProbe;
		const uint32_t nextMilestone =
			work.m_accumulator.m_sampleCount < initialSamples ? initialSamples : targetSamples;
		const uint32_t remainingSamples = nextMilestone - work.m_accumulator.m_sampleCount;
		const uint32_t batchSize = (std::min)(IrradianceBatchSize, remainingSamples);
		if (batchSize == 0u)
		{
			work.m_bReady = true;
			work.m_bRefined = true;
			return true;
		}
		if (!AccumulateGIProbeIrradianceRange(traceRequest,
				*generation.m_request.m_sampler,
				work.m_probe.m_position,
				probeSeed,
				work.m_accumulator.m_sampleCount,
				batchSize,
				targetSamples,
				work.m_accumulator,
				outDiagnostic))
		{
			return false;
		}
		if (work.m_accumulator.m_sampleCount >= initialSamples)
		{
			if (!ResolveGIProbeIrradiance(work.m_accumulator, work.m_probe, outDiagnostic))
			{
				return false;
			}
			work.m_bReady = true;
		}
		work.m_bRefined = work.m_accumulator.m_sampleCount >= targetSamples;
		return true;
	}

}
