#include "WorldChunkStreamer.h"
#include "AssetRegistry/World/WorldPrefabImporter.h"
#include "AssetRegistry/Model/ModelImporter.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "Components/MeshRendererComponent.h"
#include "Engine/GameObject.h"
#include "Engine/World.h"
#include "Core/LogMacros.h"
#include <algorithm>
#include <numeric>
#include <cmath>

namespace Sailor::WorldStreaming
{
	struct WorldChunkStreamer::State final
	{
		struct GpuReadiness final
		{
			enum class Status { Pending, Ready, Failed };
			Status m_status = Status::Pending;
			std::vector<uint64_t> m_materialRevisions;
			TextureImporter::TextureSamplersSnapshot m_textures;
		};

		struct Instance final
		{
			EChunkDetail m_resident = EChunkDetail::Unloaded;
			EChunkDetail m_loading = EChunkDetail::Unloaded;
			std::vector<GameObjectPtr> m_roots;
			WorldPrefabPtr m_world;
			Tasks::TaskPtr<WorldPrefabPtr> m_worldTask;
			std::vector<ModelPtr> m_models;
			std::vector<Tasks::TaskPtr<ModelPtr>> m_modelTasks;
			std::vector<MaterialPtr> m_materials;
			std::vector<Tasks::TaskPtr<MaterialPtr>> m_materialTasks;
			Tasks::TaskPtr<GpuReadiness> m_gpuProbe;
			uint64_t m_retryFrame = 0;
		};

		WorldPtr m_world;
		Manifest m_manifest;
		std::vector<Instance> m_instances;
		std::vector<FileId> m_retiredModels;
		Statistics m_totals;
		std::string m_diagnostic;

		const ChunkRepresentation& Representation(size_t index, EChunkDetail detail) const
		{
			const auto& chunk = m_manifest.m_chunks[index];
			return detail == EChunkDetail::Full ? chunk.m_full :
				(detail == EChunkDetail::ProxyFar ? chunk.m_proxyFar : chunk.m_proxy);
		}

		void RetireModels(size_t index, EChunkDetail detail)
		{
			if (detail != EChunkDetail::Unloaded)
			{
				for (const auto& id : Representation(index, detail).m_models)
				{
					if (std::find(m_retiredModels.begin(), m_retiredModels.end(), id) == m_retiredModels.end())
					{
						m_retiredModels.push_back(id);
						App::GetSubmodule<ModelImporter>()->RequestUnusedModelRelease(id);
					}
				}
			}
		}

		void RetireRoots(std::vector<GameObjectPtr>& roots)
		{
			if (!m_world->IsClearing())
			{
				for (auto root : roots)
				{
					// Baked chunk worlds contain only mesh-only static roots. Detach
					// geometry now, before ECS publication; defer object destruction.
					if (root)
					{
						if (auto mesh = root->GetComponent<MeshRendererComponent>())
						{
							mesh->SetModel({});
						}
						m_world->Destroy(root);
					}
				}
			}
			roots.clear();
		}

		void Unload(size_t index)
		{
			auto& instance = m_instances[index];
			if (instance.m_resident != EChunkDetail::Unloaded)
			{
				RetireRoots(instance.m_roots);
				RetireModels(index, instance.m_resident);
				instance.m_resident = EChunkDetail::Unloaded;
				++m_totals.m_unloads;
			}
		}

		void ReleaseLoading(size_t index, bool retireModels = true)
		{
			auto& instance = m_instances[index];
			if (retireModels)
			{
				RetireModels(index, instance.m_loading);
			}
			instance.m_worldTask = nullptr;
			instance.m_world = nullptr;
			instance.m_modelTasks.clear();
			instance.m_models.clear();
			instance.m_gpuProbe = nullptr;
			instance.m_materialTasks.clear();
			instance.m_materials.clear();
			instance.m_loading = EChunkDetail::Unloaded;
		}

