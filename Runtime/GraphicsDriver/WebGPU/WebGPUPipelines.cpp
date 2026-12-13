#include "WebGPUResources.h"

#include <array>
#include <stdexcept>

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::GraphicsDriver::WebGPU;

namespace
{
	// size_t is 32-bit in this build. Keep the full key for the RHI descriptor cache.
	void Append(uint64_t& key, uint32_t value)
	{
		key = (key ^ value) * 1099511628211ull;
	}

	template<class T>
	void Append(uint64_t& key, T* handle)
	{
		Append(key, reinterpret_cast<uintptr_t>(handle));
	}

	wgpu::VertexFormat VertexFormat(EFormat format)
	{
		using V = wgpu::VertexFormat;
		switch (format)
		{
		case EFormat::R32_SFLOAT: return V::Float32;
		case EFormat::R32G32_SFLOAT: return V::Float32x2;
		case EFormat::R32G32B32_SFLOAT: return V::Float32x3;
		case EFormat::R32G32B32A32_SFLOAT: return V::Float32x4;
		case EFormat::R32G32B32A32_UINT: return V::Uint32x4;
		case EFormat::R16G16B16A16_UINT: return V::Uint16x4;
		case EFormat::R8G8B8A8_UNORM: return V::Unorm8x4;
		default: throw std::runtime_error("Unsupported WebGPU vertex attribute.");
		}
	}

	wgpu::BlendState Blend(EBlendMode mode)
	{
		using F = wgpu::BlendFactor;
		wgpu::BlendState blend;
		blend.color.srcFactor = mode == EBlendMode::Multiply ? F::Dst : F::SrcAlpha;
		blend.color.dstFactor = F::OneMinusSrcAlpha;
		blend.alpha.srcFactor = F::Zero;
		blend.alpha.dstFactor = F::One;
		if (mode == EBlendMode::Additive)
		{
			blend.color.srcFactor = blend.color.dstFactor = F::One;
			blend.alpha = blend.color;
		}
		else if (mode == EBlendMode::AlphaBlending)
		{
			blend.alpha = blend.color;
			blend.alpha.operation = wgpu::BlendOperation::Subtract;
		}
		return blend;
	}

	void Merge(Pipeline& pipeline, const TRefPtr<Shader>& stage)
	{
		if (!stage)
		{
			return;
		}
		const auto& bindings = stage->m_layout.m_bindings;
		if (bindings.Num() > pipeline.groups.Num())
		{
			pipeline.groups.Resize(bindings.Num());
		}
		for (uint32_t i = 0; i < bindings.Num(); ++i)
		{
			auto& group = pipeline.groups[i];
			for (const auto& binding : bindings[i])
			{
				// Reflection maps several RHI sets into one WebGPU group.
				if (binding.m_set >= MaxSourceSets)
				{
					throw std::runtime_error("Invalid WebGPU source descriptor set.");
				}
				pipeline.sources.at(i) |= 1u << binding.m_set;
				const auto slot = group.FindIf([&](const auto& value) { return value.m_binding == binding.m_binding; });
				if (slot >= group.Num())
				{
					group.Add(binding);
				}
				else if (group[slot].m_type != binding.m_type)
				{
					throw std::runtime_error("Conflicting shader layouts for " + stage->m_name.ToString());
				}
			}
		}
	}

	void Reflect(Pipeline& pipeline)
	{
		Merge(pipeline, pipeline.vertex);
		Merge(pipeline, pipeline.fragment);
		for (uint32_t i = 0; i < pipeline.groups.Num(); ++i)
		{
			pipeline.layouts.Add(pipeline.compute ? pipeline.compute.GetBindGroupLayout(i) : pipeline.graphics.GetBindGroupLayout(i));
		}
	}

	template<class F>
	void Render(Commands& list, F&& record)
	{
		if (list.secondary)
		{
			record(list.secondary);
		}
		else
		{
			record(list.pass);
		}
	}
}

PipelineCache::PipelineCache(const wgpu::Device& gpu) : device(gpu), queue(gpu.GetQueue())
{
	for (uint32_t i = 0; i < 4; ++i)
	{
		wgpu::SamplerDescriptor desc;
		if (i & 1)
		{
			desc.addressModeU = desc.addressModeV = desc.addressModeW = wgpu::AddressMode::Repeat;
		}
		if (!(i & 2))
		{
			desc.magFilter = desc.minFilter = wgpu::FilterMode::Linear;
			desc.mipmapFilter = wgpu::MipmapFilterMode::Linear;
			desc.maxAnisotropy = (i & 1) ? 4 : 1;
		}
		samplers[i] = device.CreateSampler(&desc);
	}
}

