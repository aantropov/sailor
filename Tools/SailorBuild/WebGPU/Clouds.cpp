#include "FrameGraph/CloudNoise.h"
#include <cstdio>

using namespace Sailor::Framegraph;

// Each volume starts with its edge length, followed by R8 levels down to 2³.
// The Vulkan texture uses the same mip count and trilinear filtering.
template<bool Detail>
static bool WriteVolume(std::FILE* file)
{
	constexpr uint32_t size = CloudNoise::Resolution<Detail>;
	static uint8_t voxels[size * size * size];
	for (uint32_t z = 0; z < size; ++z)
	{
		CloudNoise::GenerateSlice<Detail>(voxels + z * size * size, z);
	}
	if (std::fputc(size, file) == EOF)
	{
		return false;
	}
	for (uint32_t n = size; n > 1; n /= 2)
	{
		const auto count = n * n * n;
		if (std::fwrite(voxels, 1, count, file) != count)
		{
			return false;
		}
		// Downsample in place. Every destination lies before the next source.
		uint8_t* next = voxels;
		for (uint32_t z = 0; z < n; z += 2)
		{
			for (uint32_t y = 0; y < n; y += 2)
			{
				for (uint32_t x = 0; x < n; x += 2)
				{
					const auto* p = voxels + (z * n + y) * n + x;
					const auto* q = p + n * n;
					*next++ = uint8_t((p[0] + p[1] + p[n] + p[n + 1] + q[0] + q[1] + q[n] + q[n + 1] + 4) / 8);
				}
			}
		}
	}
	return true;
}

int main()
{
	auto* file = std::fopen("Clouds.bin.tmp", "wb");
	if (!file)
	{
		return 1;
	}
	const bool written = WriteVolume<false>(file) && WriteVolume<true>(file);
	return std::fclose(file) == 0 && written ? 0 : 1;
}
