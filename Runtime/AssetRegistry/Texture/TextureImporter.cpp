#include "Platform/FileSystem.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "TextureStreamingInternal.h"
#if defined(SAILOR_BUILD_WITH_VULKAN)
#include "GraphicsDriver/Vulkan/VulkanImageView.h"
#endif
#include "AssetRegistry/Texture/RenderTextureDescriptor.h"
#include "RHI/RenderTarget.h"
#include "RHI/Fence.h"
#include <yaml-cpp/yaml.h>
#include "Containers/Containers.h"
#include "AssetRegistry/FileId.h"
#include "AssetRegistry/AssetRegistry.h"
#include "TextureAssetInfo.h"
#include "Core/Utils.h"
#include <filesystem>
#include <algorithm>
#include <cstring>
#include "Tasks/Scheduler.h"
#include "RHI/Texture.h"
#include "RHI/Renderer.h"
#include "RHI/Shader.h"
#if defined(SAILOR_IOS)
#include "Platform/iOS/PlayerProfile.h"
#endif

using namespace Sailor;

TextureImporter::TextureImporter(TextureAssetInfoHandler* infoHandler)
{
	SAILOR_PROFILE_FUNCTION();
	m_source = TUniquePtr<Source>::Make(*this, *infoHandler);
	m_allocator = Memory::ObjectAllocatorPtr::Make(Memory::EAllocationPolicy::SharedMemory_MultiThreaded);
	m_streaming = TextureStreaming::Controller::Create();

	InitializeTextureSamplers();
}

TextureImporter::~TextureImporter()
{
	m_source->Unsubscribe();
	for (auto& instance : m_source->m_textures)
	{
		instance.m_second.m_texture.DestroyObject(m_allocator);
	}
}

TexturePtr TextureImporter::GetLoadedTexture(FileId uid)
{
	TextureEntry entry;
	m_source->m_textures.TryGet(uid, entry);
	return entry.m_texture;
}

Tasks::TaskPtr<TexturePtr> TextureImporter::GetLoadPromise(FileId uid)
{
	TextureEntry entry;
	m_source->m_textures.TryGet(uid, entry);
	return entry.m_load;
}

void TextureImporter::OnUpdateAssetInfo(AssetInfoPtr inAssetInfo, bool bWasExpired)
{
	SAILOR_PROFILE_FUNCTION();
	auto* assetInfo = dynamic_cast<TextureAssetInfo*>(inAssetInfo);
	if (!bWasExpired || !assetInfo)
	{
		return;
	}
	auto texture = GetLoadedTexture(assetInfo->GetFileId());
	if (!texture)
	{
		return;
	}

	auto* registry = App::GetSubmodule<AssetRegistry>();
	const auto token = registry->BeginAssetProcessing(assetInfo);
	const auto uid = assetInfo->GetFileId();
	const bool bIsRenderTexture =
		Utils::GetFileExtension(assetInfo->GetAssetFilename().c_str()) == "rendertexture";
	auto& entry = m_source->m_textures.At_Lock(uid);
	entry.m_bCpuBuffersRequested = assetInfo->ShouldKeepCpuBuffers() && !bIsRenderTexture;
	if (token)
	{
		entry.m_load = CreateTextureTask(texture, *assetInfo, false, true, entry.m_lastAccess, !entry.m_bPinned);
	}
	else
	{
		// Rejected reloads still preserve the publication/read ordering for this texture.
		entry.m_load = Tasks::CreateTask<TexturePtr>("Reject texture reload"_h, []() { return TexturePtr{}; }, EThreadType::RHI);
		entry.m_load->Join(entry.m_lastAccess);
	}
	entry.m_lastAccess = entry.m_load;
	auto task = entry.m_load;
	m_source->m_textures.Unlock(uid);
	auto acknowledge = Tasks::CreateTask<bool>("Acknowledge texture reload"_h, [registry, token, task]()
		{
			const bool succeeded = task->GetResult().IsValid();
			registry->CompleteAssetProcessing(token, succeeded);
			return succeeded;
		});
	acknowledge->Join(task);
	registry->TrackScanProcessingTask(acknowledge);
	task->Run();
	acknowledge->Run();
}

void TextureImporter::OnImportAsset(AssetInfoPtr assetInfo)
{
}

