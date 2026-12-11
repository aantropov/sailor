#pragma once

#include "Components/Component.h"
#include "WorldStreaming/WorldChunkStreamer.h"
#include <memory>

namespace Sailor
{
	class WorldStreamingComponent final : public Component
	{
		SAILOR_REFLECTABLE(WorldStreamingComponent)

	public:
		SAILOR_API WorldStreamingComponent();
		SAILOR_API ~WorldStreamingComponent() override;
		SAILOR_API void BeginPlay() override;
		SAILOR_API void Tick(float deltaTime) override;
		SAILOR_API void EndPlay() override;
		const std::string& GetManifestPath() const { return m_manifestPath; }
		void SetManifestPath(const std::string& path) { m_manifestPath = path; }
		GameObjectPtr GetObserver() const { return m_observer; }
		void SetObserver(GameObjectPtr observer) { m_observer = std::move(observer); }
		SAILOR_API WorldStreaming::Statistics GetStatistics() const;

	private:
		struct State;
		std::unique_ptr<State> m_streaming;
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
