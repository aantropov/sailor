#include "WebGPUResources.h"
#include <bit>
#include <stdexcept>

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::GraphicsDriver::WebGPU;

namespace
{
	struct Pixel
	{
		wgpu::TextureFormat format;
		uint32_t size;
	};

	Pixel Describe(EFormat format)
	{
		using F = wgpu::TextureFormat;
		switch (format)
		{
		case EFormat::R8_UNORM: return { F::R8Unorm, 1 };
		case EFormat::R8G8_UNORM: return { F::RG8Unorm, 2 };
		case EFormat::R8G8B8A8_UNORM: return { F::RGBA8Unorm, 4 };
		case EFormat::R8G8B8A8_SRGB: return { F::RGBA8UnormSrgb, 4 };
		case EFormat::B8G8R8A8_UNORM: return { F::BGRA8Unorm, 4 };
		case EFormat::B8G8R8A8_SRGB: return { F::BGRA8UnormSrgb, 4 };
		case EFormat::R16_UNORM:
		case EFormat::R16_SFLOAT: return { F::R16Float, 2 };
		case EFormat::R16G16_SFLOAT: return { F::RG16Float, 4 };
		case EFormat::R16G16B16A16_SFLOAT: return { F::RGBA16Float, 8 };
		case EFormat::R32_SFLOAT: return { F::R32Float, 4 };
		case EFormat::R32G32_SFLOAT: return { F::RG32Float, 8 };
		case EFormat::R32G32B32A32_SFLOAT: return { F::RGBA32Float, 16 };
		case EFormat::R32_UINT: return { F::R32Uint, 4 };
		case EFormat::R32G32B32A32_UINT: return { F::RGBA32Uint, 16 };
		case EFormat::D16_UNORM: return { F::Depth16Unorm, 2 };
		case EFormat::D24_UNORM_S8_UINT:
		case EFormat::D32_SFLOAT_S8_UINT:
		case EFormat::D32_SFLOAT: return { F::Depth32Float, 4 };
		default: throw std::runtime_error("Unsupported WebGPU texture format " + std::to_string(uint32_t(format)));
		}
	}

	void Allocate(const wgpu::Device& device, RHITexture& dest, glm::ivec3 extent, uint32_t levels,
		EFormat format, ETextureType type, ETextureUsageFlags usage, EMsaaSamples samples = EMsaaSamples::Samples_1)
	{
		if (glm::any(glm::lessThan(extent, glm::ivec3(1))) || !levels)
		{
			throw std::runtime_error("Empty GPU texture.");
		}
		wgpu::TextureDescriptor desc;
		desc.size = { uint32_t(extent.x), uint32_t(extent.y), uint32_t(extent.z) };
		desc.dimension = type == ETextureType::Texture3D ? wgpu::TextureDimension::e3D : wgpu::TextureDimension::e2D;
		desc.format = Format(format);
		desc.mipLevelCount = levels;
		desc.sampleCount = uint32_t(samples);
		desc.usage = wgpu::TextureUsage::TextureBinding;
		if (samples == EMsaaSamples::Samples_1)
		{
			desc.usage |= wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::CopyDst;
			if (usage & Storage_Bit)
			{
				desc.usage |= wgpu::TextureUsage::StorageBinding;
			}
		}
		if ((usage & (ColorAttachment_Bit | DepthStencilAttachment_Bit)) || (levels > 1 && type != ETextureType::Texture3D))
		{
			desc.usage |= wgpu::TextureUsage::RenderAttachment;
		}
		auto& state = dest.m_webgpu;
		state.m_image = device.CreateTexture(&desc);
		state.m_format = desc.format;
		state.m_rhiFormat = format;
		state.m_extent = extent;
		state.m_levels = levels;
		state.m_samples = samples;
		const auto dim = type == ETextureType::Texture3D ? wgpu::TextureViewDimension::e3D :
			type == ETextureType::Cubemap ? wgpu::TextureViewDimension::Cube : wgpu::TextureViewDimension::e2D;
		MakeView(dest, dest, 0, levels, 0, dim);
	}
}

wgpu::TextureFormat Sailor::GraphicsDriver::WebGPU::Format(EFormat format)
{
	return Describe(format).format;
}

uint32_t Sailor::GraphicsDriver::WebGPU::PixelSize(EFormat format)
{
	return Describe(format).size;
}

