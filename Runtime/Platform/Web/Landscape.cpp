#include "ECS/LandscapeECS.h"
#include "ECS/TransformECS.h"
#include "Engine/GameObject.h"
#include "Settings/GraphicsSettings.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#include "AssetRegistry/Texture/TextureDecode.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>

using namespace Sailor;
using namespace Sailor::LandscapeInternal;

namespace
{
	struct Vertex
	{
		glm::vec3 position;
		glm::vec3 normal;
		glm::vec2 uv;
		glm::vec4 color;
		glm::vec3 tangent;
		glm::vec3 bitangent;
	};
	static_assert(sizeof(Vertex) == 72);

	void Pack(Web::TerrainChunk& target, LandscapeChunkCpuData& cpu)
	{
		target.first = std::move(cpu.m_lodFirstIndices);
		target.counts = std::move(cpu.m_lodIndexCounts);
		target.vertexBytes = cpu.m_vertices.Num() * sizeof(Vertex);
		target.bytes.Resize(target.vertexBytes + cpu.m_indices.Num() * sizeof(uint32_t));
		auto* out = target.bytes.GetData();
		for (const auto& v : cpu.m_vertices)
		{
			const Vertex vertex{ v.m_position, v.m_normal, v.m_texcoord, v.m_color, v.m_tangent, v.m_bitangent };
			std::memcpy(out, &vertex, sizeof(vertex));
			out += sizeof(vertex);
		}
		std::memcpy(out, cpu.m_indices.GetData(), cpu.m_indices.Num() * sizeof(uint32_t));
	}
}

void LandscapeECS::Configure(size_t index, const YAML::Node& record, const uint8_t* bytes, size_t size)
{
	auto copy = [&](const YAML::Node& item, size_t length, TVector<uint8_t>& dest)
	{
		const size_t offset = item["offset"].as<size_t>();
		if (offset > size || length > size - offset)
		{
			throw std::runtime_error("Invalid landscape data range.");
		}
		dest.Resize(length);
		std::memcpy(dest.GetData(), bytes + offset, length);
	};
	auto texture = [&](const YAML::Node& item)
	{
		LandscapeCpuTexture result;
		if (item && item["offset"])
		{
			const size_t offset = item["offset"].as<size_t>();
			const size_t length = item["length"].as<size_t>();
			result.m_bFloat = item["float"].as<bool>();
			auto pixels = TSharedPtr<TextureImporter::ByteCode>::Make();
			if (offset > size || !length || length > size - offset || length > INT32_MAX ||
				!DecodeTextureBytes(bytes + offset, static_cast<int>(length), result.m_bFloat, *pixels, result.m_width, result.m_height))
			{
				throw std::runtime_error("Invalid landscape texture.");
			}
			result.m_pixels = pixels;
		}
		return result;
	};
	m_terrain.Resize(m_components.Num());
	auto& terrain = m_terrain[index];
	terrain.material = record["material"].as<uint32_t>();
	terrain.height = texture(record["height"]);
	for (const auto& mask : record["masks"])
	{
		terrain.masks.Add(texture(mask));
	}
	for (const auto& source : record["sources"])
	{
		terrain.sources.Add(source.as<uint32_t>());
	}
	auto& data = m_components[index];
	if (record["length"])
	{
		TVector<uint8_t> vegetation;
		copy(record, record["length"].as<size_t>(), vegetation);
		std::string error;
		if (!data.m_vegetationAssetData.LoadBytes(vegetation, error))
		{
			throw std::runtime_error(error);
		}
		data.m_bVegetationAssetLoaded = true;
		data.m_bReloadVegetationAsset = false;
		if (!IsVegetationAssetCompatible(data))
		{
			throw std::runtime_error("Landscape vegetation does not match the terrain.");
		}
	}
}