bool TextureImporter::IsTextureLoaded(FileId uid) const
{
	return m_source->m_textures.ContainsKey(uid);
}

namespace
{
	TSharedPtr<TextureStreaming::Image> ReadTextureLevel(const TextureImporter::CpuDecodeRequest& source,
		RHI::ETextureFormat format, uint32_t mip, auto decode, uint32_t previewSize = TextureStreaming::PreviewSize)
	{
		auto image = TSharedPtr<TextureStreaming::Image>::Make();
		if (RHI::IsAstc4x4(format))
		{
			if (!TextureStreaming::ReadAstc4x4(Workspace::PathFromUtf8(source.m_filepath),
				RHI::IsSrgbFormat(format), mip, previewSize, *image))
			{
				return {};
			}
#if defined(SAILOR_IOS)
			if (IOS::PlayerProfile::Enabled())
			{
				IOS::PlayerProfile::astcReads.fetch_add(1, std::memory_order_relaxed);
				IOS::PlayerProfile::astcBytes.fetch_add(image->m_pixels.Num(), std::memory_order_relaxed);
			}
#endif
			return image;
		}
		TextureStreaming::MipCache cache;
		if (mip != 0u)
		{
			size_t revision = source.m_fileId.GetHash();
			HashCombine(revision, source.m_glbTextureIndex, source.m_filepath);
			for (const auto& file : source.m_sourceRevisions)
			{
				HashCombine(revision, file.m_first, file.m_second->m_modificationTimeNanoseconds);
			}
			cache.m_path = App::GetWorkspaceContext().GetCache() / "TextureMips" /
				(std::to_string(source.m_fileId.GetHash()) + ".mips");
			cache.m_revision = revision;
			cache.m_previewSize = previewSize;
			cache.m_srgb = format == RHI::ETextureFormat::R8G8B8A8_SRGB;
			if (source.IsCurrent() && cache.Read(mip, *image))
			{
				image->m_format = format;
				return image;
			}
		}
#if defined(SAILOR_IOS)
		if (IOS::PlayerProfile::Enabled())
		{
			IOS::PlayerProfile::sourceDecodes.fetch_add(1, std::memory_order_relaxed);
		}
#endif
		if (!decode(source, image->m_pixels, image->m_width, image->m_height, image->m_mipLevels) ||
			(mip != 0u && !cache.Prepare(mip, *image)))
		{
			return {};
		}
		image->m_format = format;
		return image;
	}

	RHI::RHITexturePtr UploadTextureLevel(const TextureStreaming::Image& data,
		RHI::ETextureFiltration filtration, RHI::ETextureClamping clamping,
		RHI::ETextureUsageFlags usage, RHI::ESamplerReductionMode reduction)
	{
		const auto extent = glm::ivec3((std::max)(1, data.m_width >> data.m_mip),
			(std::max)(1, data.m_height >> data.m_mip), 1);
		return RHI::Renderer::GetDriver()->CreateTexture(data.m_pixels.GetData(), data.m_pixels.Num(),
			extent, data.m_mipLevels - data.m_mip, RHI::ETextureType::Texture2D, data.m_format, filtration, clamping, usage, reduction);
	}
}

