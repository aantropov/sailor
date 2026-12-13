#pragma once

#if defined(SAILOR_WEBGPU)
#include "AssetRegistry/Texture/TextureImporter.h"
#include "FrameGraph/LocalReflection.h"
#else
#include "ECS/LightingReflection.h"
#endif
#include "RHI/Reflections.h"

namespace Sailor
{
	struct ReflectionProbeRenderStatus
	{
		uint64_t m_slotGeneration = 0u;
		uint64_t m_requestedGeneration = 0u;
		uint64_t m_publishedGeneration = 0u;
		uint64_t m_capturesSubmitted = 0u;
	};

#if defined(SAILOR_WEBGPU)
	using ReflectionProbeSource = TexturePtr;

	// JS consumes this table synchronously after Tick and acknowledges each
	// submitted capture. A recycled slot starts with a different generation.
	class ReflectionProbeRenderState final
	{
	public:
		struct Probe
		{
			glm::vec4 sphere{};
			uint32_t resolution = 0;
			uint32_t generation = 0;
			uint32_t requested = 0;
			uint32_t published = 0;
			uint32_t submitted = 0;
			const uint8_t* pixels = nullptr;
			int32_t width = 0;
			int32_t height = 0;
		};
		static_assert(sizeof(Probe) == 12 * sizeof(uint32_t));

		void Upsert(uint32_t slot, uint64_t generation, const Framegraph::LocalReflectionCaptureRequest& request,
			const TexturePtr& source)
		{
			auto& probe = m_probes[slot];
			if (probe.generation != generation)
			{
				probe = {};
				probe.generation = static_cast<uint32_t>(generation);
			}
			probe.sphere = request.m_parameters.m_positionBlend;
			probe.sphere.w *= 10.0f;
			probe.resolution = request.m_faceSize;
			probe.pixels = source ? source->GetDecodedData().GetData() : nullptr;
			probe.width = source ? source->GetWidth() : 0;
			probe.height = source ? source->GetHeight() : 0;
			if (source)
			{
				++probe.requested;
			}
		}

		void Request(uint32_t slot, uint64_t generation)
		{
			if (slot < m_probes.size() && generation && m_probes[slot].generation == generation && !m_probes[slot].pixels)
			{
				++m_probes[slot].requested;
			}
		}

		void Remove(uint32_t slot, uint64_t generation)
		{
			if (slot < m_probes.size() && m_probes[slot].generation == generation)
			{
				m_probes[slot] = {};
			}
		}

		ReflectionProbeRenderStatus GetStatus(uint32_t slot) const
		{
			if (slot >= m_probes.size())
			{
				return {};
			}
			const auto& probe = m_probes[slot];
			return { probe.generation, probe.requested, probe.published, probe.submitted };
		}

		Probe* GetProbes() { return m_probes.data(); }
		void Reset() { m_probes.fill({}); }

	private:
		std::array<Probe, RHI::MaxReflectionProbes> m_probes{};
	};
#else
	using ReflectionProbeSource = RHI::RHITexturePtr;

	// Retained by submissions; this state never retains its owning World or ECS.
	class ReflectionProbeRenderState final
	{
	public:
		SAILOR_API void Upsert(uint32_t slot, uint64_t slotGeneration,
			const Framegraph::LocalReflectionCaptureRequest& request,
			RHI::RHITexturePtr staticSource = {});
		SAILOR_API void Request(uint32_t slot, uint64_t slotGeneration);
		SAILOR_API void Remove(uint32_t slot, uint64_t slotGeneration);
		SAILOR_API void Reset();
		SAILOR_API RHI::RHISceneReflectionsSnapshotPtr GetSnapshot() const;
		SAILOR_API ReflectionProbeRenderStatus GetStatus(uint32_t slot) const;
		SAILOR_API TVector<TRefPtr<LocalReflectionCaptureJob>> Capture(const RHI::RHISceneViewPtr& source);
		SAILOR_API void Poll(const RHI::RHIFrameGraphPtr& graph);
		SAILOR_API void Cancel(const TRefPtr<LocalReflectionCaptureJob>& capture);

	private:
		struct Probe
		{
			Framegraph::LocalReflectionCaptureRequest m_request;
			RHI::RHITexturePtr m_staticSource;
			RHI::RHICubemapPtr m_specular;
			RHI::RHICubemapPtr m_sheen;
			glm::vec3 m_capturePosition{};
			uint64_t m_slotGeneration = 0u;
			uint64_t m_configuration = 0u;
			uint64_t m_pendingGeneration = 0u;
			uint64_t m_requestedGeneration = 0u;
			uint64_t m_publishedGeneration = 0u;
			uint64_t m_capturesSubmitted = 0u;
		};

		struct Work
		{
			uint32_t m_slot = 0u;
			uint64_t m_slotGeneration = 0u;
			uint64_t m_configuration = 0u;
			uint64_t m_generation = 0u;
			Framegraph::LocalReflectionCaptureRequest m_request;
			TRefPtr<LocalReflectionCaptureJob> m_capture;
			RHI::RHITexturePtr m_staticSource;
			RHI::RHICubemapPtr m_raw;
			RHI::RHICubemapPtr m_specular;
			RHI::RHICubemapPtr m_sheen;
			RHI::RHIFencePtr m_filterCompletion;
		};

		bool StartFiltering(Work& work);
		void PublishSnapshot();
		void EnsureWarmup();
		void CancelSlot(uint32_t slot);
		bool IsCurrent(const Work& work) const;

		mutable SpinLock m_lock;
		std::array<Probe, RHI::MaxReflectionProbes> m_probes{};
		std::array<uint64_t, RHI::MaxReflectionProbes> m_slotGenerations{};
		std::array<uint64_t, RHI::MaxReflectionProbes> m_configurations{};
		TVector<Work> m_work;
		RHI::RHISceneReflectionsSnapshotPtr m_snapshot;
		Tasks::TaskPtr<bool> m_warmup;
		ShaderSetPtr m_specularShader;
		ShaderSetPtr m_sheenShader;
		uint64_t m_generation = 0u;
		uint64_t m_revision = 0u;
	};
#endif
}
