#include "WorldStreamingComponent.h"
#include "AssetRegistry/World/WorldDependencies.h"
#include "Math/Bounds.h"
#include "AssetRegistry/AssetRegistry.h"
#include "Engine/GameObject.h"
#include "Engine/World.h"
#include "ECS/CameraECS.h"
#include "ECS/TransformECS.h"
#include "Core/LogMacros.h"

namespace Sailor
{
	struct WorldStreamingComponent::State final
	{
		struct LoadedManifest final
		{
			WorldStreaming::Manifest m_manifest;
			std::string m_diagnostic;
			bool m_valid = false;
		};
		Tasks::TaskPtr<LoadedManifest> m_task;
		TUniquePtr<WorldStreaming::WorldChunkStreamer> m_streamer;
		Math::Frustum m_view;
		float m_reportTime = 0;
	};

	WorldStreamingComponent::WorldStreamingComponent() = default;
	WorldStreamingComponent::~WorldStreamingComponent() = default;

	void WorldStreamingComponent::SetManifestPath(const std::string& path)
	{
		if (m_manifestPath != path)
		{
			m_streaming.Clear();
			m_manifestPath = path;
		}
	}

	void WorldStreamingComponent::RequestManifest()
	{
		m_streaming = TUniquePtr<State>::Make();
		const std::string path = m_manifestPath;
		m_streaming->m_task = Tasks::CreateTaskWithResult<State::LoadedManifest>("Load world chunks"_h,
			[path]()
			{
				State::LoadedManifest result;
				std::string text;
				if (!App::GetSubmodule<AssetRegistry>()->ReadContentText(path, text))
				{
					result.m_diagnostic = "cannot read chunk manifest: " + path;
					return result;
				}
				result.m_valid = WorldStreaming::ParseManifest(text, result.m_manifest, result.m_diagnostic);
				return result;
			}, EThreadType::Worker);
		m_streaming->m_task->Run();
	}

	void WorldStreamingComponent::EditorTick(float deltaTime)
	{
		if (!m_bBeginPlayCalled && m_bDependenciesResolved)
		{
			Tick(deltaTime);
		}
	}

	bool WorldStreamingComponent::PrepareManifest()
	{
		if (!m_streaming)
		{
			if (m_manifestPath.empty())
			{
				return false;
			}
			RequestManifest();
		}
		if (m_streaming->m_task)
		{
			if (!m_streaming->m_task->IsFinished())
			{
				return false;
			}
			const auto& loaded = m_streaming->m_task->GetResult();
			if (loaded.m_valid)
			{
				m_streaming->m_streamer = TUniquePtr<WorldStreaming::WorldChunkStreamer>::Make(GetWorld());
				m_streaming->m_streamer->SetManifest(loaded.m_manifest);
			}
			else
			{
				SAILOR_LOG_ERROR("World streaming: %s", loaded.m_diagnostic.c_str());
			}
			m_streaming->m_task = nullptr;
		}
		return bool(m_streaming->m_streamer);
	}

	void WorldStreamingComponent::Tick(float deltaTime)
	{
		if (!PrepareManifest())
		{
			return;
		}
		Math::Transform transform;
		CameraData camera;
		const bool hasCamera = GetWorld()->GetECS<CameraECS>()->TryGetActiveCamera(transform, camera);
		if (!hasCamera && !m_observer)
		{
			return;
		}
		if (hasCamera)
		{
			m_streaming->m_view.ExtractFrustumPlanes(transform.Matrix(), camera.GetAspect(), camera.GetFov(),
				camera.GetZNear(), camera.GetZFar());
		}
		const auto observer = m_observer ? glm::vec3(m_observer->GetTransformComponent().GetWorldPosition()) :
			glm::vec3(transform.m_position);
		m_streaming->m_streamer->Update(observer, hasCamera ? &m_streaming->m_view : nullptr);
		m_streaming->m_reportTime += deltaTime;
		if (m_streaming->m_reportTime >= 5.0f)
		{
			m_streaming->m_reportTime = 0;
			const auto stats = GetStatistics();
			SAILOR_LOG("[WorldChunks] full=%u proxy=%u proxyFar=%u pending=%u roots=%u publications=%llu unloads=%llu",
				stats.m_fullChunks, stats.m_proxyChunks, stats.m_farProxyChunks, stats.m_pendingChunks, stats.m_liveRoots,
				static_cast<unsigned long long>(stats.m_publications), static_cast<unsigned long long>(stats.m_unloads));
		}
	}

	void WorldStreamingComponent::EndPlay()
	{
		m_streaming.Clear();
	}

	WorldStreaming::Statistics WorldStreamingComponent::GetStatistics() const
	{
		return m_streaming && m_streaming->m_streamer ? m_streaming->m_streamer->GetStatistics() : WorldStreaming::Statistics{};
	}
}

void Sailor::WorldStreamingComponent::CollectDependencies(const YAML::Node& props, WorldDependencies& out)
{
	out.manifests.Insert(props["manifestPath"].as<std::string>());
}
