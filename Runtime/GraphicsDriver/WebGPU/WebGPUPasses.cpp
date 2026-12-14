#include "WebGPUResources.h"
#include "AssetRegistry/Shader/ShaderCompiler.h"
#include <array>
#include <stdexcept>

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::GraphicsDriver::WebGPU;

void WebGPUGraphicsDriver::SetBuiltin(StringHash id, const ShaderSetPtr& shader)
{
	if (shader->GetComputeShaderRHI())
	{
		m_equirect = shader->GetComputeShaderRHI();
		return;
	}
	const bool writeDepth = id == "resolveMsaa"_h || id == "clearTile"_h;
	RenderState state(false, writeDepth, 0, false, ECullMode::None);
	auto layout = RHIVertexDescriptionPtr::Make();
	m_transfers[id] = CreateMaterial(layout, EPrimitiveTopology::TriangleList, state, shader);
}

void WebGPUGraphicsDriver::DrawTransfer(const RHICommandListPtr& cmd, StringHash operation, const RHITexturePtr& source)
{
	const auto& material = m_transfers[operation];
	if (!material)
	{
		throw std::runtime_error("Missing attachment shader " + operation.ToString());
	}
	BindMaterial(cmd, material);
	if (source)
	{
		auto bindings = material->GetBindings();
		AddSamplerToShaderBindings(bindings, "src"_h, source, 0, false, 0);
		BindShaderBindings(cmd, material, { bindings });
	}
	auto& list = List(cmd);
	m_pipelines->Bind(list);
	list.pass.Draw(3);
	++list.m_recordedCommands;
}

bool WebGPUGraphicsDriver::FitsViewport(RHICommandListPtr cmd, float x, float y, float width, float height, glm::vec2 scissorOffset, glm::vec2 scissorExtent, float minDepth, float maxDepth)
{
	const auto& list = List(cmd);
	return list.viewport == glm::vec4(x, y, width, height) && list.scissor == glm::vec4(scissorOffset, scissorExtent) &&
		list.depthRange == glm::vec2(minDepth, maxDepth);
}

bool WebGPUGraphicsDriver::FitsDefaultViewport(RHICommandListPtr cmd)
{
	const auto extent = List(cmd).extent;
	return FitsViewport(cmd, 0, 0, extent.x, extent.y, {}, extent, 0, 1);
}

void WebGPUGraphicsDriver::SetViewport(RHICommandListPtr cmd, float x, float y, float width, float height, glm::vec2 scissorOffset, glm::vec2 scissorExtent, float minDepth, float maxDepth)
{
	auto& list = List(cmd);
	if (FitsViewport(cmd, x, y, width, height, scissorOffset, scissorExtent, minDepth, maxDepth))
	{
		return;
	}
	if ((height < 0) != (list.viewport.w < 0))
	{
		list.pipeline.Clear();
		list.dirty = true;
	}
	list.viewport = { x, y, width, height };
	list.scissor = { scissorOffset, scissorExtent };
	list.depthRange = { minDepth, maxDepth };
	if (!list.pass)
	{
		return;
	}
	const auto end = glm::clamp(scissorOffset + scissorExtent, glm::vec2(0), glm::vec2(list.extent));
	const auto start = glm::clamp(scissorOffset, glm::vec2(0), end);
	list.pass.SetViewport(x, height < 0 ? y + height : y, width, std::abs(height), minDepth, maxDepth);
	list.pass.SetScissorRect(uint32_t(start.x), uint32_t(start.y), uint32_t(end.x - start.x), uint32_t(end.y - start.y));
}

void WebGPUGraphicsDriver::SetDefaultViewport(RHICommandListPtr cmd)
{
	const auto extent = List(cmd).extent;
	SetViewport(cmd, 0, 0, extent.x, extent.y, {}, extent, 0, 1);
}

