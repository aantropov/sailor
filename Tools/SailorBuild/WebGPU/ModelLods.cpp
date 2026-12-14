#include <emscripten.h>
#include <meshoptimizer.h>
#include <algorithm>
#include <cstdint>

// Same error and border policy as ModelLodGeneration::Build. The WebGPU
// index ranges share the original attributes, including joints and weights.
extern "C" EMSCRIPTEN_KEEPALIVE size_t SailorSimplify(uint32_t* result, const uint32_t* indices,
	size_t count, const float* data, size_t vertices, size_t stride, float ratio)
{
	const size_t target = (std::max)(size_t{ 3 }, static_cast<size_t>(count * ratio) / 3 * 3);
	if (count <= target)
	{
		return 0;
	}
	// Both RHI vertex formats begin with a two-float UV followed by position.
	const size_t size = meshopt_simplify(result, indices, count, data + 2, vertices, stride, target,
		0.01f, meshopt_SimplifyLockBorder);
	if (size < 3 || size >= count)
	{
		return 0;
	}
	meshopt_optimizeVertexCache(result, result, size, vertices);
	return size;
}
