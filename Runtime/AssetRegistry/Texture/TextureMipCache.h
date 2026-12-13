#pragma once

#include "TextureStreaming.h"
#include <filesystem>

namespace Sailor::TextureStreaming
{
	// Width and height always describe mip zero. Only the requested level is
	// staged for upload; the driver generates the lower levels on the GPU.
	struct Image
	{
		TVector<uint8_t> m_pixels;
		int32_t m_width = 0;
		int32_t m_height = 0;
		uint32_t m_mipLevels = 1;
		uint32_t m_mip = 0;
	};

	struct MipCache
	{
		std::filesystem::path m_path;
		uint64_t m_revision = 0;
		bool m_srgb = false;
		uint32_t m_previewSize = PreviewSize;

		SAILOR_API bool Read(uint32_t requestedMip, Image& out) const;
		SAILOR_API bool Prepare(uint32_t requestedMip, Image& image) const;
	};
}
