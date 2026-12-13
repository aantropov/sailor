#include "TextureStreaming.h"
#include "TextureStreamingInternal.h"
#include "ECS/CameraECS.h"
#include "GraphicsDriver/Vulkan/VulkanImageView.h"
#include "RHI/Mesh.h"
#include "RHI/Texture.h"
#include "RHI/SceneView.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace Sailor::TextureStreaming
{
	void State::SetResident(uint32_t mip, uint64_t bytes)
	{
		m_residentMip = mip;
		m_residentBytes = bytes;
		if (mip != NoMip)
		{
			m_measuredBytes[mip] = bytes;
		}
	}

	uint32_t State::MipForSize(uint32_t pixels) const
	{
		const uint32_t edge = (std::max)(m_width, m_height);
		return std::bit_width((std::max)(1u, edge / (std::max)(1u, pixels))) - 1u;
	}

	uint64_t State::Bytes(uint32_t mip) const
	{
		if (mip == NoMip)
		{
			return 0;
		}
		if (mip == m_residentMip && m_residentBytes)
		{
			return m_residentBytes;
		}
		if (m_measuredBytes[mip])
		{
			return m_measuredBytes[mip];
		}
		uint64_t bytes = 0;
		uint32_t width = (std::max)(1u, m_width >> mip);
		uint32_t height = (std::max)(1u, m_height >> mip);
		for (;;)
		{
			bytes += uint64_t(width) * height * 4u;
			if (width == 1u && height == 1u)
			{
				break;
			}
			width = (std::max)(1u, width / 2u);
			height = (std::max)(1u, height / 2u);
		}
		// Estimate until the driver reports the allocation for this image.
		return (bytes + 4095u) & ~uint64_t(4095u);
	}

	uint32_t State::NextMip() const
	{
		if (m_residentMip == NoMip)
		{
			return (std::max)(PreviewMip((std::max)(m_width, m_height)), m_targetMip);
		}
		return m_targetMip < m_residentMip ? m_residentMip - 1u : m_targetMip;
	}

	void Plan(TVector<State*>& textures, uint64_t budgetBytes, uint64_t hysteresisBytes,
		double now, bool& trimming)
	{
		uint64_t wanted = 0;
		uint64_t resident = 0;
		for (State* texture : textures)
		{
			auto& t = *texture;
			t.m_targetMip = t.m_residentMip;
			if (t.m_pixels || t.m_bShadowOnly)
			{
				t.m_targetMip = (std::min)(t.m_targetMip, t.MipForSize((std::max)(PreviewSize, t.m_pixels)));
			}
			wanted += t.Bytes(t.m_targetMip);
			resident += t.m_residentBytes;
		}
		const uint64_t low = budgetBytes - (std::min)(budgetBytes, hysteresisBytes);
		trimming = wanted > budgetBytes || (trimming && resident > low);
		if (!trimming)
		{
			return;
		}

		// Cold images first, then excess detail on the smallest visible objects.
		std::sort(textures.begin(), textures.end(), [](const State* a, const State* b)
			{
				if (a->m_pixels != b->m_pixels)
				{
					return a->m_pixels < b->m_pixels;
				}
				if (!a->m_pixels && a->m_lastSeen != b->m_lastSeen)
				{
					return a->m_lastSeen < b->m_lastSeen;
				}
				return a->m_slot < b->m_slot;
			});
		auto reduce = [&](State& t, uint32_t mip)
			{
				if (mip > t.m_targetMip)
				{
					wanted -= t.Bytes(t.m_targetMip);
					t.m_targetMip = mip;
					wanted += t.Bytes(mip);
				}
			};
		for (State* t : textures)
		{
			if (wanted <= low)
			{
				return;
			}
			if (!t->m_pixels && !t->m_bShadowOnly && now - t->m_lastSeen >= IdleSeconds)
			{
				// Off-screen materials can return before the next demand sample.
				reduce(*t, t->m_bCanEvict ? NoMip : PreviewMip((std::max)(t->m_width, t->m_height)));
			}
		}
		for (State* t : textures)
		{
			if (wanted <= low)
			{
				return;
			}
			reduce(*t, t->MipForSize((std::max)(PreviewSize, t->m_pixels)));
		}

		// Lower the shared preview size one level at a time. Otherwise each sample
		// strips another mip from cold images that are already smaller than their peers.
		for (uint32_t edge = PreviewSize; edge && wanted > low; edge /= 2u)
		{
			bool changed = true;
			while (wanted > low && changed)
			{
				changed = false;
				for (State* t : textures)
				{
					if (wanted <= low)
					{
						return;
					}
					const auto limit = PreviewMip((std::max)(t->m_width, t->m_height), edge);
					if (t->m_targetMip < limit)
					{
						reduce(*t, t->m_targetMip + 1u);
						changed = true;
					}
				}
			}
		}
	}

	uint64_t Controller::ChooseMips()
	{
		m_stats.m_residentBytes = m_stats.m_pendingBytes = m_stats.m_retiringBytes = 0;
		m_stats.m_shadowOnly = 0;
		m_stats.m_shadowOnlyBytes = 0;
		m_stats.m_visible = m_stats.m_pending = m_stats.m_resident = 0;
		for (const auto& active : m_active)
		{
			const auto pixels = active->m_slot < m_demand.Num() ? m_demand[active->m_slot] : 0u;
			active->m_pixels = pixels ? (std::max)(PreviewSize, std::bit_ceil(pixels)) : 0u;
			active->m_bShadowOnly = !pixels && active->m_slot < m_shadowDemand.Num() && m_shadowDemand[active->m_slot];
			m_stats.m_visible += pixels != 0;
			m_stats.m_shadowOnly += active->m_bShadowOnly;
			if (pixels || active->m_bShadowOnly || active->m_lastSeen < 0.0)
			{
				active->m_lastSeen = m_time;
			}
			m_plan.Add(active.GetRawPtr());
		}
		const uint64_t available = m_stats.m_budgetBytes - (std::min)(m_stats.m_pinnedBytes, m_stats.m_budgetBytes);
		// Scale the first RGBA8 mip chain to the space available per image.
		const uint64_t headroom = (std::min)(available, m_stats.m_hysteresisBytes);
		const uint64_t perTexture = (available - headroom) / (std::max)(size_t(1), m_active.Num());
		uint32_t preview = PreviewSize;
		while (preview > 1 && preview * preview * 16u / 3u > perTexture)
		{
			preview /= 2;
		}
		m_previewSize.store(preview);
		Plan(m_plan, available, m_stats.m_hysteresisBytes, m_time, m_bTrimming);
		return available;
	}

	void Controller::PrepareUploads()
	{
		m_retiring.RemoveAll([](const auto& image)
			{
				// Queued Vulkan descriptors can hold the view after releasing the RHI wrapper.
				const auto& view = image->m_vulkan.m_imageView;
				return !image.IsShared() && (!view || !view.IsShared());
			});
		for (const auto& image : m_retiring)
		{
			m_stats.m_retiringBytes += image->GetSize();
		}

		// Reclaim excess detail before refining large surfaces.
		m_plan.RemoveAll([](const State* t)
			{
				return t->m_targetMip == t->m_residentMip || t->m_targetMip == NoMip;
			});
		std::sort(m_plan.begin(), m_plan.end(), [](const State* a, const State* b)
			{
				const bool demote = a->m_targetMip > a->m_residentMip;
				if (demote != (b->m_targetMip > b->m_residentMip))
				{
					return demote;
				}
				return a->m_pixels != b->m_pixels ? a->m_pixels > b->m_pixels : a->m_slot < b->m_slot;
			});
	}
}

