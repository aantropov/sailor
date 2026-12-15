#include "RHI/Material.h"
#include "Platform/Web/Package.h"
#include "Platform/Web/Assets.h"
#include "AssetRegistry/Material/MaterialImporter.h"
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

uint32_t Package::RegisterImage(FileId uid, bool pinned, bool dither)
{
	const auto& record = AssetRegistry::Source::Get().m_entries[uid].data;
	const auto* info = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<TextureAssetInfoPtr>(uid);
	if (!info || !record["file"])
	{
		throw std::runtime_error("Missing texture " + uid.ToString());
	}
	Image image;
	image.key = { record["file"].Scalar(), !dither && IsSrgbFormat(info->GetFormat()),
		!dither && info->ShouldGenerateMips(), info->GetClamping() == ETextureClamping::Repeat,
		info->GetFiltration() == ETextureFiltration::Nearest };
	const uint32_t* existing = nullptr;
	if (m_files.Find(image.key, existing))
	{
		return *existing;
	}
	image.fileId = uid;
	const auto& file = image.key.file;
	image.pinned = pinned;
	if (pinned)
	{
		image.levels.Add(file);
	}
	else
	{
		const auto levels = record["levels"];
		if (!levels.IsSequence() || !levels.size() || levels.size() > std::size(image.state.m_measuredBytes))
		{
			throw std::runtime_error("Invalid texture levels for " + file);
		}
		uint32_t w = record["width"].as<uint32_t>(), h = record["height"].as<uint32_t>();
		image.state.m_width = w;
		image.state.m_height = h;
		for (const auto& level : levels)
		{
			image.state.m_measuredBytes[image.levels.Num()] = ImageBytes(w, h, image.key.mips);
			image.levels.Add(level.Scalar());
			w = (std::max)(1u, w / 2);
			h = (std::max)(1u, h / 2);
		}
	}
	auto& source = AssetRegistry::Source::Get();
	const auto slot = source.RegisterSampler(image.fileId, Renderer::GetDriver()->GetDefaultTexture());
	image.state.m_slot = slot;
	image.state.m_lastMip = static_cast<uint32_t>(image.levels.Num() - 1);
	const auto id = slot - 1;
	m_files[image.key] = id;
	// Render targets and panoramas use the same table but need no HTTP requests.
	m_images.Resize(slot);
	m_images[id] = std::move(image);
	const auto cached = source.m_entries[m_images[id].fileId].cached.DynamicCast<PackagedTexture>();
	if (pinned || cached)
	{
		RequestImage(slot, cached && cached->m_direct);
	}
	return id;
}

bool Package::RequestImage(uint32_t slot, bool direct)
{
	if (!slot || slot > m_images.Num() || m_images[slot - 1].levels.IsEmpty())
	{
		return false;
	}
	auto& image = m_images[slot - 1];
	image.held = m_frame;
	if (direct && !image.direct)
	{
		image.direct = true;
		if (image.asset && image.state.m_residentMip == 0)
		{
			image.asset.DynamicCast<PackagedTexture>()->SetResident(image.texture, image.state, image.key.mips, false);
		}
	}
	if (!image.texture || (image.direct && image.state.m_residentMip != 0 && image.retry <= emscripten_get_now()))
	{
		Fetch(slot - 1, m_streaming && !image.direct ? image.state.m_lastMip : 0);
	}
	return bool(image.texture);
}

bool Package::ReleaseImage(uint32_t slot, bool force)
{
	if (!slot || slot > m_images.Num())
	{
		return true;
	}
	auto& image = m_images[slot - 1];
	if (!image.texture)
	{
		return image.pending == TextureStreaming::NoMip;
	}
	if (!image.CanEvict(m_frame))
	{
		return false;
	}
	auto& driver = Renderer::GetDriver();
	for (const auto& user : image.users)
	{
		driver->UpdateShaderBinding(user.m_first->GetBindings(), user.m_second, driver->GetDefaultTexture());
	}
	if (m_streaming && !force && !image.direct)
	{
		++m_streaming->m_stats.m_evictions;
	}
	image.direct = false;
	m_imageBytes -= image.state.m_residentBytes;
	image.state.SetResident(TextureStreaming::NoMip, 0);
	image.asset.Clear();
	image.texture.Clear();
	return true;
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
		if (m_streaming)
		{
			++m_streaming->m_stats.m_failures;
		}
		image.retry = emscripten_get_now() + 5000;
		return;
	}
	if (image.direct && level != 0)
	{
		// A direct request may have arrived while an HTTP preview was in flight.
		Fetch(id, 0);
		if (image.texture)
		{
			return;
		}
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
	if (m_streaming && !image.direct)
	{
		m_streaming->RecordReplacement(state.m_residentMip, level);
	}
	m_imageBytes -= state.m_residentBytes;
	state.SetResident(level, ImageBytes(width, height, image.key.mips));
	m_imageBytes += state.m_residentBytes;
	image.texture = std::move(texture);
	auto& source = AssetRegistry::Source::Get();
	source.SetSampler(state.m_slot, image.texture);
	// A renderer can sample the same file with different filtering or color
	// space. Only the canonical material binding publishes the Texture asset.
	if (source.m_entries[image.fileId].sampler == state.m_slot)
	{
		if (!image.asset && !App::GetSubmodule<TextureImporter>()->LoadTexture(image.fileId, image.asset, true))
		{
			throw std::runtime_error("Missing texture metadata for " + image.key.file);
		}
		image.asset.DynamicCast<PackagedTexture>()->SetResident(image.texture, state, image.key.mips, m_streaming && !image.pinned && (!image.direct || level != 0));
	}
	for (const auto& user : image.users)
	{
		driver->UpdateShaderBinding(user.m_first->GetBindings(), user.m_second, image.texture);
	}
	auto waiting = std::move(image.waiting);
	for (auto& material : waiting)
	{
		if (material && material->IsDirty())
		{
			material->UpdateRHIResourceAndUniforms();
		}
	}
}

void Package::Stream()
{
	using namespace TextureStreaming;
	auto& controller = *m_streaming;
	auto& stats = controller.m_stats;
	stats.m_pinnedBytes = 0;
	auto& plan = controller.m_plan;
	plan.Clear(false);
	for (auto& image : m_images)
	{
		auto& state = image.state;
		if (image.pinned || image.direct)
		{
			stats.m_pinnedBytes += state.m_residentBytes;
		}
		else if (image.texture)
		{
			state.m_bCanEvict = image.CanEvict(m_frame);
			plan.Add(&state);
		}
	}
	const auto available = controller.ChooseMips();
	for (auto* state : plan)
	{
		auto& image = m_images[state->m_slot - 1];
		if (state->m_targetMip == NoMip)
		{
			// Count this image until collection actually releases it.
			App::GetSubmodule<TextureImporter>()->UnloadAsset(image.fileId);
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
		const auto reservation = controller.UploadReservation(*state, mip, available);
		if (!reservation)
		{
			continue;
		}
		Fetch(id, mip);
		stats.m_pendingBytes += reservation;
		++stats.m_pending;
	}
}
