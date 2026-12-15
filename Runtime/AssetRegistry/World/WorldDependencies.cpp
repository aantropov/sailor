#include "AssetRegistry/World/WorldDependencies.h"
#include "AssetRegistry/World/WorldPrefabImporter.h"
#include "WorldStreaming/WorldChunkManifest.h"
#include "Engine/GameObject.h"
#include "Components/AnimatorComponent.h"
#include "Components/AudioSourceComponent.h"
#include "Components/CameraComponent.h"
#include "Components/ConvexCollisionComponent.h"
#include "Components/LandscapeComponent.h"
#include "Components/LightComponent.h"
#include "Components/MeshRendererComponent.h"
#include "Components/ReflectionProbeComponent.h"
#include "Components/WorldStreamingComponent.h"

using namespace Sailor;

namespace
{
	struct Dependencies
	{
		const ReadAssetSource& readSource;
		WorldDependencies dependencies;
		YAML::Node& result = dependencies.startup;
		TSet<FileId> worlds;
		TSet<std::string> manifests;
		uint32_t objects = 0;

		const std::string& Require(const FileId& id)
		{
			if (id)
			{
				dependencies.required.Insert(id);
			}
			return id.ToString();
		}

		void Add(const char* kind, const FileId& id)
		{
			if (id)
			{
				result[kind].push_back(Require(id));
			}
		}

		YAML::Node Model(const YAML::Node& properties)
		{
			YAML::Node request;
			request["model"] = Require(FileId::FromReference(properties["model"]));
			request["meshIndex"] = properties["meshIndex"].as<int>(-1);
			if (properties["overrideMaterials"])
			{
				for (const auto& slot : properties["overrideMaterials"])
				{
					request["overrideMaterials"].push_back(Require(FileId::FromReference(slot)));
				}
			}
			return request;
		}

		void Chunk(const WorldStreaming::ChunkRepresentation& rep)
		{
			if (!worlds.Insert(rep.m_world))
			{
				return;
			}
			const auto id = rep.m_world.ToString();
			const auto scene = YAML::Load(readSource.world(rep.m_world));
			YAML::Node chunk;
			chunk["id"] = id;
			for (const auto& material : rep.m_materials)
			{
				chunk["materials"].push_back(Require(material));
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
					chunk["models"].push_back(Model(props));
				}
			}
			if (!chunk["models"].size())
			{
				throw std::runtime_error("Empty chunk " + id);
			}
			dependencies.chunks.Add(std::move(chunk));
		}

		void Landscape(const YAML::Node& props, const InstanceId& owner)
		{
			YAML::Node terrain;
			terrain["owner"] = owner.ToString();
			terrain["material"] = Require(FileId::FromReference(props["material"]));
			terrain["vegetation"] = Require(FileId::FromReference(props["vegetation"]));
			Add("cpuTextures", FileId::FromReference(props["heightmapTexture"]));
			for (const auto& mask : props["materialMasks"])
			{
				Add("cpuTextures", FileId::FromReference(mask));
			}
			for (const auto& layer : props["layerTextures"])
			{
				terrain["layers"].push_back(Require(FileId::FromReference(layer)));
			}
			for (const auto& profile : props["vegetationProfiles"])
			{
				YAML::Node binding;
				binding["model"] = Require(FileId::FromReference(profile["modelFileId"]));
				binding["meshIndex"] = profile["meshIndex"].as<int>(-1);
				binding["material"] = Require(FileId::FromReference(profile["materialFileId"]));
				terrain["bindings"].push_back(binding);
			}
			result["landscapes"].push_back(terrain);
		}

		void Component(const ReflectedData& data, const InstanceId& owner)
		{
			const auto& type = data.GetTypeName();
			const auto p = data.Serialize()["overrideProperties"];
			if (type == CameraComponent::GetStaticTypeInfo().Name())
			{
				const auto target = FileId::FromReference(p["renderTarget"]);
				if (!target)
				{
					result["camera"] = true;
				}
				Add("targets", target);
				result["renderers"].push_back(Require(FileId::FromReference(p["rendererConfig"])));
			}
			else if (type == ReflectionProbeComponent::GetStaticTypeInfo().Name())
			{
				result["probes"] = true;
				Add("panoramas", FileId::FromReference(p["reflectionMap"]));
			}
			else if (type == LandscapeComponent::GetStaticTypeInfo().Name())
			{
				Landscape(p, owner);
			}
			else if (type == WorldStreamingComponent::GetStaticTypeInfo().Name())
			{
				const auto path = p["manifestPath"].as<std::string>();
				if (manifests.Insert(path))
				{
					WorldStreaming::Manifest manifest;
					std::string error;
					if (!WorldStreaming::ParseManifest(readSource.manifest(path), manifest, error))
					{
						throw std::runtime_error(path + ": " + error);
					}
					result["files"].push_back(path);
					for (const auto& chunk : manifest.m_chunks)
					{
						Chunk(chunk.m_proxy);
						Chunk(chunk.m_full);
						Chunk(chunk.m_proxyFar);
					}
				}
			}
			else if (type == ConvexCollisionComponent::GetStaticTypeInfo().Name())
			{
				Add("cpuModels", FileId::FromReference(p["collisionMesh"]));
			}
			else if (type == MeshRendererComponent::GetStaticTypeInfo().Name())
			{
				if (FileId::FromReference(p["model"]))
				{
					result["models"].push_back(Model(p));
				}
			}
			else if (type == AnimatorComponent::GetStaticTypeInfo().Name())
			{
				Add("clips", FileId::FromReference(p["animation"]));
				Add("controllers", FileId::FromReference(p["controller"]));
				Add("sets", FileId::FromReference(p["animationSet"]));
			}
			else if (type == LightComponent::GetStaticTypeInfo().Name() && p["shadowType"].as<std::string>("PCF") != "None")
			{
				result["shadows"] = true;
			}
			else if (type == AudioSourceComponent::GetStaticTypeInfo().Name())
			{
				Add("audio", FileId::FromReference(p["clip"]));
			}
			else
			{
				// Gameplay scripts can switch renderers at runtime.
				for (const auto& field : p)
				{
					const auto value = field.second.IsMap() ? field.second["fileId"] : field.second;
					if (value && value.IsScalar() && (value.Scalar().size() == 36 || value.Scalar().size() == 38))
					{
						result["references"].push_back(value.Scalar());
					}
				}
			}
		}

		void Collect(const WorldPrefab& level)
		{
			result["name"] = level.GetName();
			for (const auto& prefab : level.GetGameObjects())
			{
				Add("prefabs", prefab->GetFileId());
				const auto& ids = prefab->GetLinkedInstanceIds();
				for (const auto& object : prefab->GetGameObjects())
				{
					const auto& owner = ids.ContainsKey(object.m_instanceId) ? ids[object.m_instanceId] : object.m_instanceId;
					++objects;
					for (auto index : object.m_components)
					{
						Component(prefab->GetComponents()[index], owner);
					}
				}
			}
			result["objects"] = objects;
		}
	};
}

WorldDependencies Sailor::CollectWorldDependencies(const WorldPrefab& level, const ReadAssetSource& readSource)
{
	Dependencies collector{ readSource };
	collector.Collect(level);
	return std::move(collector.dependencies);
}
