#pragma once

#include "TextureImporter.h"
#include "TextureMipCache.h"

namespace Sailor::TextureStreaming
{
	struct Resident final : State
	{
		TextureImporter::CpuDecodeRequest m_source;
		RHI::ETextureFormat m_format{};
		RHI::ETextureFiltration m_filtration{};
		RHI::ETextureClamping m_clamping{};
		RHI::ESamplerReductionMode m_reduction{};
		Tasks::TaskPtr<RHI::RHITexturePtr> m_upload;
		uint32_t m_pendingMip = NoMip;
		double m_retryAt = 0.0;
	};

	struct Controller
	{
		static TUniquePtr<Controller> Create();
		uint64_t ChooseMips();
		void PrepareUploads();

		Stats m_stats;
		std::atomic<uint32_t> m_previewSize{ PreviewSize };
		double m_time = 0.0;
		double m_nextSample = 0.0;
		bool m_bSampled = false;
		bool m_bTrimming = false;
		TVector<uint32_t> m_demand;
		TVector<uint8_t> m_shadowDemand;
		TVector<TSharedPtr<Resident>> m_active;
		TVector<State*> m_plan;
		TVector<RHI::RHITexturePtr> m_retiring;
	};
}