Tasks::TaskPtr<TexturePtr> TextureImporter::CreateTextureTask(
	TexturePtr texture, const TextureAssetInfo& assetInfo, bool bCpuOnly, bool bHotReload,
	const Tasks::ITaskPtr& previous, bool bMaterial)
{
	const std::string ext = Utils::GetFileExtension(assetInfo.GetAssetFilename().c_str());
	if (ext == "rendertexture")
	{
		return CreateRenderTextureTask(texture, assetInfo, bCpuOnly, bHotReload, previous);
	}
	CpuDecodeRequest source;
	if (!CaptureCpuDecodeRequest(assetInfo, source))
	{
		// A failed request still joins the preceding publication.
		source = DescribeCpuTexture(assetInfo);
	}
	const auto format = assetInfo.GetFormat();
	const auto filtration = assetInfo.GetFiltration();
	const auto clamping = assetInfo.GetClamping();
	const auto reduction = assetInfo.GetSamplerReduction();
	const auto usage = assetInfo.ShouldSupportStorageBinding() ?
		DefaultTextureUsage | RHI::ETextureUsageBit::Storage_Bit : DefaultTextureUsage;
	const bool bKeepCpu = assetInfo.ShouldKeepCpuBuffers();

	const bool stream = m_streaming && bMaterial && !bKeepCpu && !bCpuOnly && source.m_bGenerateMips &&
		!assetInfo.ShouldSupportStorageBinding() && reduction == RHI::ESamplerReductionMode::Average &&
		(format == RHI::ETextureFormat::R8G8B8A8_SRGB || format == RHI::ETextureFormat::R8G8B8A8_UNORM ||
			RHI::IsAstc4x4(format));
	using Data = TextureStreaming::Image;
	auto decode = Tasks::CreateTask<TSharedPtr<Data>>("Decode texture"_h,
		[source, format, stream, decodeTexture = m_source->m_decodeTexture,
			preview = stream ? m_streaming->m_previewSize.load() : 0u]()
		{
			return ReadTextureLevel(source, format, stream ? TextureStreaming::NoMip : 0u, decodeTexture, preview);
		}, EThreadType::Worker);
	auto ready = decode->Then<TSharedPtr<Data>>(
		[source](TSharedPtr<Data> data)
		{
			if (!data || data->m_pixels.IsEmpty() || !source.IsCurrent())
			{
				data.Clear();
			}
			return data;
		}, "Check texture sources"_h, EThreadType::Worker);
	// Decodes may overlap; check freshness after the preceding publication without doing file I/O on RHI.
	if (previous)
	{
		ready->Join(previous);
	}
	auto publish = ready->Then<TexturePtr>(
		[this, texture, source, filtration, clamping, reduction, usage,
			bCpuOnly, bKeepCpu, bHotReload, stream](TSharedPtr<Data> data) mutable
		{
			if (!data)
			{
				SAILOR_LOG_ERROR("Cannot load texture '%s': decoding failed or the source changed.",
					source.m_filepath.c_str());
				return TexturePtr{};
			}

			if (bCpuOnly)
			{
				if (texture->m_cpuSource != source)
				{
					SAILOR_LOG_ERROR("Cannot retain CPU texture '%s': reload its changed GPU source first.",
						source.m_filepath.c_str());
					return TexturePtr{};
				}
				if (!texture->HasCpuData())
				{
					texture->SetDecodedData(std::move(data->m_pixels));
				}
				return texture;
			}

			auto& driver = RHI::Renderer::GetDriver();
			auto rhi = UploadTextureLevel(*data, filtration, clamping, usage, reduction);
			if (!rhi)
			{
				return TexturePtr{};
			}
			driver->SetDebugName(rhi, source.m_filepath);

			size_t index = 0;
			m_source->m_textureSamplersIndices.TryGet(source.m_fileId, index);
			if (IsUserTextureSamplerIndexValid(index))
			{
				if (!UpdateTextureSamplerBinding(rhi, static_cast<uint32_t>(index)))
				{
					return TexturePtr{};
				}
			}
			else
			{
				if (!RegisterTextureSamplerBinding(rhi, index))
				{
					SAILOR_LOG_ERROR("Cannot register texture sampler '%s'.", source.m_filepath.c_str());
					return TexturePtr{};
				}
				m_source->m_textureSamplersIndices.At_Lock(source.m_fileId) = index;
				m_source->m_textureSamplersIndices.Unlock(source.m_fileId);
			}

			texture->m_residency.Clear();
			texture->m_pinnedBytes = stream ? 0 : rhi->GetSize();
			if (stream)
			{
				auto resident = TSharedPtr<TextureStreaming::Resident>::Make();
				resident->m_source = source;
				resident->m_format = data->m_format;
				resident->m_filtration = filtration;
				resident->m_clamping = clamping;
				resident->m_reduction = reduction;
				resident->m_width = data->m_width;
				resident->m_height = data->m_height;
				resident->m_slot = static_cast<uint32_t>(index);
				resident->SetResident(data->m_mip, rhi->GetSize());
				texture->m_residency = std::move(resident);
				texture->m_streamingSlot.store(static_cast<uint32_t>(index), std::memory_order_release);
				texture->m_rhiTexture.Clear();
			}
			else
			{
				texture->m_rhiTexture = std::move(rhi);
				texture->m_streamingSlot.store(0, std::memory_order_release);
			}
			texture->m_width = data->m_width;
			texture->m_height = data->m_height;
			texture->m_mipLevels = data->m_mipLevels;
			texture->m_cpuSource = source;
			texture->SetDecodedData(bKeepCpu ? std::move(data->m_pixels) : ByteCode{});
			if (bHotReload)
			{
				texture->TraceHotReload(nullptr);
			}
			return texture;
		}, "Publish texture"_h, EThreadType::RHI);
	return publish->ToTaskWithResult();
}

