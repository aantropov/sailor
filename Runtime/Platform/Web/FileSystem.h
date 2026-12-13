#pragma once

#include <yaml-cpp/yaml.h>

namespace Sailor::Web
{
	void MountFiles(const YAML::Node& files, const uint8_t* bytes, size_t size);
}