bool WebGPUGraphicsDriver::RenderSecondaryCommandBuffers(RHICommandListPtr cmd, TVector<RHICommandListPtr> secondaryCmds, const TVector<RHITexturePtr>& colorAttachments, RHITexturePtr depthStencilAttachment, glm::ivec4 renderArea, glm::ivec2 offset, bool bClearRenderTargets, glm::vec4 clearColor, float clearDepth, bool bSupportMultisampling, bool bStoreDepth)
{
	if (!BeginRenderPass(cmd, colorAttachments, depthStencilAttachment, renderArea, offset, bClearRenderTargets,
		clearColor, clearDepth, bSupportMultisampling, bStoreDepth))
	{
		return false;
	}
	for (const auto& secondary : secondaryCmds)
	{
		ExecuteSecondaryCommandList(cmd, secondary);
	}
	EndRenderPass(cmd);
	return true;
}

bool WebGPUGraphicsDriver::RenderSecondaryCommandBuffers(RHICommandListPtr cmd, TVector<RHICommandListPtr> secondaryCmds, const TVector<RHISurfacePtr>& colorAttachments, RHITexturePtr depthStencilAttachment, glm::ivec4 renderArea, glm::ivec2 offset, bool bClearRenderTargets, glm::vec4 clearColor, float clearDepth, bool bStoreDepth)
{
	if (!BeginRenderPass(cmd, colorAttachments, depthStencilAttachment, renderArea, offset, bClearRenderTargets,
		clearColor, clearDepth, bStoreDepth))
	{
		return false;
	}
	for (const auto& secondary : secondaryCmds)
	{
		ExecuteSecondaryCommandList(cmd, secondary);
	}
	EndRenderPass(cmd);
	return true;
}

bool WebGPUGraphicsDriver::BeginRenderPass(RHICommandListPtr cmd, const TVector<RHITexturePtr>& colorAttachments, RHITexturePtr depthStencilAttachment, glm::ivec4 renderArea, glm::ivec2 offset, bool bClearRenderTargets, glm::vec4 clearColor, float clearDepth, bool bSupportMultisampling, bool bStoreDepth)
{
	return BeginRenderPass(cmd, colorAttachments, {}, depthStencilAttachment, {}, renderArea, offset, bClearRenderTargets,
		clearColor, clearDepth, bSupportMultisampling, bStoreDepth);
}

bool WebGPUGraphicsDriver::BeginRenderPass(RHICommandListPtr cmd, const TVector<RHISurfacePtr>& colorAttachments, RHITexturePtr depthStencilAttachment, glm::ivec4 renderArea, glm::ivec2 offset, bool bClearRenderTargets, glm::vec4 clearColor, float clearDepth, bool bStoreDepth)
{
	TVector<RHITexturePtr> targets, resolves;
	for (const auto& attachment : colorAttachments)
	{
		targets.Add(attachment->GetTarget());
		resolves.Add(attachment->NeedsResolve() ? RHITexturePtr(attachment->GetResolved()) : RHITexturePtr{});
	}
	return BeginRenderPass(cmd, targets, resolves, depthStencilAttachment, {}, renderArea, offset, bClearRenderTargets,
		clearColor, clearDepth, true, bStoreDepth);
}