TSharedPtr<Pipeline> PipelineCache::Graphics(const Commands& cmd, const RHIMaterial& material)
{
	const auto& state = material.GetRenderState();
	const auto& vertices = material.GetVertexDescription();
	const auto vertex = material.GetVertexShader().StaticCast<Shader>();
	const auto fragment = material.GetFragmentShader().StaticCast<Shader>();
	uint64_t key = 14695981039346656037ull;
	Append(key, vertex.GetRawPtr());
	Append(key, fragment.GetRawPtr());
	Append(key, std::hash<RenderState>{}(state));
	Append(key, vertices.GetRawPtr());
	Append(key, uint32_t(material.GetTopology()));
	Append(key, cmd.samples);
	Append(key, cmd.viewport.w < 0 ? 1u : 0u);
	Append(key, uint32_t(cmd.depth));
	for (const auto format : cmd.colors)
	{
		Append(key, uint32_t(format));
	}
	auto& cached = pipelines[key];
	if (cached)
	{
		return cached;
	}
	if (!vertex || !vertices)
	{
		throw std::runtime_error("A WebGPU graphics pipeline requires a vertex shader and vertex layout.");
	}
	wgpu::RenderPipelineDescriptor desc;
	desc.label = std::string_view(vertex->m_name.ToString());
	desc.vertex.module = vertex->m_module;
	wgpu::ConstantEntry flip;
	if (cmd.viewport.w < 0)
	{
		flip.key = "999";
		flip.value = 1;
		desc.vertex.constantCount = 1;
		desc.vertex.constants = &flip;
	}
	std::array<wgpu::VertexAttribute, 16> attributes;
	wgpu::VertexBufferLayout layout;
	layout.arrayStride = vertices->GetVertexStride();
	layout.attributes = attributes.data();
	for (const auto& attr : vertices->GetAttributeDescriptions())
	{
		if (vertex->m_layout.m_vertexAttributeBindings.Contains(attr.m_location))
		{
			auto& entry = attributes.at(layout.attributeCount++);
			entry.format = VertexFormat(attr.m_format);
			entry.offset = attr.m_offset;
			entry.shaderLocation = attr.m_location;
		}
	}
	desc.vertex.bufferCount = layout.attributeCount ? 1 : 0;
	desc.vertex.buffers = &layout;
	desc.multisample.count = cmd.samples;
	desc.primitive.cullMode = state.GetCullMode() == ECullMode::Back ? wgpu::CullMode::Back :
		state.GetCullMode() == ECullMode::Front ? wgpu::CullMode::Front : wgpu::CullMode::None;
	switch (material.GetTopology())
	{
	case EPrimitiveTopology::PointList: desc.primitive.topology = wgpu::PrimitiveTopology::PointList; break;
	case EPrimitiveTopology::LineList: desc.primitive.topology = wgpu::PrimitiveTopology::LineList; break;
	case EPrimitiveTopology::TriangleList: desc.primitive.topology = wgpu::PrimitiveTopology::TriangleList; break;
	default: throw std::runtime_error("Unsupported WebGPU primitive topology.");
	}
	wgpu::DepthStencilState depth;
	if (cmd.depth != wgpu::TextureFormat::Undefined)
	{
		desc.depthStencil = &depth;
		depth.format = cmd.depth;
		depth.depthWriteEnabled = state.IsEnabledZWrite();
		depth.depthCompare = state.IsDepthTestEnabled() ?
			static_cast<wgpu::CompareFunction>(uint32_t(state.GetDepthCompare()) + 1u) : wgpu::CompareFunction::Always;
		depth.depthBias = int32_t(state.GetDepthBias());
	}
	std::array<wgpu::ColorTargetState, 8> colors;
	wgpu::FragmentState frag;
	const auto blend = Blend(state.GetBlendMode());
	if (fragment)
	{
		frag.module = fragment->m_module;
		frag.targets = colors.data();
		frag.targetCount = cmd.colors.Num();
		for (size_t i = 0; i < cmd.colors.Num(); ++i)
		{
			auto& target = colors.at(i);
			target.format = cmd.colors[i];
			if (!(fragment->m_layout.m_fragmentOutputMask & (1u << i)))
			{
				target.writeMask = wgpu::ColorWriteMask::None;
			}
			else if (i < 2 && state.GetBlendMode() != EBlendMode::None)
			{
				target.blend = &blend;
			}
		}
		desc.fragment = &frag;
	}
	cached = TSharedPtr<Pipeline>::Make();
	cached->vertex = vertex;
	cached->fragment = fragment;
	cached->graphics = device.CreateRenderPipeline(&desc);
	Reflect(*cached);
	return cached;
}

