#include <meshoptimizer.h>
#include <algorithm>
#include <cstddef>

#if defined(_WIN32)
#define CHUNK_EXPORT __declspec(dllexport)
#else
#define CHUNK_EXPORT __attribute__((visibility("default")))
#endif

// Offline preparation only. Attributes are interleaved normal3, uv2, color4.
// Preserve mesh borders so adjacent material surfaces cannot open cracks.
extern "C" CHUNK_EXPORT size_t SailorSimplifyChunk(unsigned int* destination,
	const unsigned int* indices, size_t indexCount, const float* vertices,
	size_t vertexCount, size_t vertexStride, size_t targetIndexCount, float error)
{
	const float weights[] = { 0.2f, 0.2f, 0.2f, 0.1f, 0.1f, 0.1f, 0.1f, 0.1f, 0.1f };
	return meshopt_simplifyWithAttributes(destination, indices, indexCount,
		vertices, vertexCount, vertexStride, vertices + 3, vertexStride,
		weights, 9, nullptr, (std::max)(size_t{3}, targetIndexCount / 3 * 3),
		error, meshopt_SimplifyLockBorder, nullptr);
}