Sailor::TextureStreaming::Stats Sailor::TextureImporter::GetStreamingStats() const
{
	return m_streaming ? m_streaming->m_stats : TextureStreaming::Stats{};
}

void Sailor::TextureImporter::UpdateStreamingDemand(const RHI::RHISceneView& scene)
{
	if (!m_streaming)
	{
		return;
	}
	auto& controller = *m_streaming;
	controller.m_time += scene.m_deltaTime;
	if (controller.m_time < controller.m_nextSample)
	{
		return;
	}
	controller.m_nextSample = controller.m_time + 0.05;
	controller.m_bSampled = true;
	auto& demand = controller.m_demand;
	demand.Resize(GetTextureSamplersCount());
	std::fill(demand.begin(), demand.end(), 0u);
	auto& masks = controller.m_shadowDemand;
	masks.Resize(demand.Num());
	std::fill(masks.begin(), masks.end(), uint8_t{});
	for (const auto slot : scene.m_shadowTextureSamplers)
	{
		if (slot && slot < masks.Num())
		{
			masks[slot] = 1u;
		}
	}
	auto request = [&](uint32_t slot, uint32_t pixels)
		{
			if (slot && slot < demand.Num())
			{
				demand[slot] = (std::max)(demand[slot], pixels);
			}
		};
	for (const auto& view : scene.m_snapshots)
	{
		if (!view.m_camera || view.m_cameraIndex >= scene.m_cameraRenderExtents.Num())
		{
			continue;
		}
		const auto extent = scene.m_cameraRenderExtents[view.m_cameraIndex];
		if (extent.x <= 1 || extent.y <= 1)
		{
			continue;
		}
		const auto& camera = *view.m_camera;
		auto projectedSize = [&](const Math::AABB& bounds)
			{
				const float coverage = RHI::CalculateScreenCoverage(bounds, camera.GetViewMatrix(), camera.GetProjectionMatrix());
				return static_cast<uint32_t>(std::ceil(std::sqrt(coverage * extent.x * extent.y)));
			};
		for (const auto& proxy : view.m_proxies)
		{
			const auto* source = proxy.GetSource();
			for (size_t i = 0; i < source->m_materialTextureSamplers.Num(); ++i)
			{
				// One chunk can cover the screen while individual facades are tiny.
				auto bounds = proxy.GetWorldBounds();
				if (source->m_meshes.Num() > 1 && i < source->m_meshes.Num() &&
					source->m_meshes[i] && source->m_meshes[i]->m_bounds.IsValid())
				{
					bounds = source->m_meshes[i]->m_bounds;
					bounds.Apply(proxy.ResolveMeshWorldMatrix(i));
				}
				const auto pixels = projectedSize(bounds);
				for (const uint32_t slot : source->m_materialTextureSamplers[i])
				{
					request(slot, pixels);
				}
			}
			for (const auto& group : source->m_instancedGroups)
			{
				const auto pixels = projectedSize(proxy.GetWorldBounds());
				for (const auto& samplers : group.m_materialTextureSamplers)
				{
					for (const uint32_t slot : samplers)
					{
						request(slot, pixels);
					}
				}
			}
		}
	}
}
