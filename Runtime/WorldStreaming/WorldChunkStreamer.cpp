#include "WorldChunkStreamer.h"
#include "Math/Bounds.h"
#include "AssetRegistry/World/WorldPrefabImporter.h"
#include "AssetRegistry/Model/ModelImporter.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "Components/MeshRendererComponent.h"
#include "Engine/GameObject.h"
#include "Engine/World.h"
#include "Core/LogMacros.h"
#if defined(SAILOR_IOS)
#include "Platform/iOS/PlayerProfile.h"
#endif
#include <algorithm>
#include <cmath>
#include <limits>

namespace Sailor::WorldStreaming
{
	struct WorldChunkStreamer::State final
	{
		struct AssetRequests final
		{
			ChunkRepresentation m_assets;
			Tasks::TaskPtr<WorldPrefabPtr> m_world;
			TVector<Tasks::TaskPtr<ModelPtr>> m_models;
			TVector<Tasks::TaskPtr<MaterialPtr>> m_materials;
		};

		struct GpuReadiness final
		{
			enum class Status { Pending, Ready, Failed };
			Status m_status = Status::Pending;
			TVector<uint64_t> m_materialRevisions;
			TextureImporter::TextureSamplersSnapshot m_textures;
		};

		struct Instance final
		{
			EChunkDetail m_resident = EChunkDetail::Unloaded;
			EChunkDetail m_loading = EChunkDetail::Unloaded;
			TVector<GameObjectPtr> m_roots;
			Tasks::TaskPtr<AssetRequests> m_requests;
			Tasks::TaskPtr<GpuReadiness> m_gpuProbe;
			uint64_t m_retryFrame = 0;
		};

		WorldPtr m_world;
		Manifest m_manifest;
		TVector<Instance> m_instances;
		struct Transition
		{
			float distance;
			size_t index;
			EChunkDetail wanted;
		};
		TVector<Transition> m_order;
		TVector<glm::vec3> m_viewCorners;
		glm::dvec2 m_observerCell{};
		glm::vec3 m_lastPosition{ std::numeric_limits<float>::infinity() };
		Statistics m_totals;
		std::string m_diagnostic;

		const ChunkRepresentation& Representation(size_t index, EChunkDetail detail) const
		{
			const auto& chunk = m_manifest.m_chunks[index];
			return detail == EChunkDetail::Full ? chunk.m_full :
				(detail == EChunkDetail::ProxyFar ? chunk.m_proxyFar : chunk.m_proxy);
		}

		static void RetireAssets(const ChunkRepresentation& assets)
		{
			App::GetSubmodule<WorldPrefabImporter>()->UnloadAsset(assets.m_world);
			for (const auto& id : assets.m_models)
			{
				App::GetSubmodule<ModelImporter>()->UnloadAsset(id);
			}
			for (const auto& id : assets.m_materials)
			{
				App::GetSubmodule<MaterialImporter>()->UnloadAsset(id);
			}
		}

		void RetireRoots(TVector<GameObjectPtr>& roots)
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
			roots.Clear();
		}

		void Unload(size_t index)
		{
			auto& instance = m_instances[index];
			if (instance.m_resident != EChunkDetail::Unloaded)
			{
				RetireRoots(instance.m_roots);
				RetireAssets(Representation(index, instance.m_resident));
				instance.m_resident = EChunkDetail::Unloaded;
				++m_totals.m_unloads;
			}
		}

		void ReleaseLoading(size_t index, bool bRetireAssets = true)
		{
			auto& instance = m_instances[index];
			if (!instance.m_requests)
			{
				return;
			}
			if (bRetireAssets)
			{
				if (instance.m_requests->IsFinished())
				{
					RetireAssets(instance.m_requests->GetResult().m_assets);
				}
				else
				{
					// Queue retirement after Worker has registered the assets with the importers.
					instance.m_requests->Then<void>([](const AssetRequests& requests)
					{
						RetireAssets(requests.m_assets);
					}, "Retire pending chunk assets"_h, EThreadType::Main);
				}
			}
			instance.m_requests.Clear();
			instance.m_gpuProbe.Clear();
			instance.m_loading = EChunkDetail::Unloaded;
			--m_totals.m_pendingChunks;
		}

