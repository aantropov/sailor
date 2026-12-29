#pragma once

#include <glm/common.hpp>
#include <glm/geometric.hpp>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <time.h>
#include <utility>

namespace Sailor::IOS
{
	// Sensor samples arrive independently of the game frame. Return angular
	// displacement in radians, positive right and up, separate from touch.
	class MotionInput
	{
	public:
		enum class Space { Player, Screen, Wheel };

		void SetAvailable(bool available, uint64_t stream = 0)
		{
			const std::lock_guard lock(m_mutex);
			if (stream && stream != m_generation)
			{
				return;
			}
			m_available = available;
			if (!available)
			{
				m_requested = false;
				ResetSamples();
			}
		}

		bool IsAvailable() const
		{
			const std::lock_guard lock(m_mutex);
			return m_available;
		}

		void Request(bool enabled, Space space = Space::Player, bool preview = false)
		{
			const std::lock_guard lock(m_mutex);
			const bool requested = enabled && m_available;
			if (m_requested && (!requested || preview != m_preview || space != m_space))
			{
				ResetSamples();
			}
			m_requested = requested;
			m_space = space;
			m_preview = preview;
		}

		// UIKit owns orientation and the lifetime of the Core Motion stream.
		// A new token rejects callbacks queued before pause or a screen flip.
		uint64_t Stream(bool homeOnLeft, bool captured = true)
		{
			const std::lock_guard lock(m_mutex);
			if (!m_requested || captured == m_preview)
			{
				return 0;
			}
			if (homeOnLeft != m_homeOnLeft)
			{
				m_homeOnLeft = homeOnLeft;
				ResetSamples();
			}
			return m_generation;
		}

		void Sample(uint64_t stream, double timestamp, glm::vec3 rate, glm::vec3 gravity)
		{
			const std::lock_guard lock(m_mutex);
			if (!m_requested || stream != m_generation || !std::isfinite(timestamp) || timestamp <= m_previousTime)
			{
				return;
			}
			if (!std::isfinite(glm::dot(rate, rate)) || !std::isfinite(glm::dot(gravity, gravity)))
			{
				return;
			}
			// Core Motion stays in portrait coordinates in either landscape.
			// Express both vectors about screen down, screen right and clockwise.
			const float sign = m_homeOnLeft ? 1.f : -1.f;
			const glm::vec3 axes(sign, sign, -1.f);
			auto current = Project(rate * axes, gravity * axes);
			// Attenuate hand tremor radially so slow diagonals keep their angle.
			const float speed = glm::length(current);
			current *= std::clamp((speed - .004f) / .016f, 0.f, 1.f);
			const double interval = timestamp - m_previousTime;
			if (m_previousTime >= 0.0 && interval <= .08)
			{
				m_accumulated += interval;
				if (m_accumulated > .12)
				{
					// Drop the backlog after a long frame instead of snapping the camera.
					m_delta = {};
					m_lead = {};
					m_accumulated = interval;
				}
				m_delta += (m_previousRate + current) * float(.5 * interval);
				m_interval = interval;
			}
			else
			{
				m_delta = {};
				m_lead = {};
				m_interval = 0.0;
				m_accumulated = 0.0;
			}
			m_previousTime = timestamp;
			m_previousRate = current;
		}

		glm::vec2 Consume(double frameTime = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1.e-9)
		{
			const std::lock_guard lock(m_mutex);
			m_accumulated = 0.0;
			// The sensor and renderer do not tick in lockstep. Bridge at most
			// one sensor interval, then subtract it from the next measurement.
			const double age = frameTime - m_previousTime;
			if (age >= .08)
			{
				m_lead = {};
			}
			const double advance = age >= 0.0 && age < .08 ? std::min(age, m_interval) : 0.0;
			const auto lead = m_previousRate * float(advance);
			const auto result = std::exchange(m_delta, glm::vec2(0.f)) + lead - m_lead;
			m_lead = lead;
			return result;
		}

	private:
		glm::vec2 Project(glm::vec3 rate, glm::vec3 down) const
		{
			if (m_space == Space::Wheel)
			{
				return { rate.z, rate.y };
			}
			const float gravity = glm::length(down);
			if (m_space == Space::Screen || gravity < .5f)
			{
				return { rate.x, rate.y };
			}
			down /= gravity;
			// A sideways grip makes gravity nearly parallel to screen right.
			// Ease back to the screen axes before the two axes coincide.
			const float trust = std::clamp((.86f - std::abs(down.y)) / .36f, 0.f, 1.f)
				* std::clamp(1.f + 3.f * down.x, 0.f, 1.f);
			const glm::vec3 vertical = glm::normalize(glm::mix(glm::vec3(1, 0, 0), down, trust));
			const glm::vec3 right = glm::normalize(glm::vec3(0, 1, 0) - vertical * vertical.y);
			const float yaw = glm::dot(rate, vertical);
			const float pitch = glm::dot(rate, right);
			// Preserve the size of a wrist turn slightly off vertical. A pure
			// roll must not turn the camera or introduce vertical movement.
			const float planar = glm::length(rate - right * pitch);
			const float turn = std::min(planar, std::abs(yaw) * 1.41421356f);
			return { std::copysign(turn, yaw), pitch };
		}

		void ResetSamples()
		{
			++m_generation;
			m_delta = {};
			m_lead = {};
			m_previousRate = {};
			m_interval = 0.0;
			m_previousTime = -1.0;
			m_accumulated = 0.0;
		}

		mutable std::mutex m_mutex;
		bool m_available{}, m_requested{}, m_homeOnLeft{}, m_preview{};
		Space m_space{ Space::Player };
		uint64_t m_generation{ 1 };
		double m_previousTime{ -1.0 }, m_accumulated{}, m_interval{};
		glm::vec2 m_previousRate{}, m_delta{}, m_lead{};
	};

	inline MotionInput Motion;
}
