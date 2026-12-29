#pragma once

#include "Core/Defines.h"
#include "Containers/Containers.h"
#include "RHI/Types.h"
#include <cstdint>
#include <algorithm>
#include <bit>

namespace Sailor::TextureStreaming
{
	inline constexpr uint32_t NoMip = UINT32_MAX;
	inline constexpr uint32_t PreviewSize = 128;
	inline constexpr double IdleSeconds = 2.0;

	inline uint32_t PreviewMip(uint32_t longEdge, uint32_t size = PreviewSize)
	{
		return std::bit_width(longEdge / (size + 1u));
	}

	struct Stats
	{
		uint64_t m_budgetBytes = 0;
		uint64_t m_effectiveBudgetBytes = 0;
		uint64_t m_hysteresisBytes = 0;
		uint64_t m_pinnedBytes = 0;
		uint64_t m_residentBytes = 0;
		uint64_t m_pendingBytes = 0;
		uint64_t m_retiringBytes = 0;
		uint64_t m_shadowOnlyBytes = 0;
		uint32_t m_visible = 0;
		uint32_t m_shadowOnly = 0;
		uint32_t m_resident = 0;
		uint32_t m_pending = 0;
		uint32_t m_promotions = 0;
		uint32_t m_demotions = 0;
		uint32_t m_evictions = 0;
		uint32_t m_failures = 0;
		uint32_t m_memoryWarnings = 0;
	};

	SAILOR_API void UpdateBudget(Stats& stats, double now, double& nextRecovery, bool memoryWarning,
		uint64_t processHeadroom = UINT64_MAX);

	// Mip zero is the original image. A resident mip includes the entire tail.
	struct State
	{
		uint32_t m_slot = 0;
		uint32_t m_width = 0;
		uint32_t m_height = 0;
		uint32_t m_residentMip = NoMip;
		uint64_t m_residentBytes = 0;
		uint32_t m_pixels = 0;
		double m_lastSeen = -1.0;
		uint32_t m_targetMip = NoMip;
		bool m_bShadowOnly = false;
		bool m_bCanEvict = false;
		// Driver padding varies by mip. Remember it when comparing a discarded
		// level with a resident one or the decision can reverse on every frame.
		uint64_t m_measuredBytes[32]{};
		// Cooked packages may stop at a preview instead of providing every mip.
		uint32_t m_lastMip = 31u;
		RHI::ETextureFormat m_format{};
		uint32_t Preview(uint32_t edge = PreviewSize) const
		{
			return (std::min)(m_lastMip, PreviewMip((std::max)(m_width, m_height), edge));
		}

		SAILOR_API void SetResident(uint32_t mip, uint64_t bytes);
		SAILOR_API uint32_t MipForSize(uint32_t pixels) const;
		SAILOR_API uint64_t Bytes(uint32_t mip) const;
		SAILOR_API uint32_t NextMip() const;
	};

	SAILOR_API void Plan(TVector<State*>& textures, uint64_t budgetBytes, uint64_t hysteresisBytes,
		double now, bool& trimming, bool keepUnderBudget = false);
}
