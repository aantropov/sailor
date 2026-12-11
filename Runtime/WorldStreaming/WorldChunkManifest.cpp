#include "WorldChunkManifest.h"
#include <yaml-cpp/yaml.h>
#include <algorithm>
#include <cmath>
#include <set>

namespace Sailor::WorldStreaming
{
	namespace
	{
		glm::vec3 ReadVector(const YAML::Node& node)
		{
			if (!node.IsSequence() || node.size() != 3)
			{
				throw std::runtime_error("chunk bounds require three coordinates");
			}
			glm::vec3 value(node[0].as<float>(), node[1].as<float>(), node[2].as<float>());
			if (!std::isfinite(value.x) || !std::isfinite(value.y) || !std::isfinite(value.z))
			{
				throw std::runtime_error("chunk bounds must be finite");
			}
			return value;
		}

		ChunkRepresentation ReadRepresentation(const YAML::Node& node)
		{
			ChunkRepresentation result;
			result.m_world = FileId(node["world"].as<std::string>());
			if (!result.m_world)
			{
				throw std::runtime_error("chunk representation requires a world asset id");
			}
			for (const auto* field : { "models", "materials" })
			{
				const auto ids = node[field];
				if (!ids.IsSequence() || ids.size() == 0)
				{
					throw std::runtime_error("chunk representation requires model and material dependencies");
				}
				auto& destination = std::string_view(field) == "models" ? result.m_models : result.m_materials;
				for (const auto& id : ids)
				{
					FileId value(id.as<std::string>());
					if (!value)
					{
						throw std::runtime_error("invalid chunk dependency asset id");
					}
					destination.push_back(value);
				}
			}
			return result;
		}
	}

	bool ParseManifest(std::string_view text, Manifest& outManifest, std::string& diagnostic)
	{
		try
		{
			Manifest result;
			const auto root = YAML::Load(std::string(text));
			if (root["version"].as<uint32_t>() != 1u)
			{
				throw std::runtime_error("unsupported world chunk manifest version");
			}
			result.m_fullDistance = root["fullDistance"].as<float>();
			result.m_proxySwitchDistance = root["proxySwitchDistance"].as<float>();
			result.m_proxyDistance = root["proxyDistance"].as<float>();
			result.m_hysteresis = root["hysteresis"].as<float>();
			result.m_maxConcurrentLoads = root["maxConcurrentLoads"].as<uint32_t>(2);
			result.m_maxPublicationsPerFrame = root["maxPublicationsPerFrame"].as<uint32_t>(1);
			if (!std::isfinite(result.m_fullDistance) || !std::isfinite(result.m_proxyDistance) ||
				!std::isfinite(result.m_proxySwitchDistance) ||
				!std::isfinite(result.m_hysteresis) || result.m_hysteresis < 0.0f ||
				result.m_fullDistance <= result.m_hysteresis ||
				result.m_proxySwitchDistance <= result.m_fullDistance + result.m_hysteresis ||
				result.m_proxyDistance <= result.m_proxySwitchDistance + result.m_hysteresis ||
				result.m_maxConcurrentLoads == 0 || result.m_maxConcurrentLoads > 32 ||
				result.m_maxPublicationsPerFrame == 0 || result.m_maxPublicationsPerFrame > 32)
			{
				throw std::runtime_error("invalid world chunk distances or frame budgets");
			}
			if (!root["chunks"].IsSequence())
			{
				throw std::runtime_error("world chunk manifest requires a chunk sequence");
			}
			std::set<std::string> names;
			for (const auto& node : root["chunks"])
			{
				Chunk chunk;
				chunk.m_name = node["name"].as<std::string>();
				if (chunk.m_name.empty() || !names.insert(chunk.m_name).second)
				{
					throw std::runtime_error("world chunk names must be nonempty and unique");
				}
				chunk.m_min = ReadVector(node["min"]);
				chunk.m_max = ReadVector(node["max"]);
				if (glm::any(glm::greaterThan(chunk.m_min, chunk.m_max)))
				{
					throw std::runtime_error("inverted world chunk bounds");
				}
				chunk.m_full = ReadRepresentation(node["full"]);
				chunk.m_proxy = ReadRepresentation(node["proxy"]);
				chunk.m_proxyFar = ReadRepresentation(node["proxyFar"]);
				if (chunk.m_full.m_world == chunk.m_proxy.m_world || chunk.m_full.m_world == chunk.m_proxyFar.m_world ||
					chunk.m_proxy.m_world == chunk.m_proxyFar.m_world)
				{
					throw std::runtime_error("full and proxy representations must be distinct world assets");
				}
				result.m_chunks.push_back(std::move(chunk));
			}
			outManifest = std::move(result);
			diagnostic.clear();
			return true;
		}
		catch (const std::exception& error)
		{
			diagnostic = error.what();
			return false;
		}
	}

	float DistanceToChunk(const Chunk& chunk, const glm::vec3& position)
	{
		const float x = (std::max)({ chunk.m_min.x - position.x, 0.0f, position.x - chunk.m_max.x });
		const float z = (std::max)({ chunk.m_min.z - position.z, 0.0f, position.z - chunk.m_max.z });
		return std::hypot(x, z);
	}

	EChunkDetail SelectDetail(const Manifest& manifest, const Chunk& chunk,
		const glm::vec3& position, EChunkDetail resident)
	{
		const float distance = DistanceToChunk(chunk, position);
		const float fullLimit = manifest.m_fullDistance +
			(resident == EChunkDetail::Full ? manifest.m_hysteresis : 0.0f);
		if (distance <= fullLimit)
		{
			return EChunkDetail::Full;
		}
		const float proxyLimit = manifest.m_proxyDistance +
			(resident != EChunkDetail::Unloaded ? manifest.m_hysteresis : 0.0f);
		if (distance > proxyLimit)
		{
			return EChunkDetail::Unloaded;
		}
		const float proxySwitch = manifest.m_proxySwitchDistance +
			(resident == EChunkDetail::Proxy ? manifest.m_hysteresis : 0.0f);
		return distance <= proxySwitch ? EChunkDetail::Proxy : EChunkDetail::ProxyFar;
	}
}