void Sailor::GraphicsDriver::WebGPU::MakeView(RHITexture& dst, const RHITexture& src, uint32_t baseMip,
	uint32_t levels, uint32_t layer, wgpu::TextureViewDimension dimension)
{
	auto& state = dst.m_webgpu;
	if (&dst != &src)
	{
		state = src.m_webgpu;
		state.m_extent = glm::max(glm::ivec2(1), state.m_extent >> int(baseMip));
	}
	state.m_mip = baseMip;
	state.m_levels = levels;
	state.m_layer = layer;
	wgpu::TextureViewDescriptor desc;
	desc.format = state.m_format;
	desc.dimension = dimension;
	desc.baseArrayLayer = layer;
	desc.arrayLayerCount = dimension == wgpu::TextureViewDimension::Cube || dimension == wgpu::TextureViewDimension::e2DArray ? 6 : 1;
	desc.baseMipLevel = baseMip;
	desc.mipLevelCount = levels;
	state.m_view = state.m_image.CreateView(&desc);
	if (dimension == wgpu::TextureViewDimension::Cube)
	{
		// A writable cube in WGSL is a six-layer storage view of one mip.
		desc.dimension = wgpu::TextureViewDimension::e2DArray;
	}
	desc.mipLevelCount = 1;
	state.m_attachment = levels == 1 && dimension == desc.dimension ? state.m_view : state.m_image.CreateView(&desc);
}

glm::ivec2 RHITexture::GetExtent() const
{
	return m_webgpu.m_extent;
}

EFormat RHITexture::GetFormat() const
{
	return m_webgpu.m_rhiFormat;
}

EMsaaSamples RHITexture::GetMsaaSamples() const
{
	return m_webgpu.m_samples;
}

size_t RHITexture::GetSize() const
{
	size_t pixels = 0;
	auto extent = GetExtent();
	for (uint32_t i = 0; i < m_webgpu.m_levels; ++i)
	{
		pixels += size_t(extent.x) * extent.y;
		extent = glm::max(glm::ivec2(1), extent / 2);
	}
	return pixels * PixelSize(GetFormat()) * uint32_t(GetMsaaSamples());
}

RHITexturePtr WebGPUGraphicsDriver::CreateTexture(const void* pData, size_t size, glm::ivec3 extent, uint32_t mipLevels, ETextureType type, ETextureFormat format, ETextureFiltration filtration, ETextureClamping clamping, ETextureUsageFlags usage, ESamplerReductionMode reduction)
{
	auto result = RHITexturePtr::Make(filtration, clamping, mipLevels > 1, EImageLayout::ShaderReadOnlyOptimal, reduction);
	Allocate(m_device, *result, extent, mipLevels, format, type, usage);
	if (pData && size)
	{
		const wgpu::Extent3D dimensions{ uint32_t(extent.x), uint32_t(extent.y), uint32_t(extent.z) };
		wgpu::TexelCopyTextureInfo target;
		target.texture = result->m_webgpu.m_image;
		wgpu::TexelCopyBufferLayout layout;
		layout.bytesPerRow = dimensions.width * PixelSize(format);
		layout.rowsPerImage = dimensions.height;
		m_queue.WriteTexture(&target, pData, size, &layout, &dimensions);
		if (mipLevels > 1)
		{
			auto cmd = CreateCommandList(false, ECommandListQueue::Graphics);
			BeginCommandList(cmd, true);
			GenerateMipMaps(cmd, result);
			EndCommandList(cmd);
			SubmitCommandList(cmd, {}, {}, {});
		}
	}
	return result;
}

RHITexturePtr WebGPUGraphicsDriver::CreateImage_Immediate(const void* pData, size_t size, glm::ivec3 extent, uint32_t mipLevels, ETextureType type, ETextureFormat format, ETextureFiltration filtration, ETextureClamping clamping, ETextureUsageFlags usage)
{
	return CreateTexture(pData, size, extent, mipLevels, type, format, filtration, clamping, usage, ESamplerReductionMode::Average);
}

RHIRenderTargetPtr WebGPUGraphicsDriver::CreateRenderTarget(glm::ivec2 extent, uint32_t mipMapLevel, ETextureFormat format, ETextureFiltration filtration, ETextureClamping clamping, ETextureUsageFlags usage, ESamplerReductionMode reduction)
{
	const bool depth = IsDepthFormat(format);
	const auto layout = depth ? EImageLayout::DepthStencilAttachmentOptimal : EImageLayout::ColorAttachmentOptimal;
	auto target = RHIRenderTargetPtr::Make(filtration, clamping, mipMapLevel > 1, layout, reduction);
	Allocate(m_device, *target, { extent, 1 }, mipMapLevel, format, ETextureType::Texture2D, usage);
	if (depth && (usage & Sampled_Bit))
	{
		// Mixed depth and color sampler programs share a filterable scalar view.
		const auto scalar = m_device.HasFeature(wgpu::FeatureName::Float32Filterable) ? EFormat::R32_SFLOAT : EFormat::R16_SFLOAT;
		target->m_depthAspect = CreateTexture(nullptr, 0, { extent, 1 }, 1, ETextureType::Texture2D, scalar,
			filtration, clamping, Sampled_Bit | ColorAttachment_Bit, reduction);
	}
	for (uint32_t i = 0; i < mipMapLevel; ++i)
	{
		auto mip = RHITexturePtr::Make(filtration, clamping, false, layout, reduction);
		MakeView(*mip, *target, i, 1);
		target->m_mipLayers.Add(std::move(mip));
	}
	return target;
}

