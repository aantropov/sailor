#include "WorldChunkManifest.h"
#include <yaml-cpp/yaml.h>
#include <algorithm>
#include <cmath>
#include "Containers/Set.h"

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
					destination.Add(value);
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
			result.m_hysteresis = root["hysteresis"].as<float>();
			result.m_maxConcurrentLoads = root["maxConcurrentLoads"].as<uint32_t>(2);
			result.m_maxPublicationsPerFrame = root["maxPublicationsPerFrame"].as<uint32_t>(1);
			if (!std::isfinite(result.m_hysteresis) || result.m_hysteresis < 0.0f ||
				result.m_maxConcurrentLoads == 0 || result.m_maxConcurrentLoads > 32 ||
				result.m_maxPublicationsPerFrame == 0 || result.m_maxPublicationsPerFrame > 32)
			{
				throw std::runtime_error("invalid world chunk hysteresis or frame budgets");
			}
			if (const auto grid = root["gridCellSize"])
			{
				result.m_gridCellSize = grid.as<float>();
				if (!std::isfinite(result.m_gridCellSize) || result.m_gridCellSize <= 2.0f * result.m_hysteresis)
				{
					throw std::runtime_error("gridCellSize must be finite and greater than twice the hysteresis");
				}
#if defined(SAILOR_IOS)
				result.m_bUseNeighborProxies = true;
#endif
			}
			else
			{
				result.m_fullDistance = root["fullDistance"].as<float>();
				result.m_proxySwitchDistance = root["proxySwitchDistance"].as<float>();
				result.m_proxyDistance = root["proxyDistance"].as<float>();
				if (!std::isfinite(result.m_fullDistance) || !std::isfinite(result.m_proxyDistance) ||
					!std::isfinite(result.m_proxySwitchDistance) ||
					result.m_fullDistance <= result.m_hysteresis ||
					result.m_proxySwitchDistance <= result.m_fullDistance + result.m_hysteresis ||
					result.m_proxyDistance <= result.m_proxySwitchDistance + result.m_hysteresis)
				{
					throw std::runtime_error("invalid world chunk distances");
				}
			}
			if (!root["chunks"].IsSequence())
			{
				throw std::runtime_error("world chunk manifest requires a chunk sequence");
			}
			TSet<std::string> names;
			for (const auto& node : root["chunks"])
			{
				Chunk chunk;
				chunk.m_name = node["name"].as<std::string>();
				if (chunk.m_name.empty() || !names.Insert(chunk.m_name))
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
				result.m_chunks.Add(std::move(chunk));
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

	glm::dvec2 ObserverCell(const Manifest& manifest, const glm::vec3& observer, const glm::dvec2* previous)
	{
		const double size = manifest.m_gridCellSize;
		const double margin = manifest.m_hysteresis;
		// Hold each axis independently so crossing X cannot release Z inside its dead band.
		const auto axis = [&](double position, int index)
		{
			if (previous)
			{
				const double cell = (*previous)[index];
				if (position >= cell * size - margin && position < (cell + 1.0) * size + margin)
				{
					return cell;
				}
			}
			return std::floor(position / size);
		};
		return { axis(observer.x, 0), axis(observer.z, 1) };
	}

	EChunkDetail SelectGridDetail(const Manifest& manifest, const Chunk& chunk, const glm::dvec2& cell)
	{
		// A small boundary object belongs to one cell. A wide, indivisible mesh
		// (e.g. terrain) must remain available even far from its midpoint.
		const double size = manifest.m_gridCellSize;
		const auto gap = [size](double low, double high, double observer)
		{
			if (high - low <= size)
			{
				return std::abs(std::floor((low + high) / (2.0 * size)) - observer);
			}
			const double first = std::floor(low / size);
			const double last = std::ceil(high / size) - 1.0;
			return (std::max)({ first - observer, observer - last, 0.0 });
		};
		const double ring = (std::max)(gap(chunk.m_min.x, chunk.m_max.x, cell.x),
			gap(chunk.m_min.z, chunk.m_max.z, cell.y));
		if (ring == 0.0)
		{
			return EChunkDetail::Full;
		}
		if (ring == 1.0)
		{
			return manifest.m_bUseNeighborProxies ? EChunkDetail::Proxy : EChunkDetail::Full;
		}
		return ring == 2.0 ? EChunkDetail::ProxyFar : EChunkDetail::Unloaded;
	}

	EChunkDetail SelectDetail(const Manifest& manifest, const Chunk& chunk,
		const glm::vec3& position, EChunkDetail resident)
	{
		if (manifest.m_gridCellSize > 0.0f)
		{
			return SelectGridDetail(manifest, chunk, ObserverCell(manifest, position, nullptr));
		}
		return SelectDetail(manifest, DistanceToChunk(chunk, position), resident);
	}

	float DistanceToChunk(const Chunk& chunk, const glm::vec3& position)
	{
		const float x = (std::max)({ chunk.m_min.x - position.x, 0.0f, position.x - chunk.m_max.x });
		const float y = (std::max)({ chunk.m_min.y - position.y, 0.0f, position.y - chunk.m_max.y });
		const float z = (std::max)({ chunk.m_min.z - position.z, 0.0f, position.z - chunk.m_max.z });
		return std::hypot(x, y, z);
	}

	EChunkDetail SelectDetail(const Manifest& manifest, float distance, EChunkDetail resident)
	{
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
