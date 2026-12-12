#pragma once

#include "Math/Math.h"
#include "Math/Noise.h"

namespace Sailor::Framegraph::CloudNoise
{
	template<bool Detail>
	inline constexpr uint32_t Resolution = Detail ? 32u : 128u;

	// The desktop background task and offline WebGPU export sample the same
	// periodic field. Generate one slice so the task can stop between slices.
	template<bool Detail>
	void GenerateSlice(uint8_t* destination, uint32_t z)
	{
		constexpr uint32_t size = Resolution<Detail>;
		constexpr float offset = Detail ? 0.0f : 0.5f;
		for (uint32_t y = 0; y < size; ++y)
		{
			for (uint32_t x = 0; x < size; ++x)
			{
				const vec3 uv = (vec3(x, y, z) + offset) / float(size);
				const float perlin = (Math::fBmTiledPerlin(uv * 5.0f, 4, 5) + 1.0f) * 0.5f;
				const float mid = Math::fBmTiledWorley(uv * 10.0f, 4, 10) * 0.25f;
				const float high = Math::fBmTiledWorley(uv * 15.0f, 4, 15) * 0.125f;
				float noise;
				if constexpr (Detail)
				{
					noise = perlin * 0.625f + mid + high;
				}
				else
				{
					const float low = Math::fBmTiledWorley(uv * 5.0f, 4, 5) * 0.625f;
					noise = Math::Remap(perlin, low + mid + high - 1.0f, 1.0f, 0.0f, 1.0f);
				}
				*destination++ = uint8_t(noise * 255.0f);
			}
		}
	}
}