RHIRenderTargetPtr WebGPUGraphicsDriver::CreateRenderTarget(RHICommandListPtr cmdList, glm::ivec2 extent, uint32_t mipMapLevel, ETextureFormat format, ETextureFiltration filtration, ETextureClamping clamping, ETextureUsageFlags usage, ESamplerReductionMode reduction)
{
	return CreateRenderTarget(extent, mipMapLevel, format, filtration, clamping, usage, reduction);
}

RHISurfacePtr WebGPUGraphicsDriver::CreateSurface(glm::ivec2 extent, uint32_t mipMapLevel, ETextureFormat format, ETextureFiltration filtration, ETextureClamping clamping, ETextureUsageFlags usage)
{
	return CreateSurface(CreateRenderTarget(extent, mipMapLevel, format, filtration, clamping, usage, ESamplerReductionMode::Average));
}

RHISurfacePtr WebGPUGraphicsDriver::CreateSurface(RHIRenderTargetPtr resolved)
{
	if (m_samples == EMsaaSamples::Samples_1)
	{
		return RHISurfacePtr::Make(resolved, resolved, false);
	}
	auto msaa = RHIRenderTargetPtr::Make(resolved->GetFiltration(), resolved->GetClamping(), false, resolved->GetDefaultLayout());
	Allocate(m_device, *msaa, { resolved->GetExtent(), 1 }, 1, resolved->GetFormat(), ETextureType::Texture2D,
		IsDepthFormat(resolved->GetFormat()) ? DepthStencilAttachment_Bit : ColorAttachment_Bit, m_samples);
	if (IsDepthFormat(msaa->GetFormat()))
	{
		msaa->m_depthAspect = RHITexturePtr::Make(resolved->GetFiltration(), resolved->GetClamping(), false);
		msaa->m_depthAspect->m_webgpu = msaa->m_webgpu;
	}
	return RHISurfacePtr::Make(msaa, resolved, true);
}

RHITexturePtr WebGPUGraphicsDriver::GetOrAddMsaaFramebufferRenderTarget(EFormat textureFormat, glm::ivec2 extent, uint32_t attachmentIndex)
{
	size_t hash = 0;
	HashCombine(hash, textureFormat, extent, attachmentIndex);
	auto& cached = m_msaa[hash];
	if (!cached)
	{
		auto target = RHIRenderTargetPtr::Make(ETextureFiltration::Nearest, ETextureClamping::Clamp, false);
		Allocate(m_device, *target, { extent, 1 }, 1, textureFormat, ETextureType::Texture2D,
			IsDepthFormat(textureFormat) ? DepthStencilAttachment_Bit : ColorAttachment_Bit, m_samples);
		if (IsDepthFormat(textureFormat))
		{
			target->m_depthAspect = RHITexturePtr::Make(ETextureFiltration::Nearest, ETextureClamping::Clamp, false);
			target->m_depthAspect->m_webgpu = target->m_webgpu;
		}
		cached = std::move(target);
	}
	return cached;
}

RHICubemapPtr WebGPUGraphicsDriver::CreateCubemap(glm::ivec2 extent, uint32_t mipMapLevel, ETextureFormat format, ETextureFiltration filtration, ETextureClamping clamping, ETextureUsageFlags usage, ESamplerReductionMode reduction)
{
	auto cube = RHICubemapPtr::Make(filtration, clamping, mipMapLevel > 1, EImageLayout::ShaderReadOnlyOptimal, reduction);
	Allocate(m_device, *cube, { extent, 6 }, mipMapLevel, format, ETextureType::Cubemap, usage | ColorAttachment_Bit);
	for (uint32_t i = 0; i < mipMapLevel; ++i)
	{
		auto mip = cube;
		if (i)
		{
			mip = RHICubemapPtr::Make(filtration, clamping, false);
			MakeView(*mip, *cube, i, 1, 0, wgpu::TextureViewDimension::Cube);
			cube->m_mipLevels.Add(mip);
		}
		for (uint32_t layer = 0; layer < 6; ++layer)
		{
			auto face = RHITexturePtr::Make(filtration, clamping, false);
			MakeView(*face, *cube, i, 1, layer);
			mip->m_faces.Add(std::move(face));
		}
	}
	return cube;
}

