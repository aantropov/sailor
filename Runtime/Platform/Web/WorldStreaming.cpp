#include "Components/WorldStreamingComponent.h"
#include "AssetRegistry/Prefab/PrefabImporter.h"
#include "Components/MeshRendererComponent.h"
#include "Engine/GameObject.h"
#include "ECS/CameraECS.h"
#include "ECS/TransformECS.h"

namespace Sailor
{
	using namespace WorldStreaming;

	struct WorldStreamingComponent::State
	{
		struct Cell
		{
			EChunkDetail detail = EChunkDetail::Unloaded;
			TVector<GameObjectPtr> roots;
		};
		Manifest manifest;
		TVector<Cell> cells;
		TVector<Request> requests;
		Statistics stats;
	};

	WorldStreamingComponent::WorldStreamingComponent() = default;
	WorldStreamingComponent::~WorldStreamingComponent() = default;

	void WorldStreamingComponent::SetManifestPath(const std::string& path)
	{
		if (m_manifestPath != path)
		{
			EndPlay();
			m_manifestPath = path;
		}
	}

	void WorldStreamingComponent::Configure(std::string_view text)
	{
		auto state = TUniquePtr<State>::Make();
		std::string diagnostic;
		if (!ParseManifest(text, state->manifest, diagnostic))
		{
			throw std::runtime_error("Invalid world chunks: " + diagnostic);
		}
		const auto count = state->manifest.m_chunks.Num();
		state->cells.Resize(count);
		state->requests.Resize(count);
		for (auto& request : state->requests)
		{
			request = {};
		}
		m_streaming = std::move(state);
	}

	const WorldStreamingComponent::Request* WorldStreamingComponent::GetRequests() const
	{
		return m_streaming ? m_streaming->requests.GetData() : nullptr;
	}

	void WorldStreamingComponent::Tick(float)
	{
		if (!m_streaming)
		{
			return;
		}
		glm::vec3 observer;
		if (m_observer)
		{
			observer = glm::vec3(m_observer->GetTransformComponent().GetWorldPosition());
		}
		else
		{
			Math::Transform transform;
			CameraData camera;
			if (!GetWorld()->GetECS<CameraECS>()->TryGetActiveCamera(transform, camera))
			{
				return;
			}
			observer = glm::vec3(transform.m_position);
		}
		const auto& manifest = m_streaming->manifest;
		for (size_t i = 0; i < manifest.m_chunks.Num(); ++i)
		{
			const float distance = DistanceToChunk(manifest.m_chunks[i], observer);
			const auto desired = SelectDetail(manifest, distance, m_streaming->cells[i].detail);
			m_streaming->requests[i] = { distance, static_cast<uint32_t>(desired) };
		}
	}

	void WorldStreamingComponent::EditorTick(float) {}

	// Called on the owning thread between ticks after every required mesh is ready.
	// Build the replacement first so a failed transfer cannot remove a visible cell.
	bool WorldStreamingComponent::Publish(size_t index, uint32_t detail, std::string_view data)
	{
		if (!m_streaming || index >= m_streaming->cells.Num() || m_streaming->requests[index].detail != detail)
		{
			return false;
		}
		auto& cell = m_streaming->cells[index];
		auto* world = GetWorld();
		TVector<GameObjectPtr> roots;
		if (detail != 0)
		{
			PrefabPtr prefab;
			try
			{
				const auto records = YAML::Load(std::string(data));
				if (!records.IsSequence() || records.size() == 0)
				{
					throw std::runtime_error("Empty streamed world.");
				}
				for (const auto& record : records)
				{
					prefab = PrefabPtr::Make(world->GetAllocator(), FileId::Invalid);
					prefab->Deserialize(record);
					auto root = world->Instantiate(prefab);
					prefab.ForcelyDestroyObject();
					if (!root)
					{
						throw std::runtime_error("Cannot instantiate a streamed prefab.");
					}
					root->MarkStreamed();
					roots.Add(std::move(root));
				}
			}
			catch (...)
			{
				if (prefab)
				{
					prefab.ForcelyDestroyObject();
				}
				for (auto& root : roots)
				{
					world->DestroyImmediate(root);
				}
				throw;
			}
			++m_streaming->stats.m_publications;
		}
		else
		{
			++m_streaming->stats.m_unloads;
		}
		for (auto& root : cell.roots)
		{
			world->DestroyImmediate(root);
		}
		cell.roots = std::move(roots);
		cell.detail = static_cast<EChunkDetail>(detail);
		return true;
	}

	void WorldStreamingComponent::EndPlay()
	{
		if (m_streaming)
		{
			for (auto& cell : m_streaming->cells)
			{
				for (auto& root : cell.roots)
				{
					if (root)
					{
						GetWorld()->Destroy(root);
					}
				}
			}
			m_streaming.Clear();
		}
	}

	Statistics WorldStreamingComponent::GetStatistics() const
	{
		if (!m_streaming)
		{
			return {};
		}
		auto result = m_streaming->stats;
		for (size_t i = 0; i < m_streaming->cells.Num(); ++i)
		{
			const auto& cell = m_streaming->cells[i];
			result.m_fullChunks += cell.detail == EChunkDetail::Full;
			result.m_proxyChunks += cell.detail == EChunkDetail::Proxy;
			result.m_farProxyChunks += cell.detail == EChunkDetail::ProxyFar;
			result.m_pendingChunks += static_cast<uint32_t>(cell.detail) != m_streaming->requests[i].detail;
			result.m_liveRoots += cell.roots.Num();
		}
		return result;
	}
}
