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
		SAILOR_API static void CollectDependencies(const YAML::Node& props, WorldDependencies& out);

		SAILOR_API WorldStreamingComponent();
		SAILOR_API ~WorldStreamingComponent() override;
		SAILOR_API void Tick(float deltaTime) override;
		SAILOR_API void EditorTick(float deltaTime) override;
		SAILOR_API void EndPlay() override;
		const std::string& GetManifestPath() const { return m_manifestPath; }
		SAILOR_API void SetManifestPath(const std::string& path);
		GameObjectPtr GetObserver() const { return m_observer; }
		void SetObserver(GameObjectPtr observer) { m_observer = std::move(observer); }
		SAILOR_API bool PrepareManifest();
		SAILOR_API WorldStreaming::Statistics GetStatistics() const;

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
