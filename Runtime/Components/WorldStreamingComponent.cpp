#include "WorldStreamingComponent.h"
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
		std::unique_ptr<WorldStreaming::WorldChunkStreamer> m_streamer;
		float m_reportTime = 0;
	};

	WorldStreamingComponent::WorldStreamingComponent() = default;
	WorldStreamingComponent::~WorldStreamingComponent() = default;

	void WorldStreamingComponent::BeginPlay()
	{
		if (m_manifestPath.empty())
		{
			return;
		}
		m_streaming = std::make_unique<State>();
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

	void WorldStreamingComponent::Tick(float deltaTime)
	{
		if (!m_streaming)
		{
			return;
		}
		if (m_streaming->m_task)
		{
			if (!m_streaming->m_task->IsFinished())
			{
				return;
			}
			const auto& loaded = m_streaming->m_task->GetResult();
			if (loaded.m_valid)
			{
				m_streaming->m_streamer = std::make_unique<WorldStreaming::WorldChunkStreamer>(GetWorld());
				m_streaming->m_streamer->SetManifest(loaded.m_manifest);
			}
			else
			{
				SAILOR_LOG_ERROR("World streaming: %s", loaded.m_diagnostic.c_str());
			}
			m_streaming->m_task = nullptr;
		}
		if (!m_streaming->m_streamer)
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
		m_streaming->m_streamer->Update(observer);
		m_streaming->m_reportTime += deltaTime;
		if (m_streaming->m_reportTime >= 5.0f)
		{
			m_streaming->m_reportTime = 0;
			const auto stats = GetStatistics();
			SAILOR_LOG("[WorldChunks] full=%u proxy=%u proxyFar=%u pending=%u roots=%u publications=%llu unloads=%llu evictedModels=%llu",
				stats.m_fullChunks, stats.m_proxyChunks, stats.m_farProxyChunks, stats.m_pendingChunks, stats.m_liveRoots,
				static_cast<unsigned long long>(stats.m_publications), static_cast<unsigned long long>(stats.m_unloads),
				static_cast<unsigned long long>(stats.m_evictedModels));
		}
	}

	void WorldStreamingComponent::EndPlay()
	{
		m_streaming.reset();
	}

	WorldStreaming::Statistics WorldStreamingComponent::GetStatistics() const
	{
		return m_streaming && m_streaming->m_streamer ? m_streaming->m_streamer->GetStatistics() : WorldStreaming::Statistics{};
	}
}