Tasks::TaskPtr<TexturePtr> TextureImporter::LoadTexture(FileId uid, TexturePtr& outTexture, bool bMaterial)
{
	SAILOR_PROFILE_FUNCTION();
	auto* assetInfo = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<TextureAssetInfoPtr>(uid);
	if (!assetInfo)
	{
		outTexture = nullptr;
		return {};
	}
	const bool bIsRenderTexture =
		Utils::GetFileExtension(assetInfo->GetAssetFilename().c_str()) == "rendertexture";

	auto& entry = m_source->m_textures.At_Lock(uid);
	auto& promise = entry.m_load;
	auto& texture = entry.m_texture;
	const bool bKeepCpu = assetInfo->ShouldKeepCpuBuffers() && !bIsRenderTexture;
	const bool bPending = promise && !promise->IsFinished();
	const bool pin = m_streaming && !bMaterial && texture &&
		(bPending ? !entry.m_bPinned : texture->IsStreamed());
	entry.m_bPinned |= !bMaterial;
	bool bCpuOnly = false;
	if (bPending && !pin)
	{
		if (!bKeepCpu || entry.m_bCpuBuffersRequested)
		{
			outTexture = texture;
			auto task = promise;
			m_source->m_textures.Unlock(uid);
			return task;
		}
		bCpuOnly = true;
	}
	else if (auto image = !pin && texture ? texture->GetRHI() : RHI::RHITexturePtr{};
		image && !image->HasInitializationFailed())
	{
		if (!bKeepCpu || texture->HasCpuData())
		{
			outTexture = texture;
			auto task = Tasks::TaskPtr<TexturePtr>::Make(texture);
			m_source->m_textures.Unlock(uid);
			return task;
		}
		bCpuOnly = true;
	}
	else if (!texture)
	{
		texture = TexturePtr::Make(m_allocator, uid);
	}

	entry.m_bCpuBuffersRequested = bKeepCpu;
	promise = CreateTextureTask(texture, *assetInfo, bCpuOnly, pin, entry.m_lastAccess, !entry.m_bPinned);
	entry.m_lastAccess = promise;
	outTexture = texture;
	auto task = promise;
	m_source->m_textures.Unlock(uid);
	task->Run();
	return task;
}

