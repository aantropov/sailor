#pragma once

#include "Components/Component.h"
#include "WorldStreaming/WorldChunkStreamer.h"
#include "Memory/UniquePtr.hpp"

namespace Sailor
{
	class WorldStreamingComponent final : public Component
	{
		SAILOR_REFLECTABLE(WorldStreamingComponent)

	public:
		SAILOR_API WorldStreamingComponent();
		SAILOR_API ~WorldStreamingComponent() override;
		SAILOR_API void Tick(float deltaTime) override;
		SAILOR_API void EditorTick(float deltaTime) override;
		SAILOR_API void EndPlay() override;
		const std::string& GetManifestPath() const { return m_manifestPath; }
		SAILOR_API void SetManifestPath(const std::string& path);
		GameObjectPtr GetObserver() const { return m_observer; }
		void SetObserver(GameObjectPtr observer) { m_observer = std::move(observer); }
		SAILOR_API WorldStreaming::Statistics GetStatistics() const;
#if defined(SAILOR_WEBGPU)
		struct Request
		{
			float distance;
			uint32_t detail;
		};
		void Configure(std::string_view manifest);
		const Request* GetRequests() const;
		bool Publish(size_t index, uint32_t detail, std::string_view data);
#endif

	private:
		void RequestManifest();
		struct State;
		TUniquePtr<State> m_streaming;
		std::string m_manifestPath;
		GameObjectPtr m_observer;
	};
}

REFL_AUTO(
	type(Sailor::WorldStreamingComponent, bases<Sailor::Component>),
	func(GetManifestPath, property("manifestPath")),
	func(SetManifestPath, property("manifestPath")),
	func(GetObserver, property("observer")),
	func(SetObserver, property("observer"))
)