		bool Start(size_t index, EChunkDetail detail)
		{
			auto& instance = m_instances[index];
			const auto& representation = Representation(index, detail);
			std::vector<FileId> materialIds = representation.m_materials;
			instance.m_loading = detail;
			instance.m_worldTask = App::GetSubmodule<WorldPrefabImporter>()->LoadWorld(representation.m_world, instance.m_world);
			bool valid = static_cast<bool>(instance.m_worldTask);
			for (const auto& id : representation.m_models)
			{
				if (const auto* metadata = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<ModelAssetInfoPtr>(id))
				{
					for (const auto& materialId : metadata->GetDefaultMaterials())
					{
						if (materialId && std::find(materialIds.begin(), materialIds.end(), materialId) == materialIds.end())
						{
							materialIds.push_back(materialId);
						}
					}
				}
				ModelPtr model;
				auto task = App::GetSubmodule<ModelImporter>()->LoadModel(id, model);
				valid = valid && static_cast<bool>(task);
				instance.m_models.push_back(std::move(model));
				instance.m_modelTasks.push_back(std::move(task));
			}
			for (const auto& id : materialIds)
			{
				MaterialPtr material;
				auto task = App::GetSubmodule<MaterialImporter>()->LoadMaterial(id, material);
				valid = valid && static_cast<bool>(task);
				instance.m_materials.push_back(std::move(material));
				instance.m_materialTasks.push_back(std::move(task));
			}
			if (!valid)
			{
				Fail(index, "missing chunk asset or dependency");
			}
			return valid;
		}

		void Fail(size_t index, std::string_view diagnostic)
		{
			m_diagnostic = m_manifest.m_chunks[index].m_name + ": " + std::string(diagnostic);
			SAILOR_LOG_ERROR("World streaming: %s", m_diagnostic.c_str());
			ReleaseLoading(index);
			m_instances[index].m_retryFrame = m_world->GetCurrentFrame() + 120u;
		}

		bool Finished(size_t index)
		{
			const auto& instance = m_instances[index];
			if (!instance.m_worldTask || !instance.m_worldTask->IsFinished())
			{
				return false;
			}
			for (const auto& task : instance.m_modelTasks)
			{
				if (task && !task->IsFinished())
				{
					return false;
				}
			}
			for (const auto& task : instance.m_materialTasks)
			{
				if (task && !task->IsFinished())
				{
					return false;
				}
			}
			return true;
		}

		bool Ready(size_t index)
		{
			auto& instance = m_instances[index];
			if (!instance.m_world || !instance.m_world->IsReady())
			{
				Fail(index, "chunk world did not load");
				return false;
			}
			for (size_t i = 0; i < instance.m_models.size(); ++i)
			{
				if (!instance.m_modelTasks[i] || !instance.m_modelTasks[i]->GetResult())
				{
					Fail(index, "chunk model did not load");
					return false;
				}
				if (instance.m_models[i] && instance.m_models[i]->HasGpuInitializationFailed())
				{
					Fail(index, "chunk GPU upload failed");
					return false;
				}
				if (!instance.m_models[i] || !instance.m_models[i]->IsReady())
				{
					return false;
				}
			}
			for (size_t i = 0; i < instance.m_materials.size(); ++i)
			{
				if (!instance.m_materialTasks[i] || !instance.m_materialTasks[i]->GetResult())
				{
					Fail(index, "chunk material did not load");
					return false;
				}
			}
			if (!instance.m_gpuProbe)
			{
				// Bindings and material maps belong to Render. Capture retained assets,
				// never State/World: cancellation may outlive this streamer instance.
				instance.m_gpuProbe = Tasks::CreateTask<GpuReadiness>("Probe chunk GPU dependencies"_h,
					[materials = instance.m_materials]()
					{
						GpuReadiness result;
						TVector<uint32_t> indices;
						auto* textures = App::GetSubmodule<TextureImporter>();
						for (const auto& material : materials)
						{
							if (!material)
							{
								return result;
							}
							const auto promise = App::GetSubmodule<MaterialImporter>()->GetLoadPromise(material->GetFileId());
							if ((promise && !promise->IsFinished()) || material->IsDirty())
							{
								return result;
							}
							result.m_materialRevisions.push_back(material->GetContentRevision());
							for (const auto& sampler : material->GetSamplers())
							{
								if (sampler.m_second)
								{
									const auto slot = textures->GetTextureIndex(sampler.m_second->GetFileId());
									if (!slot)
									{
										return result;
									}
									indices.Emplace(slot);
								}
							}
						}
						// Snapshot BEFORE inspection: publication during the inspection is
						// rejected by Main's used-slot identity/revision comparison.
						result.m_textures = textures->GetTextureSamplersSnapshot(indices);
						result.m_status = GpuReadiness::Status::Ready;
						for (const auto& material : materials)
						{
							if (material->HasGpuInitializationFailed())
							{
								result.m_status = GpuReadiness::Status::Failed;
								break;
							}
							if (!material->AreGpuDependenciesReady())
							{
								result.m_status = GpuReadiness::Status::Pending;
							}
						}
						return result;
					}, EThreadType::Render);
				instance.m_gpuProbe->Run();
				return false;
			}
			if (!instance.m_gpuProbe->IsFinished())
			{
				return false;
			}
			const auto result = instance.m_gpuProbe->GetResult();
			instance.m_gpuProbe = nullptr;
			if (result.m_materialRevisions.size() != instance.m_materials.size())
			{
				return false;
			}
			for (size_t i = 0; i < instance.m_materials.size(); ++i)
			{
				if (instance.m_materials[i]->IsDirty() ||
					instance.m_materials[i]->GetContentRevision() != result.m_materialRevisions[i])
				{
					return false;
				}
			}
			TVector<uint32_t> indices;
			for (const auto& slot : result.m_textures.m_slots)
			{
				indices.Emplace(slot.m_index);
			}
			const auto current = App::GetSubmodule<TextureImporter>()->GetTextureSamplersSnapshot(indices);
			if (current.m_slots.Num() != result.m_textures.m_slots.Num())
			{
				return false;
			}
			for (size_t i = 0; i < current.m_slots.Num(); ++i)
			{
				const auto& before = result.m_textures.m_slots[i];
				const auto& after = current.m_slots[i];
				if (before.m_contentRevision != after.m_contentRevision || before.m_texture != after.m_texture)
				{
					return false;
				}
			}
			if (result.m_status == GpuReadiness::Status::Failed)
			{
				Fail(index, "chunk material GPU initialization failed");
				return false;
			}
			return result.m_status == GpuReadiness::Status::Ready;
		}

