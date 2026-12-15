#include "AssetRegistry/World/WorldDependencies.h"
#include "AssetRegistry/World/WorldPrefabImporter.h"
#include "WorldStreaming/WorldChunkManifest.h"
#include "Engine/GameObject.h"
#include "Components/MeshRendererComponent.h"

using namespace Sailor;

namespace
{
	struct Dependencies
	{
		const ReadAssetSource& readSource;
		WorldDependencies dependencies;
		TSet<FileId> worlds;

		void Chunk(const WorldStreaming::ChunkRepresentation& rep)
		{
			if (!worlds.Insert(rep.m_world))
			{
				return;
			}
			dependencies.Require(rep.m_world);
			const auto id = rep.m_world.ToString();
			const auto scene = YAML::Load(readSource.world(rep.m_world));
			WorldDependencies cell;
			auto& chunk = cell.startup;
			chunk["id"] = id;
			for (const auto& material : rep.m_materials)
			{
				dependencies.Require(material);
				chunk["materials"].push_back(material.ToString());
			}
			for (const auto& prefab : scene["prefabs"])
			{
				if (FileId::FromReference(prefab["fileId"]))
				{
					throw std::runtime_error("Linked instance in static chunk " + id);
				}
				for (const auto& obj : prefab["gameObjects"])
				{
					if (obj["mobilityType"].as<std::string>("") != "Static")
					{
						throw std::runtime_error("Non-static object in chunk " + id);
					}
				}
				for (const auto& component : prefab["components"])
				{
					const auto props = component["overrideProperties"];
					if (component["typename"].Scalar() != MeshRendererComponent::GetStaticTypeInfo().Name() ||
						!rep.m_models.Contains(FileId::FromReference(props["model"])))
					{
						throw std::runtime_error("Unexpected component or undeclared model in chunk " + id);
					}
					MeshRendererComponent::GetStaticTypeInfo().CollectDependencies(props, cell);
				}
			}
			if (!chunk["models"].size())
			{
				throw std::runtime_error("Empty chunk " + id);
			}
			for (const auto& asset : cell.required)
			{
				dependencies.Require(asset);
			}
			dependencies.chunks.Add(std::move(chunk));
		}

		void Collect(const WorldPrefab& level)
		{
			uint32_t objects = 0;
			dependencies.startup["name"] = level.GetName();
			for (const auto& prefab : level.GetGameObjects())
			{
				dependencies.Add("prefabs", prefab->GetFileId());
				for (const auto& object : prefab->GetGameObjects())
				{
					++objects;
					for (auto index : object.m_components)
					{
						const auto& data = prefab->GetComponents()[index];
						if (!data.IsValid())
						{
							throw std::runtime_error("Unregistered component " + data.GetTypeName());
						}
						data.GetTypeInfo().CollectDependencies(data.Serialize()["overrideProperties"], dependencies);
					}
				}
			}
			dependencies.startup["objects"] = objects;
			for (const auto& path : dependencies.manifests)
			{
				WorldStreaming::Manifest manifest;
				std::string error;
				if (!WorldStreaming::ParseManifest(readSource.manifest(path), manifest, error))
				{
					throw std::runtime_error(path + ": " + error);
				}
				dependencies.startup["files"].push_back(path);
				for (const auto& chunk : manifest.m_chunks)
				{
					Chunk(chunk.m_proxy);
					Chunk(chunk.m_full);
					Chunk(chunk.m_proxyFar);
				}
			}
		}
	};
}

WorldDependencies Sailor::CollectWorldDependencies(const WorldPrefab& level, const ReadAssetSource& readSource)
{
	Dependencies collector{ readSource };
	collector.Collect(level);
	return std::move(collector.dependencies);
}
