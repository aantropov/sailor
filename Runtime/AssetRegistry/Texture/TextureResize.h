#pragma once
#define STB_IMAGE_RESIZE_IMPLEMENTATION
#define STB_IMAGE_RESIZE_STATIC
#include <stb_image_resize2.h>

namespace Sailor::TextureStreaming
{
	inline bool ResizeMip(const uint8_t* src, int width, int height, uint8_t* dst, bool srgb)
	{
		const auto resize = srgb ? stbir_resize_uint8_srgb : stbir_resize_uint8_linear;
		return resize(src, width, height, 0, dst, (std::max)(1, width / 2), (std::max)(1, height / 2), 0,
			srgb ? STBIR_RGBA_NO_AW : STBIR_4CHANNEL) != nullptr;
	}
}