		bool Publish(size_t index)
		{
			auto& instance = m_instances[index];
			if (instance.m_world->GetGameObjects().IsEmpty())
			{
				Fail(index, "chunk world must not be empty");
				return false;
			}
			for (const auto& prefab : instance.m_world->GetGameObjects())
			{
				const auto document = prefab->Serialize();
				const auto objects = document["gameObjects"];
				const auto components = document["components"];
				if (!objects.IsSequence() || objects.size() != 1 || !components.IsSequence() || components.size() != 1 ||
					objects[0]["mobilityType"].as<std::string>("") != "Static" ||
					objects[0]["parentIndex"].as<uint32_t>(0) != uint32_t(-1) ||
					components[0]["typename"].as<std::string>("") != "Sailor::MeshRendererComponent")
				{
					Fail(index, "chunk must contain only independent static mesh roots");
					return false;
				}
				const auto properties = components[0]["overrideProperties"];
				const auto modelReference = properties ? properties["model"] : YAML::Node{};
				if (!modelReference || !modelReference.IsMap() || !modelReference["fileId"].IsScalar())
				{
					Fail(index, "chunk world requires a model asset reference");
					return false;
				}
				const FileId modelId(modelReference["fileId"].as<std::string>());
				const auto& representation = Representation(index, instance.m_loading);
				if (!modelId || std::find(representation.m_models.begin(), representation.m_models.end(), modelId) == representation.m_models.end())
				{
					Fail(index, "chunk world references an undeclared model dependency");
					return false;
				}
				const auto* modelMetadata = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<ModelAssetInfoPtr>(modelId);
				std::vector<FileId> actualMaterials;
				if (modelMetadata)
				{
					for (const auto& id : modelMetadata->GetDefaultMaterials())
					{
						actualMaterials.push_back(id);
					}
				}
				const auto overrides = properties["overrideMaterials"];
				if (overrides && overrides.IsSequence())
				{
					for (const auto& id : overrides)
					{
						if (!id.IsScalar())
						{
							Fail(index, "chunk world has an invalid material asset reference");
							return false;
						}
						actualMaterials.emplace_back(id.as<std::string>());
					}
				}
				for (const auto& id : actualMaterials)
				{
					if (id && std::find(representation.m_materials.begin(), representation.m_materials.end(), id) == representation.m_materials.end())
					{
						Fail(index, "chunk world references an undeclared material dependency");
						return false;
					}
				}
			}
			std::vector<GameObjectPtr> next;
			for (const auto& prefab : instance.m_world->GetGameObjects())
			{
				auto root = m_world->Instantiate(prefab, EPrefabInstanceIdPolicy::RequireExact);
				if (!root || root->GetChildren().Num() != 0 ||
					root->GetMobilityType() != EMobilityType::Static ||
					root->GetComponents().Num() != 1 || !root->GetComponent<MeshRendererComponent>())
				{
					if (root)
					{
						next.push_back(root);
					}
					RetireRoots(next);
					Fail(index, "chunk must contain only independent static mesh roots");
					return false;
				}
				next.push_back(root);
			}
			Unload(index);
			instance.m_roots = std::move(next);
			instance.m_resident = instance.m_loading;
			ReleaseLoading(index, false);
			++m_totals.m_publications;
			if (m_diagnostic.starts_with(m_manifest.m_chunks[index].m_name + ": "))
			{
				m_diagnostic.clear();
			}
			return true;
		}
	};

