#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>

namespace Sailor::Physics
{
	// Owner-thread admission policy. The caller retains pending impacts and final
	// poses, and releases Jolt bodies only between simulation steps.
	class RagdollSimulationBudget final
	{
	public:
		struct State
		{
			bool m_simulated = false;
			bool m_sleeping = false;
			float m_simulatedSeconds = 0.0f;
		};

		static constexpr size_t NoCandidate = (std::numeric_limits<size_t>::max)();

		explicit constexpr RagdollSimulationBudget(uint32_t maxBodies, float minimumSimulationSeconds = 1.0f) :
			m_maxBodies(maxBodies), m_minimumSimulationSeconds(minimumSimulationSeconds)
		{}

		constexpr bool CanAdmit(uint32_t activeBodies, uint32_t requestedBodies) const
		{
			return requestedBodies > 0u && activeBodies <= m_maxBodies &&
				requestedBodies <= m_maxBodies - activeBodies;
		}

		// Prefer sleeping bodies; otherwise preserve each new fall for the minimum
		// simulation interval. Stable input order makes equal-age selection repeatable.
		template<typename ReadState>
		size_t SelectReleaseCandidate(size_t count, ReadState&& readState) const
		{
			size_t candidate = NoCandidate;
			float oldestSeconds = m_minimumSimulationSeconds;
			for (size_t index = 0; index < count; ++index)
			{
				const State state = readState(index);
				if (!state.m_simulated)
				{
					continue;
				}
				if (state.m_sleeping)
				{
					return index;
				}
				if (state.m_simulatedSeconds >= m_minimumSimulationSeconds &&
					(candidate == NoCandidate || state.m_simulatedSeconds > oldestSeconds))
				{
					candidate = index;
					oldestSeconds = state.m_simulatedSeconds;
				}
			}
			return candidate;
		}

	private:
		uint32_t m_maxBodies;
		float m_minimumSimulationSeconds;
	};
}
