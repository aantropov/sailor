#pragma once

#include "WorldChunkManifest.h"
#include "Engine/Types.h"
#include <memory>

namespace Sailor::WorldStreaming
{
	struct Statistics final
	{
		uint32_t m_fullChunks = 0;
		uint32_t m_proxyChunks = 0;
		uint32_t m_farProxyChunks = 0;
		uint32_t m_pendingChunks = 0;
		uint32_t m_liveRoots = 0;
		uint64_t m_publications = 0;
		uint64_t m_unloads = 0;
		uint64_t m_evictedModels = 0;
	};

	// Update and Clear are world mutations and must run on the world's owning
	// Main thread. Importers prepare CPU data asynchronously and queue RHI work.
	class WorldChunkStreamer final
	{
	public:
		SAILOR_API explicit WorldChunkStreamer(WorldPtr world);
		SAILOR_API ~WorldChunkStreamer();
		WorldChunkStreamer(const WorldChunkStreamer&) = delete;
		WorldChunkStreamer& operator=(const WorldChunkStreamer&) = delete;
		SAILOR_API void SetManifest(Manifest manifest);
		SAILOR_API void Update(const glm::vec3& observer);
		SAILOR_API void Clear();
		SAILOR_API Statistics GetStatistics() const;
		SAILOR_API const std::string& GetDiagnostic() const;

	private:
		struct State;
		std::unique_ptr<State> m_state;
	};
}
