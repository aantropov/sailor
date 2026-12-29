#pragma once

#include "Sailor.h"
#include "AssetRegistry/FileId.h"
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <string>
#include "Containers/Vector.h"

namespace Sailor::WorldStreaming
{
	enum class EChunkDetail : uint8_t
	{
		Unloaded,
		Proxy,
		Full,
		ProxyFar
	};

	struct ChunkRepresentation final
	{
		FileId m_world;
		TVector<FileId> m_models;
		TVector<FileId> m_materials;
	};

	struct Chunk final
	{
		std::string m_name;
		glm::vec3 m_min{};
		glm::vec3 m_max{};
		ChunkRepresentation m_full;
		ChunkRepresentation m_proxy;
		ChunkRepresentation m_proxyFar;
	};

	struct Manifest final
	{
		float m_fullDistance = 256.0f;
		float m_proxySwitchDistance = 768.0f;
		float m_proxyDistance = 1600.0f;
		float m_hysteresis = 48.0f;
		uint32_t m_maxConcurrentLoads = 2;
		uint32_t m_maxPublicationsPerFrame = 1;
		// Positive values select square XZ rings in place of distance and view selection.
		float m_gridCellSize = 0.0f;
		bool m_bUseNeighborProxies = false;
		TVector<Chunk> m_chunks;
	};

	SAILOR_API bool ParseManifest(std::string_view text, Manifest& outManifest, std::string& diagnostic);
	SAILOR_API float DistanceToChunk(const Chunk& chunk, const glm::vec3& position);
	SAILOR_API EChunkDetail SelectDetail(const Manifest& manifest, float distance, EChunkDetail resident);
	SAILOR_API EChunkDetail SelectDetail(const Manifest& manifest, const Chunk& chunk,
		const glm::vec3& position, EChunkDetail resident);
	glm::dvec2 ObserverCell(const Manifest& manifest, const glm::vec3& observer, const glm::dvec2* previous);
	EChunkDetail SelectGridDetail(const Manifest& manifest, const Chunk& chunk, const glm::dvec2& cell);
}
