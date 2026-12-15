#pragma once

#include "Landscape/LandscapeInternal.h"

namespace Sailor::Web
{
	struct TerrainChunk
	{
		TVector<RHI::VertexP3N3T3B3UV2C4> vertices;
		TVector<uint32_t> indices;
		TVector<uint32_t> first;
		TVector<uint32_t> counts;
		uint32_t revision = 0;
		TSet<size_t> residents;
	};

	struct TerrainMesh
	{
		const TerrainChunk* chunk;
		uint32_t material;
		Math::AABB bounds;
		const TVector<float>* distances;
	};

	struct Terrain
	{
		LandscapeInternal::LandscapeCpuTexture height;
		TVector<LandscapeInternal::LandscapeCpuTexture> masks;
		TVector<uint32_t> sources;
		TVector<TerrainChunk> chunks;
		glm::mat4 transform{ 1.0f };
		uint32_t material = UINT32_MAX;
	};
}
