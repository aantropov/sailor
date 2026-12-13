#include "Platform/Web/Package.h"
#include "Platform/Web/Assets.h"
#include "AssetRegistry/Texture/TextureStreamingInternal.h"
#include "RHI/Renderer.h"
#include "RHI/Texture.h"
#include <algorithm>
#include <bit>
#include <emscripten.h>

using namespace Sailor;
using namespace Sailor::Web;
using namespace Sailor::RHI;

namespace
{
	uint64_t ImageBytes(uint32_t w, uint32_t h, bool mips)
	{
		uint64_t pixels = uint64_t(w) * h;
		while (mips && (w > 1 || h > 1))
		{
			w = (std::max)(1u, w / 2);
			h = (std::max)(1u, h / 2);
			pixels += uint64_t(w) * h;
		}
		return ((pixels + 1023) / 1024) * 4096;
	}
}

uint32_t Package::RegisterImage(const Json& info, const Json& catalog, bool pinned)
{
	Image image;
	image.key = { info.at("file"), info.at("srgb"), info.at("mips"), info.at("repeat"), info.at("nearest") };
	const uint32_t* existing = nullptr;
	if (m_files.Find(image.key, existing))
	{
		return *existing;
	}
	image.fileId = FileId(info.at("fileId").get_ref<const std::string&>());
	const auto& file = image.key.file;
	image.pinned = pinned;
	if (pinned)
	{
		image.levels.Add(file);
	}
	else
	{
		const auto& levels = catalog.at(file);
		if (levels.empty() || levels.size() > std::size(image.state.m_measuredBytes))
		{
			throw std::runtime_error("Invalid texture levels for " + file);
		}
		image.state.m_width = levels.front().at("width");
		image.state.m_height = levels.front().at("height");
		for (const auto& level : levels)
		{
			const uint32_t w = level.at("width"), h = level.at("height");
			image.state.m_measuredBytes[image.levels.Num()] = ImageBytes(w, h, image.key.mips);
			image.levels.Add(level.at("file").get<std::string>());
		}
	}
	const auto id = uint32_t(m_images.Num());
	// Slots are stable across uploads and eviction. Zero is reserved for the renderer fallback.
	image.state.m_slot = id + 1;
	image.state.m_lastMip = static_cast<uint32_t>(image.levels.Num() - 1);
	m_files[image.key] = id;
	m_images.Add(std::move(image));
	if (pinned)
	{
		Fetch(id, 0);
	}
	return id;
}

void Package::Fetch(uint32_t id, uint32_t level)
{
	auto& image = m_images[id];
	if (image.pending != UINT32_MAX || image.state.m_residentMip == level)
	{
		return;
	}
	image.pending = level;
	++m_pending;
	EM_ASM({ Module.requestImage($0, UTF8ToString($1)); }, id, image.levels[level].c_str());
}