bool WebGPUGraphicsDriver::BeginRenderPass(RHICommandListPtr cmd, const TVector<RHITexturePtr>& colorAttachments, const TVector<RHITexturePtr>& colorAttachmentResolves, RHITexturePtr depthStencilAttachment, RHITexturePtr depthStencilResolve, glm::ivec4 renderArea, glm::ivec2 offset, bool bClearRenderTargets, glm::vec4 clearColor, float clearDepth, bool bSupportMultisampling, bool bStoreDepth)
{
	auto& list = List(cmd);
	const auto target = colorAttachments.IsEmpty() ? depthStencilAttachment : colorAttachments[0];
	if (!target)
	{
		return false;
	}
	list.extent = target->GetExtent();
	list.samples = uint32_t(target->GetMsaaSamples());
	list.colors.Clear(false);
	list.depth = wgpu::TextureFormat::Undefined;
	list.viewport = {};
	list.scissor = {};
	list.bindings.Clear(false);
	list.pipeline.Clear();
	list.material.Clear();
	wgpu::RenderPassDescriptor desc;
	desc.label = list.Label();
	std::array<wgpu::RenderPassColorAttachment, 8> colors;
	const auto load = bClearRenderTargets ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load;
	for (uint32_t i = 0; i < colorAttachments.Num(); ++i)
	{
		auto& output = colors.at(i);
		const auto& attachment = colorAttachments[i]->m_webgpu;
		output.view = attachment.m_attachment;
		output.loadOp = load;
		output.storeOp = wgpu::StoreOp::Store;
		output.clearValue = { clearColor.r, clearColor.g, clearColor.b, clearColor.a };
		list.colors.Add(attachment.m_format);
		if (list.samples > 1 && i < colorAttachmentResolves.Num() && colorAttachmentResolves[i])
		{
			output.resolveTarget = colorAttachmentResolves[i]->m_webgpu.m_attachment;
		}
	}
	desc.colorAttachmentCount = colorAttachments.Num();
	desc.colorAttachments = colors.data();
	wgpu::RenderPassDepthStencilAttachment depth;
	if (depthStencilAttachment)
	{
		if (bSupportMultisampling && (colorAttachments.IsEmpty() || list.samples > 1) &&
			depthStencilAttachment->GetMsaaSamples() == EMsaaSamples::Samples_1 && m_samples != EMsaaSamples::Samples_1)
		{
			depthStencilResolve = depthStencilAttachment;
			depthStencilAttachment = GetOrAddMsaaFramebufferRenderTarget(depthStencilAttachment->GetFormat(), list.extent, 0);
		}
		list.samples = uint32_t(depthStencilAttachment->GetMsaaSamples());
		list.depth = depthStencilAttachment->m_webgpu.m_format;
		desc.depthStencilAttachment = &depth;
		depth.view = depthStencilAttachment->m_webgpu.m_attachment;
		depth.depthLoadOp = load;
		depth.depthStoreOp = bStoreDepth || depthStencilResolve ? wgpu::StoreOp::Store : wgpu::StoreOp::Discard;
		depth.depthClearValue = clearDepth;
		// A depth-only prepass must publish the sampled scalar view even at 1x.
		// Colour passes that only load depth (including the resolve itself) skip it.
		if (depthStencilResolve || (bStoreDepth && (colorAttachments.IsEmpty() || bSupportMultisampling)))
		{
			list.depthSource = depthStencilAttachment;
			list.depthResolve = depthStencilResolve;
		}
	}
	list.activePipeline = nullptr;
	list.pass = list.Encoder(m_device).BeginRenderPass(&desc);
	list.meshDirty = true;
	SetViewport(cmd, renderArea.x, renderArea.y, renderArea.z, renderArea.w,
		glm::vec2(renderArea) + glm::vec2(offset), glm::vec2(renderArea.z, renderArea.w), 0, 1);
	return true;
}

void WebGPUGraphicsDriver::EndRenderPass(RHICommandListPtr cmd)
{
	auto& list = List(cmd);
	list.pass.End();
	list.pass = nullptr;
	if (list.depthSource)
	{
		ResolveDepth(cmd, std::move(list.depthSource), std::move(list.depthResolve));
	}
}

