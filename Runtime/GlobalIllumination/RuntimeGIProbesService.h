#pragma once

#include "GlobalIllumination/GIProbesBaker.h"
#include "GlobalIllumination/RuntimeGIProbesSettings.h"
#include "Math/Bounds.h"
#include "Memory/SharedPtr.hpp"
#include "Memory/UniquePtr.hpp"

#include <cstdint>
#include <string>

namespace Sailor
{
	enum class ERuntimeGIProbesLifecycle : uint8_t
	{
		Disabled = 0u,
		PreparingScene,
		Tracing,
		Ready,
		Paused,
		Throttled,
		Failed
	};

	// A zero vertical FOV means that the caller has no camera frustum.
	struct RuntimeGIProbeView
	{
		glm::quat m_rotation{1, 0, 0, 0};
		float m_verticalFov = 0.0f;
		float m_aspect = 1.0f;
		float m_near = 0.1f;
		float m_far = 1000.0f;
	};

	struct SAILOR_SHARED_API RuntimeGIProbesStartRequest final
	{
		RuntimeGIProbesSettings m_worldSettings{};
		RuntimeGIProbesQualitySettings m_qualitySettings{};
		TSharedPtr<IGIProbeBakeRaySampler> m_sampler{};
		glm::vec3 m_priorityPosition{};
		RuntimeGIProbeView m_view{};
		Math::AABB m_geometryBounds{};
		uint64_t m_geometryGeneration = 1u;
		uint64_t m_lightingGeneration = 1u;
		uint32_t m_randomSeed = 0u;
		bool m_bReuseExistingProbes = true;
	};

	struct SAILOR_SHARED_API RuntimeGIProbesStatus final
	{
		ERuntimeGIProbesLifecycle m_lifecycle =
			ERuntimeGIProbesLifecycle::Disabled;
		uint64_t m_sceneGeneration = 0u;
		uint64_t m_lightingGeneration = 0u;
		uint64_t m_publishedRevision = 0u;
		uint32_t m_capacity = 0u;
		uint32_t m_activeProbeCount = 0u;
		uint32_t m_readyProbeCount = 0u;
		uint32_t m_workerCount = 0u;
		// Full packed GPU payload, not the bytes uploaded by a particular frame.
		uint64_t m_publishedBytes = 0u;
		float m_coverage = 0.0f;
		float m_refinement = 0.0f;
		bool m_bEnabled = false;
		bool m_bPaused = false;
		std::string m_diagnostic{};
	};

	class SAILOR_SHARED_API RuntimeGIProbesService final
	{
	public:
		RuntimeGIProbesService();
		~RuntimeGIProbesService();

		RuntimeGIProbesService(const RuntimeGIProbesService&) = delete;
		RuntimeGIProbesService& operator=(
			const RuntimeGIProbesService&) = delete;

		bool Start(
			const RuntimeGIProbesStartRequest& request,
			std::string& outDiagnostic);
		bool Restart(std::string& outDiagnostic);
		void Disable() noexcept;
		void SetPaused(bool bPaused) noexcept;
		void SetWorkAllowed(bool bAllowed) noexcept;
		void Tick(float deltaTimeSeconds = 1.0f / 60.0f);

		GIProbesDataPtr GetPublishedData() const;
		RuntimeGIProbesStatus GetStatus() const;

	private:
		friend class RuntimeGIProbesServiceTestAccess;
		struct Impl;
		// GetStatus refreshes cached progress under the implementation lock.
		mutable TUniquePtr<Impl> m_impl;
	};
}