TSharedPtr<Pipeline> PipelineCache::Compute(const RHIShaderPtr& shader)
{
	const auto stage = shader.StaticCast<Shader>();
	auto& cached = pipelines[reinterpret_cast<uintptr_t>(shader.GetRawPtr())];
	if (!cached)
	{
		wgpu::ComputePipelineDescriptor desc;
		desc.label = std::string_view(stage->m_name.ToString());
		desc.compute.module = stage->m_module;
		cached = TSharedPtr<Pipeline>::Make();
		cached->compute = device.CreateComputePipeline(&desc);
		cached->vertex = stage;
		Reflect(*cached);
	}
	return cached;
}

void PipelineCache::Bind(Commands& cmd, wgpu::ComputePassEncoder* compute)
{
	if (!cmd.dirty)
	{
		return;
	}
	// Viewport direction can change after BindMaterial and before the draw.
	if (!compute && !cmd.pipeline)
	{
		cmd.pipeline = Graphics(cmd, *cmd.material);
		if (cmd.activePipeline != cmd.pipeline->graphics.Get())
		{
			Render(cmd, [&](auto& pass) { pass.SetPipeline(cmd.pipeline->graphics); });
			cmd.activePipeline = cmd.pipeline->graphics.Get();
			cmd.activeGroups.fill(nullptr);
		}
	}
	const auto& pipeline = *cmd.pipeline;
	for (uint32_t set = 0; set < pipeline.groups.Num(); ++set)
	{
		if (!compute && cmd.activeGroups[set] && !(pipeline.sources[set] & cmd.changedSources))
		{
			continue;
		}
		const auto& group = pipeline.groups[set];
		const auto& layout = pipeline.layouts[set];
		bool mapped = false;
		uint64_t key = 14695981039346656037ull;
		Append(key, layout.Get());
		TVector<wgpu::BindGroupEntry, Memory::TInlineAllocator<2048>> entries(group.Num());
		for (size_t i = 0; i < group.Num(); ++i)
		{
			const auto& resource = group[i];
			auto& entry = entries[i];
			entry.binding = resource.m_binding;
			const auto missing = [&]()
			{
				throw std::runtime_error(pipeline.vertex->m_name.ToString() + " missing group " + std::to_string(set) +
					" slot " + std::to_string(entry.binding) + " " + resource.m_name.ToString());
			};
			const RHIShaderBindingPtr* binding = nullptr;
			const uint32_t source = resource.m_set;
			if (source < cmd.bindings.Num() && cmd.bindings[source])
			{
				const auto& bindings = cmd.bindings[source]->GetShaderBindings();
				if (!bindings.Find(resource.m_name, binding) && source == set && resource.m_type != EShaderBindingType::Sampler)
				{
					for (const auto& pair : bindings)
					{
						if (pair.m_second && pair.m_second->GetLayout().m_binding == entry.binding)
						{
							binding = &pair.m_second;
							break;
						}
					}
				}
			}
			if (resource.m_type == EShaderBindingType::Sampler)
			{
				auto sampler = resource.m_name == "sailorRepeat"_h ? 1u : 0u;
				if (binding)
				{
					if (auto texture = (*binding)->GetTextureBinding())
					{
						sampler = (texture->GetClamping() == ETextureClamping::Repeat ? 1u : 0u) |
							(texture->GetFiltration() == ETextureFiltration::Nearest ? 2u : 0u);
					}
				}
				entry.sampler = samplers[sampler];
				Append(key, entry.sampler.Get());
			}
			else if (resource.IsBuffer())
			{
				const auto buffer = set == 0 && entry.binding == 30 ? cmd.constants : binding ? (*binding)->m_buffer : RHIBufferPtr{};
				if (!buffer)
				{
					missing();
				}
				if (!buffer->m_hostData.IsEmpty())
				{
					mapped = true;
					queue.WriteBuffer(buffer->m_buffer, 0, buffer->m_hostData.GetData(), buffer->m_hostData.Num());
				}
				entry.buffer = buffer->m_buffer;
				Append(key, entry.buffer.Get());
			}
			else
			{
				const uint32_t mip = binding && resource.m_type == EShaderBindingType::StorageImage &&
					(*binding)->GetTextureBindings().Num() > 1 ? cmd.storageMip : 0;
				auto image = binding ? (*binding)->GetTextureBinding(mip) : RHITexturePtr{};
				if (!image)
				{
					missing();
				}
				entry.textureView = resource.m_type == EShaderBindingType::StorageImage ? image->m_webgpu.m_attachment : image->m_webgpu.m_view;
				Append(key, entry.textureView.Get());
			}
		}
		auto& cached = groups[key];
		if (!cached.group)
		{
			wgpu::BindGroupDescriptor desc;
			desc.layout = layout;
			desc.entryCount = entries.Num();
			desc.entries = entries.GetData();
			cached.group = device.CreateBindGroup(&desc);
			// Retain handles used by the key until the bind group expires.
			for (size_t i = 0; i < entries.Num(); ++i)
			{
				if (entries[i].buffer)
				{
					cached.buffers.Add(entries[i].buffer);
				}
				if (entries[i].textureView)
				{
					cached.views.Add(entries[i].textureView);
				}
			}
		}
		cached.lastUse = frame;
		if (compute)
		{
			compute->SetBindGroup(set, cached.group);
		}
		else if (cmd.activeGroups.at(set) != cached.group.Get())
		{
			// A mapped buffer may change without a descriptor update.
			cmd.activeGroups[set] = mapped ? nullptr : cached.group.Get();
			Render(cmd, [&](auto& pass) { pass.SetBindGroup(set, cached.group); });
		}
	}
	cmd.changedSources = 0;
	cmd.dirty = false;
}