void WebGPUGraphicsDriver::ResolveDepth(const RHICommandListPtr& cmd, RHITexturePtr source, RHITexturePtr resolve)
{
	auto target = (resolve ? resolve : source).DynamicCast<RHIRenderTarget>();
	if (!target || !target->GetDepthAspect() || target->GetDepthAspect()->m_webgpu.m_image.Get() == source->m_webgpu.m_image.Get())
	{
		return;
	}
	BeginDebugRegion(cmd, "Resolve reverse Z"_h, {});
	const auto extent = target->GetExtent();
	BeginRenderPass(cmd, TVector<RHITexturePtr>{ target->GetDepthAspect() }, resolve,
		{ 0, 0, extent.x, extent.y }, {}, true, {}, 0, false, true);
	DrawTransfer(cmd, resolve ? "resolveMsaa"_h : "resolveDepth"_h, source);
	EndRenderPass(cmd);
	EndDebugRegion(cmd);
}

void WebGPUGraphicsDriver::ClearImage(RHICommandListPtr cmd, RHITexturePtr dst, const glm::vec4& clearColor)
{
	if (auto cube = dst.DynamicCast<RHICubemap>())
	{
		for (uint32_t mip = 0; mip < cube->GetMipLevels(); ++mip)
		{
			for (uint32_t face = 0; face < 6; ++face)
			{
				ClearImage(cmd, cube->GetFace(face, mip), clearColor);
			}
		}
		return;
	}
	const auto extent = dst->GetExtent();
	BeginRenderPass(cmd, TVector<RHITexturePtr>{ dst }, {}, { 0, 0, extent.x, extent.y }, {}, true, clearColor, 0, false, true);
	EndRenderPass(cmd);
}

void WebGPUGraphicsDriver::ClearDepthStencil(RHICommandListPtr cmd, RHITexturePtr dst, float depth, uint32_t stencil)
{
	const auto extent = dst->GetExtent();
	BeginRenderPass(cmd, TVector<RHITexturePtr>{}, dst, { 0, 0, extent.x, extent.y }, {}, true, {}, depth, false, true);
	// Both images can be cleared directly without a fullscreen depth copy.
	List(cmd).depthSource.Clear();
	EndRenderPass(cmd);
	if (auto target = dst.DynamicCast<RHIRenderTarget>(); target && target->GetDepthAspect() &&
		target->GetDepthAspect()->m_webgpu.m_image.Get() != dst->m_webgpu.m_image.Get())
	{
		ClearImage(cmd, target->GetDepthAspect(), glm::vec4(depth));
	}
}

void WebGPUGraphicsDriver::ClearAttachments(RHICommandListPtr cmd, glm::ivec4 renderArea, const glm::vec4& clearColor, float clearDepth)
{
	struct
	{
		glm::vec4 color;
		glm::vec4 depth;
	} params{ clearColor, glm::vec4(clearDepth) };
	PushConstants(cmd, {}, sizeof(params), &params);
	SetViewport(cmd, renderArea.x, renderArea.y, renderArea.z, renderArea.w, glm::vec2(renderArea),
		{ renderArea.z, renderArea.w }, 0, 1);
	DrawTransfer(cmd, "clearTile"_h);
}