Tasks::TaskPtr<TexturePtr> TextureImporter::CreateRenderTextureTask(
	TexturePtr texture, const TextureAssetInfo& assetInfo, bool bCpuOnly, bool bHotReload,
	const Tasks::ITaskPtr& previous)
{
	if (bCpuOnly)
	{
		auto reject = Tasks::CreateTask<TexturePtr>("Reject CPU-only rendertexture"_h,
			[]() { return TexturePtr{}; }, EThreadType::RHI);
		if (previous)
		{
			reject->Join(previous);
		}
		return reject->ToTaskWithResult();
	}

	CpuDecodeRequest source;
	if (!CaptureCpuDecodeRequest(assetInfo, source))
	{
		source = DescribeCpuTexture(assetInfo);
	}

	const auto filtration = assetInfo.GetFiltration();
	const auto clamping = assetInfo.GetClamping();
	const auto reduction = assetInfo.GetSamplerReduction();

	struct Data
	{
		RenderTextureDescriptor m_descriptor;
		bool m_bParsed = false;
	};

	auto parse = Tasks::CreateTask<TSharedPtr<Data>>("Parse rendertexture"_h,
		[source]()
		{
			auto data = TSharedPtr<Data>::Make();
			if (!source.IsCurrent())
			{
				return data;
			}
			try
			{
				auto stream = FileSystem::OpenRead(Workspace::PathFromUtf8(source.m_filepath));
				if (!stream)
				{
					SAILOR_LOG_ERROR("Cannot open rendertexture '%s'.", source.m_filepath.c_str());
					return data;
				}
				auto node = YAML::Load(*stream);
				data->m_descriptor.Deserialize(node);
				if (!source.IsCurrent())
				{
					return data;
				}
				data->m_bParsed = true;
			}
			catch (const YAML::Exception& e)
			{
				SAILOR_LOG_ERROR("Cannot parse rendertexture '%s': %s",
					source.m_filepath.c_str(), e.what());
			}
			return data;
		}, EThreadType::Worker);

	auto ready = parse->Then<TSharedPtr<Data>>(
		[source](TSharedPtr<Data> data)
		{
			if (!data->m_bParsed || !source.IsCurrent())
			{
				data.Clear();
			}
			return data;
		}, "Check rendertexture sources"_h, EThreadType::Worker);

	if (previous)
	{
		ready->Join(previous);
	}

	auto publish = ready->Then<TexturePtr>(
		[this, texture, source, filtration, clamping, reduction, bHotReload](TSharedPtr<Data> data) mutable
		{
			if (!data)
			{
				SAILOR_LOG_ERROR("Cannot load rendertexture '%s': parse failed or the source changed.",
					source.m_filepath.c_str());
				return TexturePtr{};
			}

			auto& driver = RHI::Renderer::GetDriver();
			auto cmd = driver->CreateCommandList(false, RHI::ECommandListQueue::Graphics);
			if (!cmd)
			{
				return TexturePtr{};
			}
			RHI::Renderer::GetDriverCommands()->BeginCommandList(cmd, true);
			auto rhi = driver->CreateRenderTarget(
				cmd,
				glm::ivec2(static_cast<int>(data->m_descriptor.m_width),
					static_cast<int>(data->m_descriptor.m_height)),
				1,
				data->m_descriptor.m_format,
				filtration,
				clamping,
				DefaultTextureUsage | RHI::ETextureUsageBit::ColorAttachment_Bit,
				reduction);
			if (!rhi)
			{
				return TexturePtr{};
			}
			RHI::Renderer::GetDriverCommands()->ImageMemoryBarrier(cmd, rhi, RHI::EImageLayout::ShaderReadOnlyOptimal);
			rhi->ForceSetDefaultLayout(RHI::EImageLayout::ShaderReadOnlyOptimal);
			RHI::Renderer::GetDriverCommands()->EndCommandList(cmd);
			auto fence = RHI::RHIFencePtr::Make();
			driver->TrackDelayedInitialization(rhi.GetRawPtr(), fence);
			if (!driver->SubmitCommandList(cmd, fence))
			{
				return TexturePtr{};
			}
			driver->SetDebugName(rhi, source.m_filepath);

			size_t index = 0;
			m_source->m_textureSamplersIndices.TryGet(source.m_fileId, index);
			if (IsUserTextureSamplerIndexValid(index))
			{
				if (!UpdateTextureSamplerBinding(rhi, static_cast<uint32_t>(index)))
				{
					return TexturePtr{};
				}
			}
			else
			{
				if (!RegisterTextureSamplerBinding(rhi, index))
				{
					SAILOR_LOG_ERROR("Cannot register rendertexture sampler '%s'.",
						source.m_filepath.c_str());
					return TexturePtr{};
				}
				m_source->m_textureSamplersIndices.At_Lock(source.m_fileId) = index;
				m_source->m_textureSamplersIndices.Unlock(source.m_fileId);
			}

			texture->m_rhiTexture = std::move(rhi);
			texture->m_width = static_cast<int32_t>(data->m_descriptor.m_width);
			texture->m_height = static_cast<int32_t>(data->m_descriptor.m_height);
			texture->m_mipLevels = 1;
			texture->m_cpuSource = source;
			texture->SetDecodedData(ByteCode{});
			if (bHotReload)
			{
				texture->TraceHotReload(nullptr);
			}
			return texture;
		}, "Publish rendertexture"_h, EThreadType::RHI);

	return publish->ToTaskWithResult();
}

size_t TextureImporter::GetTextureIndex(FileId uid)
{
	size_t res = m_source->m_textureSamplersIndices.At_Lock(uid);
	m_source->m_textureSamplersIndices.Unlock(uid);

	return res;
}