void LandscapeECS::Tick(float)
{
	for (size_t i = 0; i < m_terrain.Num(); ++i)
	{
		auto& terrain = m_terrain[i];
		if (!IsComponentRegistered(i) || terrain.material == UINT32_MAX)
		{
			continue;
		}
		auto& data = m_components[i];
		auto* owner = static_cast<GameObject*>(data.GetOwner().GetRawPtr());
		const auto& matrix = owner->GetTransformComponent().GetCachedWorldMatrix();
		const auto transform = Math::Transform::FromMatrix(matrix);
		const bool rebuild = data.m_bRebuildAllChunks || !data.m_dirtyVegetationProfiles.IsEmpty() ||
			data.m_bIsVegetationCollisionDirty || glm::vec3(transform.m_scale) != data.m_physicsScale;
		if (rebuild)
		{
			DestroyPhysicsBodies(data);
			data.m_physicsScale = transform.m_scale;
			data.m_chunks.Resize(data.m_chunksX * data.m_chunksZ);
			terrain.chunks.Resize(data.m_chunks.Num());
		}
		else if (terrain.transform != matrix)
		{
			UpdatePhysicsTransform(data, transform);
		}
		terrain.transform = matrix;
		if (!rebuild && data.m_dirtyChunks.IsEmpty())
		{
			continue;
		}
		for (uint32_t j = 0; j < data.m_chunks.Num(); ++j)
		{
			if (!rebuild && !data.m_dirtyChunks.Contains(j))
			{
				continue;
			}
			auto& chunk = data.m_chunks[j];
			DestroyChunkPhysicsBodies(data, chunk);
			chunk.m_chunkX = j % data.m_chunksX;
			chunk.m_chunkZ = j / data.m_chunksX;
			auto cpu = BuildChunk(data, terrain.height, terrain.masks, chunk.m_chunkX, chunk.m_chunkZ);
			chunk.m_localBounds = cpu.m_localBounds;
			chunk.m_heightResolution = data.m_chunkResolution;
			const size_t row = data.m_chunkResolution + 1;
			chunk.m_heightSamples.Resize(row * row);
			TVector<glm::vec3> vertices;
			vertices.Resize(row * row);
			for (size_t k = 0; k < vertices.Num(); ++k)
			{
				vertices[k] = cpu.m_vertices[k].m_position;
				chunk.m_heightSamples[k] = vertices[k].y;
			}
			chunk.m_bakeVegetation = std::move(cpu.m_vegetation);
			CreateChunkPhysicsBodies(data, chunk, vertices, cpu.m_collisionIndices, transform);
			Pack(terrain.chunks[j], cpu);
			terrain.chunks[j].revision = ++m_webRevision;
		}
		++data.m_buildRevision;
		data.m_bRebuildAllChunks = data.m_bIsVegetationCollisionDirty = false;
		data.m_dirtyChunks.Clear();
		data.m_dirtyVegetationProfiles.Clear();
	}
}