bool WebGPUGraphicsDriver::BlitImage(RHICommandListPtr cmd, RHITexturePtr src, RHITexturePtr dst, glm::ivec4 srcRegionRect, glm::ivec4 dstRegionRect, ETextureFiltration filtration)
{
	if (!src || !dst || src->GetMsaaSamples() != EMsaaSamples::Samples_1 || dst->GetMsaaSamples() != EMsaaSamples::Samples_1)
	{
		return false;
	}
	if (auto cube = src.DynamicCast<RHICubemap>())
	{
		auto output = dst.DynamicCast<RHICubemap>();
		for (uint32_t face = 0; face < 6; ++face)
		{
			if (!output || !BlitImage(cmd, cube->GetFace(face), output->GetFace(face), srcRegionRect, dstRegionRect, filtration))
			{
				return false;
			}
		}
		return true;
	}
	const auto& a = src->m_webgpu;
	const auto& b = dst->m_webgpu;
	if (a.m_format == b.m_format && srcRegionRect.z == dstRegionRect.z && srcRegionRect.w == dstRegionRect.w &&
		a.m_image.Get() != b.m_image.Get())
	{
		wgpu::TexelCopyTextureInfo from, to;
		from.texture = a.m_image;
		from.origin = { uint32_t(srcRegionRect.x), uint32_t(srcRegionRect.y), a.m_layer };
		from.mipLevel = a.m_mip;
		to.texture = b.m_image;
		to.origin = { uint32_t(dstRegionRect.x), uint32_t(dstRegionRect.y), b.m_layer };
		to.mipLevel = b.m_mip;
		const wgpu::Extent3D extent{ uint32_t(srcRegionRect.z), uint32_t(srcRegionRect.w), 1 };
		List(cmd).Encoder(m_device).CopyTextureToTexture(&from, &to, &extent);
		++cmd->m_recordedCommands;
		return true;
	}
	if (IsDepthFormat(src->GetFormat()) || IsDepthFormat(dst->GetFormat()))
	{
		auto source = src.DynamicCast<RHIRenderTarget>();
		auto target = dst.DynamicCast<RHIRenderTarget>();
		return source && target && BlitImage(cmd, source->GetDepthAspect(), target->GetDepthAspect(),
			srcRegionRect, dstRegionRect, filtration);
	}
	BeginRenderPass(cmd, TVector<RHITexturePtr>{ dst }, {}, dstRegionRect, {}, false, {}, 0, false, true);
	DrawTransfer(cmd, "filter"_h, src);
	EndRenderPass(cmd);
	return true;
}

void WebGPUGraphicsDriver::GenerateMipMaps(RHICommandListPtr cmd, RHITexturePtr target)
{
	const auto levels = target->m_webgpu.m_levels;
	if (levels <= 1)
	{
		return;
	}
	const auto cube = target.DynamicCast<RHICubemap>();
	const auto renderTarget = target.DynamicCast<RHIRenderTarget>();
	// Reuse single-level views so the transfer bind groups survive across frames.
	const bool linear = target->GetFiltration() == ETextureFiltration::Linear && target->GetClamping() == ETextureClamping::Clamp;
	auto mip = [&](uint32_t layer, uint32_t level)
	{
		if (linear && cube)
		{
			return cube->GetFace(layer, level);
		}
		if (linear && renderTarget)
		{
			return renderTarget->GetMipLayer(level);
		}
		auto view = RHITexturePtr::Make(ETextureFiltration::Linear, ETextureClamping::Clamp, false);
		MakeView(*view, *target, level, 1, layer);
		return view;
	};

	BeginDebugRegion(cmd, "Generate mipmaps"_h, {});
	for (uint32_t layer = 0; layer < (cube ? 6u : 1u); ++layer)
	{
		auto read = mip(layer, 0);
		for (uint32_t level = 1; level < levels; ++level)
		{
			auto write = mip(layer, level);
			const auto extent = write->GetExtent();
			BeginRenderPass(cmd, TVector<RHITexturePtr>{ write }, {}, { 0, 0, extent.x, extent.y }, {}, true, {}, 0, false, true);
			DrawTransfer(cmd, "filter"_h, read);
			EndRenderPass(cmd);
			read = std::move(write);
		}
	}
	EndDebugRegion(cmd);
}

bool WebGPUGraphicsDriver::ConvertEquirect2Cubemap(RHICommandListPtr cmd, RHITexturePtr equirect, RHICubemapPtr cubemap)
{
	if (!m_equirect || !equirect || !cubemap)
	{
		return false;
	}
	auto bindings = CreateShaderBindings();
	AddSamplerToShaderBindings(bindings, "src"_h, equirect, 0, false, 0);
	AddStorageImageToShaderBindings(bindings, "dst"_h, cubemap, 1);
	const auto extent = cubemap->GetExtent();
	Dispatch(cmd, m_equirect, EnvironmentGroupCount(extent.x), EnvironmentGroupCount(extent.y), 6, { bindings }, nullptr, 0);
	return true;
}