void Package::ImageReady(uint32_t id, uint32_t width, uint32_t height)
{
	auto& image = m_images[id];
	--m_pending;
	const auto level = std::exchange(image.pending, UINT32_MAX);
	if (!width || !height)
	{
		if (!image.texture)
		{
			throw std::runtime_error("Missing texture " + image.levels[level]);
		}
		++m_failures;
		image.retry = emscripten_get_now() + 5000;
		return;
	}
	auto& driver = Renderer::GetDriver();
	const uint32_t mips = image.key.mips ? std::bit_width((std::max)(width, height)) : 1u;
	auto texture = driver->CreateTexture(nullptr, 0, glm::ivec3(width, height, 1), mips, ETextureType::Texture2D,
		image.key.srgb ? EFormat::R8G8B8A8_SRGB : EFormat::R8G8B8A8_UNORM,
		image.key.nearest ? ETextureFiltration::Nearest : ETextureFiltration::Linear,
		image.key.repeat ? ETextureClamping::Repeat : ETextureClamping::Clamp,
		Sampled_Bit | ColorAttachment_Bit | TextureTransferDst_Bit);
	// The browser decoder owns the ImageBitmap until this synchronous upload returns.
	EM_ASM({
		const source = Module.decodedImage;
		Module.preinitializedWebGPUDevice.queue.copyExternalImageToTexture(
			{ source }, { texture: WebGPU.getJsObject($0) }, [source.width, source.height]);
	}, texture->m_webgpu.m_image.Get());
	if (mips > 1)
	{
		auto cmd = driver->CreateCommandList(false, ECommandListQueue::Graphics);
		auto* commands = Renderer::GetDriverCommands();
		commands->BeginCommandList(cmd, true);
		commands->GenerateMipMaps(cmd, texture);
		commands->EndCommandList(cmd);
		driver->SubmitCommandList(cmd);
	}
	auto& state = image.state;
	if (image.pinned)
	{
		state.m_width = width;
		state.m_height = height;
	}
	m_imageBytes -= state.m_residentBytes;
	state.SetResident(level, ImageBytes(width, height, image.key.mips));
	m_imageBytes += state.m_residentBytes;
	image.texture = std::move(texture);
	if (!image.asset && !App::GetSubmodule<TextureImporter>()->LoadTexture_Immediate(image.fileId, image.asset))
	{
		throw std::runtime_error("Missing texture metadata for " + image.key.file);
	}
	image.asset.DynamicCast<PackagedTexture>()->SetResident(image.texture, state, image.key.mips, m_streaming && !image.pinned);
	for (const auto& user : image.users)
	{
		driver->UpdateShaderBinding(user.m_first, user.m_second, image.texture);
	}
}

void Package::Stream(TextureStreaming::Controller& controller)
{
	using namespace TextureStreaming;
	auto& stats = controller.m_stats;
	stats.m_pinnedBytes = 0;
	stats.m_failures = m_failures;
	auto& plan = controller.m_plan;
	plan.Clear(false);
	for (auto& image : m_images)
	{
		auto& state = image.state;
		if (image.pinned)
		{
			stats.m_pinnedBytes += state.m_residentBytes;
		}
		else if (image.texture)
		{
			// Only the registry and this package may own an evictable image.
			state.m_bCanEvict = m_frame - image.held > 2 && image.pending == NoMip &&
				image.asset.GetNumRetainedReferences() == 2;
			plan.Add(&state);
		}
	}
	const auto available = controller.ChooseMips();
	for (auto* state : plan)
	{
		auto& image = m_images[state->m_slot - 1];
		if (state->m_targetMip == NoMip)
		{
			for (const auto& user : image.users)
			{
				Renderer::GetDriver()->UpdateShaderBinding(user.m_first, user.m_second, Renderer::GetDriver()->GetDefaultTexture());
			}
			m_imageBytes -= state->m_residentBytes;
			state->SetResident(NoMip, 0);
			image.asset.DynamicCast<PackagedTexture>()->SetResident({}, *state, false, false);
			image.asset.Clear();
			App::GetSubmodule<TextureImporter>()->UnloadAsset(image.fileId);
			image.texture.Clear();
			++stats.m_evictions;
			continue;
		}
		stats.m_residentBytes += state->m_residentBytes;
		++stats.m_resident;
		if (state->m_bShadowOnly)
		{
			stats.m_shadowOnlyBytes += state->m_residentBytes;
		}
	}
	for (const auto& image : m_images)
	{
		if (image.pending != NoMip)
		{
			stats.m_pendingBytes += image.state.Bytes(image.pending);
			++stats.m_pending;
		}
	}
	controller.PrepareUploads();
	const double now = emscripten_get_now();
	for (const auto* state : plan)
	{
		if (m_pending >= 4)
		{
			break;
		}
		const auto id = state->m_slot - 1;
		const auto& image = m_images[id];
		if (image.pending != NoMip || image.retry > now)
		{
			continue;
		}
		const auto mip = state->NextMip();
		const auto reservation = state->Bytes(mip);
		const auto committed = stats.m_residentBytes + stats.m_pendingBytes;
		const bool refine = mip < state->m_residentMip;
		if (committed + reservation > available &&
			(stats.m_pending || (refine && committed - state->m_residentBytes + reservation > available)))
		{
			continue;
		}
		Fetch(id, mip);
		stats.m_pendingBytes += reservation;
		++stats.m_pending;
		refine ? ++stats.m_promotions : ++stats.m_demotions;
	}
}
