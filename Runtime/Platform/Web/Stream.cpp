#include "Platform/Web/Package.h"
#include "Platform/Web/Assets.h"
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
		image.levels.Add({ file });
	}
	else
	{
		for (const auto& level : catalog.at(file))
		{
			const uint32_t w = level.at("width"), h = level.at("height");
			image.levels.Add({ level.at("file").get<std::string>(), (std::max)(w, h), ImageBytes(w, h, image.key.mips) });
		}
	}
	const auto id = uint32_t(m_images.Num());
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
	if (image.pending != UINT32_MAX || image.resident == level)
	{
		return;
	}
	image.pending = level;
	++m_pending;
	EM_ASM({ Module.requestImage($0, UTF8ToString($1)); }, id, image.levels[level].file.c_str());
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
			throw std::runtime_error("Missing texture " + image.levels[level].file);
		}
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
	image.levels[level].bytes = ImageBytes(width, height, image.key.mips);
	image.resident = level;
	image.texture = std::move(texture);
	if (!image.asset && !App::GetSubmodule<TextureImporter>()->LoadTexture_Immediate(image.fileId, image.asset))
	{
		throw std::runtime_error("Missing texture metadata for " + image.key.file);
	}
	image.asset.DynamicCast<PackagedTexture>()->SetResident(image.texture, width, height);
	for (const auto& user : image.users)
	{
		driver->UpdateShaderBinding(user.m_first, user.m_second, image.texture);
	}
}

void Package::Stream(double now)
{
	struct Reduction
	{
		float cost;
		uint32_t id, level;
	};
	uint64_t wanted = 0, used = 0;
	TVector<uint32_t> resident;
	for (uint32_t id = 0; id < m_images.Num(); ++id)
	{
		auto& image = m_images[id];
		if (!image.texture)
		{
			continue;
		}
		const auto bytes = image.levels[image.resident].bytes;
		used += image.pending == UINT32_MAX ? bytes : (std::max)(bytes, image.levels[image.pending].bytes);
		if (image.pinned)
		{
			wanted += bytes;
			continue;
		}
		resident.Add(id);
		if (image.seen != m_frame)
		{
			image.pixels = 0;
		}
		image.target = image.resident;
		while (image.target && image.levels[image.target].edge < image.pixels)
		{
			--image.target;
		}
		wanted += image.levels[image.target].bytes;
	}
	const auto low = m_budget - (std::min)(m_budget, m_hysteresis);
	m_trimming = wanted > m_budget || (m_trimming && used > low);
	std::sort(resident.begin(), resident.end(), [&](uint32_t a, uint32_t b)
	{
		if (m_images[a].pixels == m_images[b].pixels)
		{
			return m_images[a].seen < m_images[b].seen;
		}
		return m_images[a].pixels < m_images[b].pixels;
	});
	if (m_trimming)
	{
		TVector<Reduction> reductions;
		for (auto id : resident)
		{
			auto& image = m_images[id];
			if (wanted <= low)
			{
				break;
			}
			if (m_frame - image.held > 2 && image.pending == UINT32_MAX && image.asset.GetNumRetainedReferences() == 2)
			{
				wanted -= image.levels[image.target].bytes;
				used -= image.levels[image.resident].bytes;
				for (const auto& user : image.users)
				{
					Renderer::GetDriver()->UpdateShaderBinding(user.m_first, user.m_second, Renderer::GetDriver()->GetDefaultTexture());
				}
				image.asset.DynamicCast<PackagedTexture>()->SetResident({}, 0, 0);
				image.asset.Clear();
				App::GetSubmodule<TextureImporter>()->UnloadAsset(image.fileId);
				image.texture.Clear();
				image.target = image.resident = UINT32_MAX;
				continue;
			}
			// Drop the most oversampled levels first. All referenced images retain their last mip.
			for (uint32_t i = image.target; i + 1 < image.levels.Num(); ++i)
			{
				reductions.Add({ image.pixels / image.levels[i].edge, id, i + 1 });
			}
		}
		std::sort(reductions.begin(), reductions.end(), [](const Reduction& a, const Reduction& b)
		{
			return a.cost == b.cost ? a.level < b.level : a.cost < b.cost;
		});
		for (const auto& candidate : reductions)
		{
			if (wanted <= low)
			{
				break;
			}
			auto& image = m_images[candidate.id];
			wanted -= image.levels[image.target].bytes - image.levels[candidate.level].bytes;
			image.target = candidate.level;
		}
	}

	for (auto id : resident)
	{
		auto& image = m_images[id];
		if (image.target > image.resident && image.retry <= now && m_pending < 4)
		{
			Fetch(id, image.target);
		}
	}
	for (size_t i = resident.Num(); i && m_pending < 4; --i)
	{
		const auto id = resident[i - 1];
		auto& image = m_images[id];
		if (image.target < image.resident && image.pending == UINT32_MAX && image.retry <= now)
		{
			const uint32_t level = image.resident - 1;
			const auto extra = image.levels[level].bytes - image.levels[image.resident].bytes;
			if (used + extra <= m_budget)
			{
				Fetch(id, level);
				used += extra;
			}
		}
	}
	m_nextSample = now + (m_pending ? 25.0 : 100.0);
}