namespace
{
	wgpu::TexelCopyBufferInfo BufferCopy(const RHIBufferPtr& buffer, const RHITexturePtr& image)
	{
		wgpu::TexelCopyBufferInfo copy;
		copy.buffer = buffer->m_buffer;
		copy.layout.bytesPerRow = (uint32_t(image->GetExtent().x) * PixelSize(image->GetFormat()) + 255u) & ~255u;
		copy.layout.rowsPerImage = image->GetExtent().y;
		return copy;
	}
}

void WebGPUGraphicsDriver::CopyBufferToImage(RHICommandListPtr cmd, RHIBufferPtr src, RHITexturePtr dst)
{
	auto buffer = BufferCopy(src, dst);
	wgpu::TexelCopyTextureInfo texture;
	texture.texture = dst->m_webgpu.m_image;
	texture.mipLevel = dst->m_webgpu.m_mip;
	texture.origin.z = dst->m_webgpu.m_layer;
	const wgpu::Extent3D extent{ uint32_t(dst->GetExtent().x), uint32_t(dst->GetExtent().y), 1 };
	List(cmd).Encoder(m_device).CopyBufferToTexture(&buffer, &texture, &extent);
}

void WebGPUGraphicsDriver::CopyImageToBuffer(RHICommandListPtr cmd, RHITexturePtr src, RHIBufferPtr dst)
{
	auto buffer = BufferCopy(dst, src);
	wgpu::TexelCopyTextureInfo texture;
	texture.texture = src->m_webgpu.m_image;
	texture.mipLevel = src->m_webgpu.m_mip;
	texture.origin.z = src->m_webgpu.m_layer;
	const wgpu::Extent3D extent{ uint32_t(src->GetExtent().x), uint32_t(src->GetExtent().y), 1 };
	List(cmd).Encoder(m_device).CopyTextureToBuffer(&texture, &buffer, &extent);
}

// WGSL has cube arrays, but no unbounded table of independently sized cubes.
// Align every probe's last mip and publish the first usable level per slot.
void WebGPUGraphicsDriver::PrepareReflectionTextures(RHISceneReflectionsSnapshot& snapshot)
{
	uint32_t levels = 0, count = 0;
	for (uint32_t slot = 0; slot < MaxReflectionProbes; ++slot)
	{
		if (auto texture = snapshot.m_textures[2 * slot])
		{
			levels = (std::max)(levels, texture->m_webgpu.m_levels);
			count = slot + 1;
		}
	}
	if (!count)
	{
		return;
	}
	auto encoder = m_device.CreateCommandEncoder();
	std::array<RHITexturePtr, 2> arrays;
	for (uint32_t kind = 0; kind < arrays.size(); ++kind)
	{
		const uint32_t size = 1u << (levels - 1);
		wgpu::TextureDescriptor desc;
		desc.label = kind ? "Probe sheen" : "Probe specular";
		desc.size = { size, size, count * 6 };
		desc.format = wgpu::TextureFormat::RGBA16Float;
		desc.mipLevelCount = levels;
		desc.usage = wgpu::TextureUsage::TextureBinding | wgpu::TextureUsage::CopyDst;
		auto array = RHITexturePtr::Make(ETextureFiltration::Linear, ETextureClamping::Clamp, true);
		auto& dst = array->m_webgpu;
		dst.m_image = m_device.CreateTexture(&desc);
		dst.m_levels = levels;
		dst.m_extent = glm::ivec2(size);
		dst.m_format = desc.format;
		dst.m_rhiFormat = EFormat::R16G16B16A16_SFLOAT;
		wgpu::TextureViewDescriptor view;
		view.dimension = wgpu::TextureViewDimension::CubeArray;
		dst.m_view = dst.m_image.CreateView(&view);
		for (uint32_t slot = 0; slot < count; ++slot)
		{
			const auto& texture = snapshot.m_textures[slot * 2 + kind];
			if (!texture)
			{
				continue;
			}
			const auto& src = texture->m_webgpu;
			const uint32_t base = levels - src.m_levels;
			snapshot.m_probes[slot].m_textureIndices = glm::uvec4(slot, slot, 1u, base);
			wgpu::TexelCopyTextureInfo from, to;
			from.texture = src.m_image;
			to.texture = dst.m_image;
			to.origin.z = slot * 6;
			for (uint32_t mip = 0; mip < src.m_levels; ++mip)
			{
				from.mipLevel = mip;
				to.mipLevel = base + mip;
				const uint32_t width = size >> to.mipLevel;
				const wgpu::Extent3D extent{ width, width, 6 };
				encoder.CopyTextureToTexture(&from, &to, &extent);
			}
		}
		arrays[kind] = std::move(array);
	}
	auto batch = encoder.Finish();
	m_queue.Submit(1, &batch);
	snapshot.m_textures.fill({});
	snapshot.m_textures[0] = std::move(arrays[0]);
	snapshot.m_textures[1] = std::move(arrays[1]);
}