		void Start(size_t index, EChunkDetail detail)
		{
			auto& instance = m_instances[index];
			instance.m_loading = detail;
			++m_totals.m_pendingChunks;
			instance.m_requests = Tasks::CreateTask<AssetRequests>("Request chunk assets"_h,
				[assets = Representation(index, detail)]() mutable
				{
					AssetRequests result;
					WorldPrefabPtr world;
					result.m_world = App::GetSubmodule<WorldPrefabImporter>()->LoadWorld(assets.m_world, world);
					for (const auto& id : assets.m_models)
					{
						if (const auto* metadata = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<ModelAssetInfoPtr>(id))
						{
							for (const auto& material : metadata->GetDefaultMaterials())
							{
								if (material)
								{
									assets.m_materials.AddUnique(material);
								}
							}
						}
						ModelPtr model;
						result.m_models.Add(App::GetSubmodule<ModelImporter>()->LoadModel(id, model));
					}
					for (const auto& id : assets.m_materials)
					{
						MaterialPtr material;
						result.m_materials.Add(App::GetSubmodule<MaterialImporter>()->LoadMaterial(id, material));
					}
					result.m_assets = std::move(assets);
					return result;
				}, EThreadType::Worker);
			instance.m_requests->Run();
		}

		void Fail(size_t index, std::string_view diagnostic)
		{
			m_diagnostic = m_manifest.m_chunks[index].m_name + ": " + std::string(diagnostic);
			SAILOR_LOG_ERROR("World streaming: %s", m_diagnostic.c_str());
			ReleaseLoading(index);
			m_instances[index].m_retryFrame = m_world->GetCurrentFrame() + 120u;
		}

		bool Finished(size_t index) const
		{
			const auto& task = m_instances[index].m_requests;
			if (!task->IsFinished())
			{
				return false;
			}
			const auto& requests = task->GetResult();
			const auto finished = [](const auto& dependency) { return !dependency || dependency->IsFinished(); };
			return finished(requests.m_world) &&
				std::all_of(requests.m_models.begin(), requests.m_models.end(), finished) &&
				std::all_of(requests.m_materials.begin(), requests.m_materials.end(), finished);
		}

