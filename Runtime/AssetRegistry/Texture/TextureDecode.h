#pragma once

#include "Containers/Vector.h"
#include <cstring>
#include <stb_image.h>

namespace Sailor
{
	inline bool DecodeTextureBytes(const uint8_t* bytes, int size, bool floatingPoint,
		TVector<uint8_t>& decodedData, int32_t& width, int32_t& height)
	{
		int channels = 0;
		if (floatingPoint && stbi_is_16_bit_from_memory(bytes, size) &&
			stbi_info_from_memory(bytes, size, &width, &height, &channels) && channels == STBI_grey)
		{
			// A linear height field must keep the low byte. stb's LDR-to-float
			// conversion otherwise reads eight bits and applies a color gamma.
			auto* samples = stbi_load_16_from_memory(bytes, size, &width, &height, &channels, STBI_grey);
			if (!samples)
			{
				return false;
			}
			const size_t pixelCount = static_cast<size_t>(width) * height;
			decodedData.Resize(pixelCount * 4u * sizeof(float));
			for (size_t index = 0; index < pixelCount; ++index)
			{
				const float value = static_cast<float>(samples[index]) / 65535.0f;
				const float rgba[] = { value, value, value, 1.0f };
				memcpy(decodedData.GetData() + index * sizeof(rgba), rgba, sizeof(rgba));
			}
			stbi_image_free(samples);
		}
		else
		{
			void* pixels = floatingPoint ?
				static_cast<void*>(stbi_loadf_from_memory(bytes, size, &width, &height, &channels, STBI_rgb_alpha)) :
				static_cast<void*>(stbi_load_from_memory(bytes, size, &width, &height, &channels, STBI_rgb_alpha));
			if (!pixels)
			{
				return false;
			}
			const size_t bytesPerPixel = 4u * (floatingPoint ? sizeof(float) : sizeof(stbi_uc));
			const size_t byteCount = static_cast<size_t>(width) * height * bytesPerPixel;
			decodedData.Resize(byteCount);
			memcpy(decodedData.GetData(), pixels, byteCount);
			stbi_image_free(pixels);
		}
		return true;
	}
}