void PipelineCache::Collect()
{
	++frame;
	nextUniform = 0;
	if (frame % 8 == 0)
	{
		const auto keys = groups.GetKeys();
		for (const auto key : keys)
		{
			if (groups[key].lastUse + 8 < frame)
			{
				groups.Remove(key);
			}
		}
	}
}

void WebGPUGraphicsDriver::BindMaterial(RHICommandListPtr cmd, RHIMaterialPtr material)
{
	auto& list = List(cmd);
	list.material = std::move(material);
	list.pipeline.Clear();
	list.dirty = true;
}

void WebGPUGraphicsDriver::Dispatch(RHICommandListPtr cmd, RHIShaderPtr computeShader, uint32_t groupSizeX, uint32_t groupSizeY, uint32_t groupSizeZ, const TVector<RHIShaderBindingSetPtr>& bindings, const void* pPushConstantsData, uint32_t sizePushConstantsData)
{
	auto& list = List(cmd);
	if (sizePushConstantsData)
	{
		PushConstants(cmd, {}, sizePushConstantsData, pPushConstantsData);
	}
	// The cook lowers writable imageCube arrays to one six-layer view per
	// dispatch and 16x16 workgroups. The first push word selects the mip.
	list.storageMip = 0;
	if (groupSizeZ == 6 && !bindings.IsEmpty() && bindings[0])
	{
		for (const auto& pair : bindings[0]->GetShaderBindings())
		{
			const auto& binding = pair.m_second;
			if (binding->GetLayout().m_type == EShaderBindingType::StorageImage &&
				binding->GetTextureBinding().DynamicCast<RHICubemap>())
			{
				if (binding->GetTextureBindings().Num() > 1 && sizePushConstantsData >= sizeof(uint32_t))
				{
					memcpy(&list.storageMip, pPushConstantsData, sizeof(uint32_t));
				}
				auto output = binding->GetTextureBinding(list.storageMip);
				const auto extent = output->GetExtent();
				groupSizeX = (extent.x + 15) / 16;
				groupSizeY = (extent.y + 15) / 16;
			}
		}
	}
	list.pipeline = m_pipelines->Compute(computeShader);
	list.bindings = bindings;
	list.dirty = true;
	wgpu::ComputePassDescriptor desc;
	desc.label = std::string_view(list.pipeline->vertex->m_name.ToString());
	auto pass = list.encoder.BeginComputePass(&desc);
	pass.SetPipeline(list.pipeline->compute);
	m_pipelines->Bind(list, &pass);
	pass.DispatchWorkgroups(groupSizeX, groupSizeY, groupSizeZ);
	++cmd->m_recordedCommands;
	pass.End();
}

