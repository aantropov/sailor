#pragma once

#include "Landscape/LandscapeInternal.h"

namespace Sailor::Web
{
	struct TerrainMesh
	{
		const uint8_t* bytes;
		uint32_t length;
		uint32_t vertexBytes;
		const uint32_t* first;
		const uint32_t* counts;
		uint32_t material;
		uint32_t revision;
		glm::vec4 sphere;
		uint32_t levels;
	};
	static_assert(sizeof(TerrainMesh) == 12 * sizeof(uint32_t));

	struct TerrainChunk
	{
		TVector<uint8_t> bytes;
		TVector<uint32_t> first;
		TVector<uint32_t> counts;
		uint32_t vertexBytes = 0;
		uint32_t revision = 0;
		TSet<size_t> residents;
		Math::AABB bounds;
		size_t slot = 0;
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