	WorldChunkStreamer::WorldChunkStreamer(WorldPtr world) : m_state(std::make_unique<State>())
	{
		m_state->m_world = world;
	}

	WorldChunkStreamer::~WorldChunkStreamer()
	{
		Clear();
	}

	void WorldChunkStreamer::SetManifest(Manifest manifest)
	{
		Clear();
		m_state->m_diagnostic.clear();
		m_state->m_manifest = std::move(manifest);
		m_state->m_instances.resize(m_state->m_manifest.m_chunks.size());
	}

	void WorldChunkStreamer::Clear()
	{
		for (size_t i = 0; i < m_state->m_instances.size(); ++i)
		{
			m_state->Unload(i);
			m_state->ReleaseLoading(i);
		}
		m_state->m_instances.clear();
	}

	void WorldChunkStreamer::Update(const glm::vec3& observer)
	{
		auto& state = *m_state;
		if (!std::isfinite(observer.x) || !std::isfinite(observer.z))
		{
			return;
		}
		std::vector<size_t> order(state.m_instances.size());
		std::iota(order.begin(), order.end(), 0u);
		std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b)
		{
			return DistanceToChunk(state.m_manifest.m_chunks[a], observer) < DistanceToChunk(state.m_manifest.m_chunks[b], observer);
		});
		uint32_t loading = 0;
		for (const auto& instance : state.m_instances)
		{
			loading += instance.m_loading != EChunkDetail::Unloaded;
		}
		uint32_t published = 0;
		for (size_t i : order)
		{
			auto& instance = state.m_instances[i];
			const auto wanted = SelectDetail(state.m_manifest, state.m_manifest.m_chunks[i], observer, instance.m_resident);
			if (wanted == EChunkDetail::Unloaded)
			{
				state.Unload(i);
			}
			if (instance.m_loading != EChunkDetail::Unloaded && state.Finished(i))
			{
				if (wanted != instance.m_loading)
				{
					state.ReleaseLoading(i);
					--loading;
				}
				else if (published < state.m_manifest.m_maxPublicationsPerFrame)
				{
					if (state.Ready(i))
					{
						published += state.Publish(i);
					}
					if (instance.m_loading == EChunkDetail::Unloaded)
					{
						--loading;
					}
				}
			}
			if (wanted != EChunkDetail::Unloaded && wanted != instance.m_resident &&
				instance.m_loading == EChunkDetail::Unloaded && loading < state.m_manifest.m_maxConcurrentLoads &&
				state.m_world->GetCurrentFrame() >= instance.m_retryFrame)
			{
				loading += state.Start(i, wanted);
			}
		}
		// Scene packets retain RHIMesh/BLAS independently. Retiring a cache-only
		// model here lets those resources die after the last submitted frame.
		auto* importer = App::GetSubmodule<ModelImporter>();
		for (auto it = state.m_retiredModels.begin(); it != state.m_retiredModels.end();)
		{
			if (importer->ReleaseUnusedModel(*it))
			{
				++state.m_totals.m_evictedModels;
				it = state.m_retiredModels.erase(it);
			}
			else
			{
				++it;
			}
		}
	}

	Statistics WorldChunkStreamer::GetStatistics() const
	{
		auto result = m_state->m_totals;
		for (const auto& instance : m_state->m_instances)
		{
			result.m_fullChunks += instance.m_resident == EChunkDetail::Full;
			result.m_proxyChunks += instance.m_resident == EChunkDetail::Proxy || instance.m_resident == EChunkDetail::ProxyFar;
			result.m_farProxyChunks += instance.m_resident == EChunkDetail::ProxyFar;
			result.m_pendingChunks += instance.m_loading != EChunkDetail::Unloaded;
			result.m_liveRoots += static_cast<uint32_t>(instance.m_roots.size());
		}
		return result;
	}

	const std::string& WorldChunkStreamer::GetDiagnostic() const
	{
		return m_state->m_diagnostic;
	}
}