void TextureImporter::CollectGarbage()
{
	// Recheck ownership before removing any slot marked by the previous sample.
	CollectPendingUnloads();
	const bool sample = m_streaming && m_streaming->m_bSampled;
	uint64_t pinnedBytes = 0;
	m_source->m_textures.LockAll();
	for (auto& entry : m_source->m_textures)
	{
		if (entry.m_second.m_load && entry.m_second.m_load->IsFinished())
		{
			entry.m_second.m_load.Clear();
		}
		if (entry.m_second.m_lastAccess && entry.m_second.m_lastAccess->IsFinished())
		{
			entry.m_second.m_lastAccess.Clear();
		}
		auto& item = entry.m_second;
		if ((sample || !m_streaming) && !item.m_load && item.m_texture)
		{
			pinnedBytes += item.m_texture->m_pinnedBytes;
			if (sample && item.m_texture->m_residency)
			{
				// A failed direct load leaves the last good streamed image in place.
				item.m_bPinned = false;
				item.m_texture->m_residency->m_bCanEvict = item.m_texture.GetNumRetainedReferences() == 1;
				m_streaming->m_active.Add(item.m_texture->m_residency);
			}
		}
	}
	m_source->m_textures.UnlockAll();

	if (sample)
	{
		m_streaming->m_stats.m_pinnedBytes = pinnedBytes;
		ProcessStreaming();
		m_streaming->m_plan.Clear(false);
		m_streaming->m_active.Clear(false);
		m_streaming->m_bSampled = false;
	}
	if (sample || !m_streaming)
	{
		m_textureAssetBytes.store(pinnedBytes + (sample ? m_streaming->m_stats.m_residentBytes : 0), std::memory_order_relaxed);
	}
}

void TextureImporter::ProcessStreaming()
{
	using namespace TextureStreaming;
	auto& c = *m_streaming;
	auto& stats = c.m_stats;
	for (const auto& active : c.m_active)
	{
		c.m_plan.Add(active.GetRawPtr());
	}
	const auto available = c.ChooseMips();

	// A reload can replace the residency record while a worker is reading the mip.
	// Only the current record may publish, and only once the GPU upload is usable.
	auto publish = [&](Resident& t, uint32_t mip, const RHI::RHITexturePtr& replacement)
		{
			const auto id = t.m_source.m_fileId;
			TextureEntry* entry = nullptr;
			if (m_source->m_textures.Find_Lock(id, entry) && !entry->m_load && !entry->m_bPinned &&
				entry->m_texture && entry->m_texture->m_residency.GetRawPtr() == &t)
			{
				auto previous = entry->m_texture->GetRHI();
				if (UpdateTextureSamplerBinding(replacement, t.m_slot))
				{
					c.m_retiring.Add(std::move(previous));
					c.RecordReplacement(t.m_residentMip, mip);
					t.SetResident(mip, replacement->GetSize());
				}
				else
				{
					t.m_retryAt = c.m_time + IdleSeconds;
					++stats.m_failures;
				}
			}
			m_source->m_textures.Unlock(id);
		};

	for (const auto& active : c.m_active)
	{
		auto& t = *active;
		if (t.m_upload && t.m_upload->IsFinished())
		{
			const auto next = t.m_upload->GetResult();
			if (!next || next->HasInitializationFailed())
			{
				t.m_upload.Clear();
				t.m_retryAt = c.m_time + IdleSeconds;
				++stats.m_failures;
			}
			else if (next->IsReady())
			{
				if (t.m_pendingMip == t.NextMip() && t.m_targetMip != t.m_residentMip)
				{
					publish(t, t.m_pendingMip, next);
				}
				t.m_upload.Clear();
			}
		}
		if (t.m_targetMip == NoMip && c.m_bKeepUnderBudget)
		{
			// Drop only within this pressure sample. A queued request could
			// otherwise outlive the shortage or the next visit to this street.
			if (TryUnloadAsset(t.m_source.m_fileId, false))
			{
				continue;
			}
		}
		else if (t.m_targetMip == NoMip)
		{
			UnloadAsset(t.m_source.m_fileId);
		}
		++stats.m_resident;
		stats.m_residentBytes += t.m_residentBytes;
		stats.m_shadowOnlyBytes += t.m_bShadowOnly ? t.m_residentBytes : 0;
		if (t.m_upload)
		{
			stats.m_pendingBytes += t.Bytes(t.m_pendingMip);
			++stats.m_pending;
		}
	}
	c.m_retiring.RemoveAll([](const auto& image)
		{
#if defined(SAILOR_BUILD_WITH_VULKAN)
			// Queued Vulkan descriptors can hold the view after releasing the RHI wrapper.
			const auto& view = image->m_vulkan.m_imageView;
			return !image.IsShared() && (!view || !view.IsShared());
#else
			return !image.IsShared();
#endif
		});
	for (const auto& image : c.m_retiring)
	{
		stats.m_retiringBytes += image->GetSize();
	}

	c.PrepareUploads();
	for (State* item : c.m_plan)
	{
		auto& t = *static_cast<Resident*>(item);
		if (stats.m_pending >= 6u)
		{
			break;
		}
		if (t.m_upload || c.m_time < t.m_retryAt)
		{
			continue;
		}
		const uint32_t mip = t.NextMip();
		const auto reservation = c.UploadReservation(t, mip, available);
		if (!reservation)
		{
			continue;
		}

		const auto id = t.m_source.m_fileId;
		TextureEntry* entry = nullptr;
		if (!m_source->m_textures.Find_Lock(id, entry) || entry->m_lastAccess || entry->m_bPinned ||
			!entry->m_texture || entry->m_texture->m_residency.GetRawPtr() != &t)
		{
			m_source->m_textures.Unlock(id);
			continue;
		}
		const auto source = t.m_source;
		auto decode = Tasks::CreateTask<TSharedPtr<Image>>("Read texture mip"_h,
			[source, format = t.m_format, mip, decodeTexture = m_source->m_decodeTexture]()
			{
				auto image = ReadTextureLevel(source, format, mip, decodeTexture);
				return image && source.IsCurrent() ? image : TSharedPtr<Image>{};
			}, EThreadType::Worker);
		auto upload = decode->Then<RHI::RHITexturePtr>(
			[filtration = t.m_filtration, clamping = t.m_clamping,
				reduction = t.m_reduction, name = source.m_filepath](TSharedPtr<Image> image)
			{
				if (!image)
				{
					return RHI::RHITexturePtr{};
				}
				auto result = UploadTextureLevel(*image, filtration, clamping, DefaultTextureUsage, reduction);
				if (result)
				{
					RHI::Renderer::GetDriver()->SetDebugName(result, name);
				}
				return result;
			}, "Upload texture mip"_h, EThreadType::RHI);
		t.m_pendingMip = mip;
		t.m_upload = upload->ToTaskWithResult();
		entry->m_lastAccess = t.m_upload;
		m_source->m_textures.Unlock(id);
		t.m_upload->Run();
		stats.m_pendingBytes += reservation;
		++stats.m_pending;
	}
}