void WebGPUGraphicsDriver::BindVertexBuffer(RHICommandListPtr cmd, RHIBufferPtr vertexBuffer, uint32_t offset)
{
	auto& list = List(cmd);
	list.vertices = std::move(vertexBuffer);
	list.vertexOffset = offset;
	list.meshDirty = true;
}

void WebGPUGraphicsDriver::BindIndexBuffer(RHICommandListPtr cmd, RHIBufferPtr indexBuffer, uint32_t offset, bool bUint16InsteadOfUint32)
{
	auto& list = List(cmd);
	list.indices = std::move(indexBuffer);
	list.indexOffset = offset;
	list.indexFormat = bUint16InsteadOfUint32 ? wgpu::IndexFormat::Uint16 : wgpu::IndexFormat::Uint32;
	list.meshDirty = true;
}

bool WebGPUGraphicsDriver::BindShaderBindings(RHICommandListPtr cmd, RHIMaterialPtr material, const TVector<RHIShaderBindingSetPtr>& bindings)
{
	auto& list = List(cmd);
	if (bindings.Num() > MaxSourceSets)
	{
		throw std::runtime_error("Too many WebGPU source descriptor sets.");
	}
	if (list.bindings.Num() != bindings.Num())
	{
		list.changedSources = ~0u;
		list.bindings.Resize(bindings.Num());
	}
	for (uint32_t i = 0; i < bindings.Num(); ++i)
	{
		const auto revision = bindings[i] ? bindings[i]->GetDescriptorRevision() : 0;
		if (list.bindings[i] != bindings[i] || list.revisions[i] != revision)
		{
			list.changedSources |= 1u << i;
			list.bindings[i] = bindings[i];
			list.revisions[i] = revision;
		}
	}
	list.dirty = true;
	return true;
}

// RHI permits binding geometry before a pass and reusing it across passes.
static void BindMesh(Commands& list)
{
	if (list.meshDirty)
	{
		Render(list, [&](auto& pass)
		{
			pass.SetVertexBuffer(0, list.vertices->m_buffer, list.vertexOffset);
			pass.SetIndexBuffer(list.indices->m_buffer, list.indexFormat, list.indexOffset);
		});
		list.meshDirty = false;
	}
}

void WebGPUGraphicsDriver::DrawIndexed(RHICommandListPtr cmd, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, uint32_t vertexOffset, uint32_t firstInstance)
{
	auto& list = List(cmd);
	BindMesh(list);
	m_pipelines->Bind(list);
	Render(list, [&](auto& pass) { pass.DrawIndexed(indexCount, instanceCount, firstIndex, int32_t(vertexOffset), firstInstance); });
	cmd->RecordDrawCallStats(instanceCount);
	++cmd->m_recordedCommands;
}

void WebGPUGraphicsDriver::DrawIndexedIndirect(RHICommandListPtr cmd, RHIBufferPtr buffer, size_t offset, uint32_t drawCount, uint32_t stride)
{
	auto& list = List(cmd);
	BindMesh(list);
	m_pipelines->Bind(list);
	Render(list, [&](auto& pass)
	{
		cmd->m_recordedCommands += drawCount;
		for (uint32_t i = 0; i < drawCount; ++i, offset += stride)
		{
			if (buffer->m_hostData.IsEmpty())
			{
				pass.DrawIndexedIndirect(buffer->m_buffer, offset);
			}
			else
			{
				// Browsers without indirect-first-instance would silently skip these draws.
				DrawIndexedIndirectData draw;
				std::memcpy(&draw, buffer->m_hostData.GetData() + offset, sizeof(draw));
				pass.DrawIndexed(draw.m_indexCount, draw.m_instanceCount, draw.m_firstIndex, draw.m_vertexOffset, draw.m_firstInstance);
			}
		}
	});
}
