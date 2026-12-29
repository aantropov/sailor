#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>

namespace Sailor::IOS::PlayerProfile
{
	inline bool Enabled()
	{
		static const bool enabled = std::getenv("SAILOR_IOS_PROFILE") != nullptr;
		return enabled;
	}

	using Clock = std::chrono::steady_clock;
	struct Sample
	{
		double total = 0.0;
		double peak = 0.0;
		uint32_t count = 0;

		void Record(Clock::time_point start)
		{
			const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
			total += ms;
			peak = std::max(peak, ms);
			++count;
		}
	};

	// Only the engine main thread records and consumes these counters.
	struct Window
	{
		Sample cpu, tasks, chunks;
		uint32_t changes = 0, published = 0, unloaded = 0, queued = 0;
	};
	inline thread_local Window current;
	inline std::atomic<uint32_t> astcReads{ 0 }, sourceDecodes{ 0 };
	inline std::atomic<uint64_t> astcBytes{ 0 };

	// Count the indexed triangle lists before any GPU-side culling. The
	// render and engine threads can finish their sampling windows separately.
	struct Geometry
	{
		std::atomic<uint64_t> triangles{ 0 };
		std::atomic<uint32_t> packets{ 0 };

		template<typename TPacket>
		void Record(const TPacket& packet)
		{
			uint64_t total = 0;
			for (const auto& draw : packet.m_indirectCommands)
			{
				total += uint64_t(draw.m_indexCount / 3u) * draw.m_instanceCount;
			}
			triangles.fetch_add(total, std::memory_order_relaxed);
			packets.fetch_add(1, std::memory_order_relaxed);
		}

		double TakeMillions()
		{
			return double(triangles.exchange(0, std::memory_order_relaxed)) / 1e6;
		}
	};
	inline Geometry opaque, depth, shadowBase, shadowAppend, shadowOverlay;
	inline std::atomic<uint32_t> shadowReuse{ 0 };
}