bool TextureImporter::TryUnloadAsset(FileId uid, bool bForce)
{
	for (;;)
	{
		Tasks::ITaskPtr inFlight;
		TexturePtr retired;
		TextureEntry* entry = nullptr;
		if (!m_source->m_textures.Find_Lock(uid, entry))
		{
			m_source->m_textures.Unlock(uid);
			return true;
		}
		if (entry->m_lastAccess && !entry->m_lastAccess->IsFinished())
		{
			inFlight = entry->m_lastAccess;
		}
		else
		{
			entry->m_load.Clear();
			entry->m_lastAccess.Clear();
			bool bUnloaded = !entry->m_texture || entry->m_texture.GetNumRetainedReferences() == 1;
			if (bUnloaded)
			{
				size_t index = 0;
				m_source->m_textureSamplersIndices.TryGet(uid, index);
				if (IsUserTextureSamplerIndexValid(index))
				{
					const bool evict = !bForce && m_streaming && entry->m_texture && entry->m_texture->IsStreamed();
					auto previous = evict ? entry->m_texture->GetRHI() : RHI::RHITexturePtr{};
					// Preserve the sampler index across reload and release its GPU reference.
					bUnloaded = UpdateTextureSamplerBinding(RHI::Renderer::GetDriver()->GetDefaultTexture(), static_cast<uint32_t>(index));
					if (bUnloaded && previous)
					{
						m_streaming->m_retiring.Add(std::move(previous));
						++m_streaming->m_stats.m_evictions;
					}
				}
				if (bUnloaded)
				{
					retired = std::move(entry->m_texture);
					m_source->m_textures.ForcelyRemove(uid);
				}
			}
			m_source->m_textures.Unlock(uid);
			return bUnloaded;
		}
		m_source->m_textures.Unlock(uid);
		if (!bForce)
		{
			return false;
		}
		inFlight->Wait();
	}
}
