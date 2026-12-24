#pragma once

#include "Containers/Hash.h"

namespace Sailor::RHI::RenderQueue
{
	// RenderState and scene records store size_t tags. String hashes are 64 bit even on wasm32.
	inline constexpr size_t Opaque = static_cast<size_t>(HashString("Opaque"));
	inline constexpr size_t Masked = static_cast<size_t>(HashString("Masked"));
	inline constexpr size_t Transparent = static_cast<size_t>(HashString("Transparent"));
	inline constexpr size_t OpaqueAndMasked = static_cast<size_t>(HashString("OpaqueAndMasked"));

	inline constexpr bool Matches(size_t queue, size_t materialTag)
	{
		return queue == OpaqueAndMasked ?
			(materialTag == Opaque || materialTag == Masked) : materialTag == queue;
	}
}