		bool Ready(size_t index)
		{
			auto& instance = m_instances[index];
			const auto& requests = instance.m_requests->GetResult();
			if (instance.m_gpuProbe && !instance.m_gpuProbe->IsFinished())
			{
				return false;
			}
			const auto* world = requests.m_world ? requests.m_world->GetResult().GetRawPtr() : nullptr;
			if (!world || !world->IsReady())
			{
				// An asynchronous source may have returned the handle before the bytes arrive.
				if (!world)
				{
					Fail(index, "chunk world did not load");
				}
				else if (!world->GetLoadDiagnostic().empty())
				{
					Fail(index, world->GetLoadDiagnostic());
				}
				return false;
			}
			for (const auto& task : requests.m_models)
			{
				if (!task || !task->GetResult())
				{
					Fail(index, "chunk model did not load");
					return false;
				}
				const auto& model = task->GetResult();
				if (model->HasGpuInitializationFailed())
				{
					Fail(index, "chunk GPU upload failed");
					return false;
				}
				if (!model->IsReady())
				{
					return false;
				}
			}
			if (!instance.m_gpuProbe)
			{
				TVector<MaterialPtr> materials;
				materials.Reserve(requests.m_materials.Num());
				for (const auto& task : requests.m_materials)
				{
					if (!task || !task->GetResult())
					{
						Fail(index, "chunk material did not load");
						return false;
					}
					materials.Add(task->GetResult());
				}
				// Bindings and material maps belong to Render. Capture retained assets,
				// never State/World: cancellation may outlive this streamer instance.
				instance.m_gpuProbe = Tasks::CreateTask<GpuReadiness>("Probe chunk GPU dependencies"_h,
					[materials = std::move(materials)]()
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
							result.m_materialRevisions.Add(material->GetContentRevision());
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
				if (!instance.m_gpuProbe->IsFinished())
				{
					return false;
				}
			}
			const auto probe = std::move(instance.m_gpuProbe);
			const auto& result = probe->GetResult();
			if (result.m_materialRevisions.Num() != requests.m_materials.Num())
			{
				return false;
			}
			for (size_t i = 0; i < requests.m_materials.Num(); ++i)
			{
				const auto& material = requests.m_materials[i]->GetResult();
				if (!material || material->IsDirty() || material->GetContentRevision() != result.m_materialRevisions[i])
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
			const auto& prefabs = instance.m_requests->GetResult().m_world->GetResult()->GetGameObjects();
			if (prefabs.IsEmpty())
			{
				Fail(index, "chunk world must not be empty");
				return false;
			}
			for (const auto& prefab : prefabs)
			{
				const auto& objects = prefab->GetGameObjects();
				const auto& components = prefab->GetComponents();
				if (prefab->IsLinkedInstanceRecord() || prefab->IsLinkedPrefabSnapshotRecord() ||
					prefab->IsDetachedFromPrefabRecord() || objects.Num() != 1 || components.Num() != 1 ||
					objects[0].m_components.Num() != 1 || objects[0].m_components[0] != 0 ||
					objects[0].m_mobilityType != EMobilityType::Static || objects[0].m_parentIndex != uint32_t(-1) ||
					components[0].GetTypeName() != "Sailor::MeshRendererComponent")
				{
					Fail(index, "chunk must contain only independent static mesh roots");
					return false;
				}
				const auto& properties = components[0].GetProperties();
				const YAML::Node* model = nullptr;
				if (!properties.Find("model", model))
				{
					Fail(index, "chunk world requires a model asset reference");
					return false;
				}
				const auto modelId = model->as<FileId>(FileId::Invalid);
				const auto& representation = Representation(index, instance.m_loading);
				if (!modelId || !representation.m_models.Contains(modelId))
				{
					Fail(index, "chunk world references an undeclared model dependency");
					return false;
				}
				const auto* modelMetadata = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<ModelAssetInfoPtr>(modelId);
				TVector<FileId> actualMaterials;
				if (modelMetadata)
				{
					for (const auto& id : modelMetadata->GetDefaultMaterials())
					{
						actualMaterials.Add(id);
					}
				}
				const YAML::Node* overrides = nullptr;
				if (properties.Find("overrideMaterials", overrides) && overrides->IsSequence())
				{
					for (const auto& id : *overrides)
					{
						if (!id.IsScalar())
						{
							Fail(index, "chunk world has an invalid material asset reference");
							return false;
						}
						actualMaterials.Emplace(id.Scalar());
					}
				}
				for (const auto& id : actualMaterials)
				{
					if (id && !representation.m_materials.Contains(id))
					{
						Fail(index, "chunk world references an undeclared material dependency");
						return false;
					}
				}
			}
			TVector<GameObjectPtr> next;
			next.Reserve(prefabs.Num());
			for (const auto& prefab : prefabs)
			{
				auto root = m_world->Instantiate(prefab, EPrefabInstanceIdPolicy::RequireExact, false);
				if (!root || root->GetChildren().Num() != 0 ||
					root->GetMobilityType() != EMobilityType::Static ||
					root->GetComponents().Num() != 1 || !root->GetComponent<MeshRendererComponent>())
				{
					if (root)
					{
						next.Add(root);
					}
					RetireRoots(next);
					Fail(index, "chunk must contain only independent static mesh roots");
					return false;
				}
				root->MarkStreamed();
				next.Add(root);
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

	WorldChunkStreamer::WorldChunkStreamer(WorldPtr world) : m_state(TUniquePtr<State>::Make())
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
		m_state->m_instances.Resize(m_state->m_manifest.m_chunks.Num());
	}

	void WorldChunkStreamer::Clear()
	{
		for (size_t i = 0; i < m_state->m_instances.Num(); ++i)
		{
			m_state->Unload(i);
			m_state->ReleaseLoading(i);
		}
		m_state->m_instances.Clear();
		m_state->m_order.Clear();
		m_state->m_viewCorners.Clear();
		m_state->m_lastPosition = glm::vec3(std::numeric_limits<float>::infinity());
	}

	void WorldChunkStreamer::Update(const glm::vec3& observer, const Math::Frustum* view)
	{
		auto& state = *m_state;
		if (!std::isfinite(observer.x) || !std::isfinite(observer.y) || !std::isfinite(observer.z))
		{
			return;
		}
#if defined(SAILOR_IOS)
		namespace Profile = IOS::PlayerProfile;
		const auto start = Profile::Enabled() ? Profile::Clock::now() : Profile::Clock::time_point{};
		const auto unloads = state.m_totals.m_unloads;
#endif
		const bool grid = state.m_manifest.m_gridCellSize > 0.0f;
		bool changed;
		if (grid)
		{
			const bool first = !std::isfinite(state.m_lastPosition.x);
			const auto cell = ObserverCell(state.m_manifest, observer, first ? nullptr : &state.m_observerCell);
			changed = first || cell != state.m_observerCell;
			state.m_observerCell = cell;
			view = nullptr;
		}
		else
		{
			// A distance-based manifest also streams distant geometry exposed by camera rotation.
			const bool viewChanged = view ? state.m_viewCorners != view->GetCorners() : !state.m_viewCorners.IsEmpty();
			changed = state.m_lastPosition != observer || viewChanged;
		}
		if (changed)
		{
			state.m_lastPosition = observer;
			if (view)
			{
				state.m_viewCorners = view->GetCorners();
			}
			else
			{
				state.m_viewCorners.Clear(false);
			}
			state.m_order.Clear(false);
			state.m_order.Reserve(state.m_instances.Num());
			for (size_t i = 0; i < state.m_instances.Num(); ++i)
			{
				const auto& instance = state.m_instances[i];
				const auto& chunk = state.m_manifest.m_chunks[i];
				auto wanted = grid ? SelectGridDetail(state.m_manifest, chunk, state.m_observerCell) :
					SelectDetail(state.m_manifest, chunk, observer, instance.m_resident);
				if (view && wanted == EChunkDetail::Unloaded)
				{
					Math::AABB bounds;
					bounds.m_min = chunk.m_min;
					bounds.m_max = chunk.m_max;
					if (view->OverlapsAABB(bounds))
					{
						wanted = EChunkDetail::ProxyFar;
					}
				}
				if (instance.m_requests || wanted != instance.m_resident)
				{
					state.m_order.Add({ DistanceToChunk(chunk, observer), i, wanted });
				}
			}
			// Serve nearby gameplay first, then replace expensive residents before filling distant gaps.
			const auto priority = [&state](const State::Transition& entry)
			{
				if (entry.wanted == EChunkDetail::Full)
				{
					return 0;
				}
				const auto resident = state.m_instances[entry.index].m_resident;
				if (resident == EChunkDetail::Full)
				{
					return 1;
				}
				if (resident == EChunkDetail::Proxy && entry.wanted == EChunkDetail::ProxyFar)
				{
					return 2;
				}
				return 3;
			};
			state.m_order.Sort([&](const auto& a, const auto& b)
			{
				const int left = priority(a);
				const int right = priority(b);
				return left == right ? a.distance < b.distance : left < right;
			});
		}
		uint32_t published = 0;
		// Keep only unfinished transitions while the observer stays in place.
		state.m_order.RemoveAll([&](const auto& entry)
		{
			const auto& [distance, i, wanted] = entry;
			auto& instance = state.m_instances[i];
			if (wanted == EChunkDetail::Unloaded)
			{
				state.Unload(i);
			}
			if (instance.m_loading != EChunkDetail::Unloaded && state.Finished(i))
			{
				if (wanted != instance.m_loading)
				{
					state.ReleaseLoading(i);
				}
				else if (published < state.m_manifest.m_maxPublicationsPerFrame && state.Ready(i))
				{
					published += state.Publish(i);
				}
			}
			return wanted == instance.m_resident && !instance.m_requests;
		});

		// Publishing or retiring an old request can free a slot anywhere in the
		// queue. Reuse those slots in the same priority order.
		for (const auto& [distance, i, wanted] : state.m_order)
		{
			if (state.m_totals.m_pendingChunks >= state.m_manifest.m_maxConcurrentLoads)
			{
				break;
			}
			const auto& instance = state.m_instances[i];
			if (!instance.m_requests && state.m_world->GetCurrentFrame() >= instance.m_retryFrame)
			{
				state.Start(i, wanted);
			}
		}
#if defined(SAILOR_IOS)
		if (Profile::Enabled())
		{
			auto& sample = Profile::current;
			sample.chunks.Record(start);
			sample.changes += changed;
			sample.published += published;
			sample.unloaded += static_cast<uint32_t>(state.m_totals.m_unloads - unloads);
			sample.queued = std::max(sample.queued, static_cast<uint32_t>(state.m_order.Num()));
			if (grid && state.m_order.IsEmpty() && (changed || published || state.m_totals.m_unloads != unloads))
			{
				// A cell can contain several independent layers, including meshes spanning multiple cells.
				const auto layers = GetStatistics();
				SAILOR_LOG("[Grid] x=%.0f z=%.0f full=%u near=%u far=%u roots=%u",
					state.m_observerCell.x, state.m_observerCell.y, layers.m_fullChunks,
					layers.m_proxyChunks - layers.m_farProxyChunks, layers.m_farProxyChunks, layers.m_liveRoots);
			}
		}
#endif
	}

	Statistics WorldChunkStreamer::GetStatistics() const
	{
		auto result = m_state->m_totals;
		result.m_queuedChunks = static_cast<uint32_t>(m_state->m_order.Num());
		for (const auto& [distance, index, wanted] : m_state->m_order)
		{
			if (wanted == EChunkDetail::Full && m_state->m_instances[index].m_resident != EChunkDetail::Full)
			{
				++result.m_queuedFullChunks;
			}
		}
		result.m_bHasObserver = std::isfinite(m_state->m_lastPosition.x);
		result.m_bFailed = !m_state->m_diagnostic.empty();
		for (const auto& instance : m_state->m_instances)
		{
			result.m_fullChunks += instance.m_resident == EChunkDetail::Full;
			result.m_proxyChunks += instance.m_resident == EChunkDetail::Proxy || instance.m_resident == EChunkDetail::ProxyFar;
			result.m_farProxyChunks += instance.m_resident == EChunkDetail::ProxyFar;
			result.m_liveRoots += static_cast<uint32_t>(instance.m_roots.Num());
		}
		return result;
	}

	const std::string& WorldChunkStreamer::GetDiagnostic() const
	{
		return m_state->m_diagnostic;
	}
}