const TVector<Web::TerrainMesh>& LandscapeECS::Collect(const glm::vec3& camera, uint32_t sourceBase,
	TVector<uint32_t>& sources, TVector<glm::mat4>& transforms)
{
	m_meshes.Clear(false);
	m_grassCandidatesScratch.Clear(false);
	m_cameraPositionsScratch.Clear(false);
	m_cameraPositionsScratch.Add(camera);
	const auto& settings = App::GetActiveGraphicsSettings();
	auto append = [&](size_t i, size_t p, const glm::mat4& local, float cullScale, float shadowScale)
	{
		const auto& terrain = m_terrain[i];
		if (p >= terrain.sources.Num() || terrain.sources[p] == UINT32_MAX)
		{
			return;
		}
		const auto& profile = m_components[i].m_vegetationProfiles[p].m_settings;
		const auto matrix = terrain.transform * local;
		const float distance = glm::distance(camera, glm::vec3(matrix[3]));
		if (profile.m_cullDistance > 0.0f && distance > profile.m_cullDistance * cullScale)
		{
			return;
		}
		const bool shadow = profile.m_shadowMode == ELandscapeVegetationShadowMode::All ||
			(profile.m_shadowMode == ELandscapeVegetationShadowMode::NearOnly && distance <= profile.m_shadowDistance * shadowScale);
		// Near-only vegetation enters and leaves the moving layer as the viewer
		// approaches. Its distance cutoff must not invalidate static buildings.
		const bool transient = profile.m_residency == ELandscapeVegetationResidency::Grass ||
			profile.m_shadowMode == ELandscapeVegetationShadowMode::NearOnly;
		sources.Add(terrain.sources[p] | (!shadow ? 0x80000000u : transient ? 0x40000000u : 0u));
		transforms.Add(matrix);
	};
	for (size_t i = 0; i < m_terrain.Num(); ++i)
	{
		if (!IsComponentRegistered(i) || m_terrain[i].material == UINT32_MAX)
		{
			continue;
		}
		auto& terrain = m_terrain[i];
		auto& data = m_components[i];
		data.m_activeGrassInstances = 0;
		const auto local = glm::vec3(glm::inverse(terrain.transform) * glm::vec4(camera, 1.0f));
		const int x = int(std::floor(local.x / data.m_chunkSize + data.m_chunksX * .5f));
		const int z = int(std::floor(local.z / data.m_chunkSize + data.m_chunksZ * .5f));
		for (size_t j = 0; j < data.m_chunks.Num(); ++j)
		{
			auto& part = terrain.chunks[j];
			const auto& chunk = data.m_chunks[j];
			part.slot = sources.Num();
			part.bounds = chunk.m_localBounds;
			part.bounds.Apply(terrain.transform);
			const float distance = glm::distance(camera, glm::clamp(camera, part.bounds.m_min, part.bounds.m_max));
			sources.Add(sourceBase + m_meshes.Num());
			transforms.Add(terrain.transform);
			m_meshes.Add({ part.bytes.GetData(), static_cast<uint32_t>(part.bytes.Num()), part.vertexBytes,
				part.first.GetData(), part.counts.GetData(), terrain.material, part.revision,
				{ chunk.m_localBounds.GetCenter(), glm::length(chunk.m_localBounds.GetExtents()) },
				static_cast<uint32_t>(part.first.Num()) });
			for (const auto& item : chunk.m_bakeVegetation)
			{
				append(i, item.m_profileIndex, item.m_transform, item.m_cullDistanceScale, item.m_shadowDistanceScale);
			}
			for (size_t p = 0; p < data.m_vegetationProfiles.Num(); ++p)
			{
				const auto& profile = data.m_vegetationProfiles[p].m_settings;
				const bool resident = part.residents.Contains(p);
				if (profile.m_residency != ELandscapeVegetationResidency::Grass ||
					distance > profile.m_cullDistance + (resident ? data.m_grassResidencyHysteresis : 0.0f))
				{
					continue;
				}
				const uint32_t capacity = GetVegetationInstanceCapacity(data, chunk, p);
				if (capacity)
				{
					const uint32_t dx = std::abs(x - int(chunk.m_chunkX));
					const uint32_t dz = std::abs(z - int(chunk.m_chunkZ));
					m_grassCandidatesScratch.Add({ i, j, p, capacity, (std::max)(dx, dz), dx + dz, profile.m_priority, resident });
				}
			}
			part.residents.Clear();
		}
	}
	SelectLandscapeGrassResidency(m_grassCandidatesScratch, settings.m_vegetationInstanceBudget, m_grassSelectionsScratch);
	for (const auto& selected : m_grassSelectionsScratch)
	{
		const auto i = selected.m_componentIndex;
		auto& terrain = m_terrain[i];
		auto& data = m_components[i];
		auto& chunk = data.m_chunks[selected.m_chunkIndex];
		terrain.chunks[selected.m_chunkIndex].residents.Insert(selected.m_profileIndex);
		const auto grass = BuildGrassInstanceTransforms(data, chunk, selected.m_profileIndex, selected.m_instanceCount,
			terrain.transform, m_cameraPositionsScratch);
		data.m_activeGrassInstances += grass.m_transforms.Num();
		for (size_t j = 0; j < grass.m_transforms.Num(); ++j)
		{
			append(i, selected.m_profileIndex, grass.m_transforms[j], grass.m_cullDistanceScales[j], grass.m_shadowDistanceScales[j]);
		}
	}
	return m_meshes;
}

void LandscapeECS::SelectLods(const glm::vec3& camera, TVector<uint8_t>& lods) const
{
	const auto bias = App::GetActiveGraphicsSettings().m_lodBias;
	for (size_t i = 0; i < m_terrain.Num(); ++i)
	{
		if (!IsComponentRegistered(i) || m_terrain[i].material == UINT32_MAX)
		{
			continue;
		}
		const auto& distances = m_components[i].m_lodDistances;
		for (const auto& part : m_terrain[i].chunks)
		{
			const auto& bounds = part.bounds;
			const float distance = glm::distance(camera, glm::clamp(camera, bounds.m_min, bounds.m_max));
			const auto lod = std::upper_bound(distances.begin(), distances.end(), distance) - distances.begin();
			lods[part.slot] = static_cast<uint8_t>(Settings::ApplyLodBias(
				static_cast<uint32_t>(lod), static_cast<uint32_t>(part.first.Num()), 0u, UINT32_MAX, bias));
		}
	}
}

void LandscapeECS::EndPlay()
{
	for (auto& data : m_components)
	{
		DestroyPhysicsBodies(data);
	}
	m_terrain.Clear();
}
