#pragma once
#include "Core/Defines.h"
#include <string>
#include <iosfwd>

namespace Sailor
{
	class WorldPrefab;

	// Inspect asset use without creating a world or running any gameplay code.
	SAILOR_API void CollectWorldDependencies(const WorldPrefab& level,
		std::string (*readSource)(const std::string&), std::ostream& output);
}
