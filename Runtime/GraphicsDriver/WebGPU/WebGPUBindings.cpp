#include "Settings/GraphicsSettings.h"
#include "WebGPUResources.h"
#include "AssetRegistry/Shader/ShaderCompiler.h"
#include <stdexcept>

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::GraphicsDriver::WebGPU;

namespace
{
	RHITexturePtr ArrayView(const RHITexturePtr& source, bool cube)
	{
		auto result = RHITexturePtr::Make(source->GetFiltration(), source->GetClamping(), false);
		auto& data = result->m_webgpu = source->m_webgpu;
		wgpu::TextureViewDescriptor desc;
		desc.dimension = cube ? wgpu::TextureViewDimension::CubeArray : wgpu::TextureViewDimension::e2DArray;
		data.m_view = data.m_image.CreateView(&desc);
		return result;
	}

	RHITexturePtr ShadowPages(const wgpu::Device& device, const TVector<RHITexturePtr>& maps)
	{
		constexpr uint32_t first = Settings::MaxShadowCascades;
		// Empty slots use the 1x1 fallback. Preserve sparse native page indices.
		uint32_t count = maps.Num() - first;
		while (count > 1 && maps[first + count - 1]->m_webgpu.m_extent.x == 1)
		{
			--count;
		}
		const auto& last = maps[first + count - 1];
		const auto& storage = last->m_webgpu;
		bool packed = storage.m_image.GetDepthOrArrayLayers() == count;
		for (uint32_t i = 0; packed && i < count; ++i)
		{
			const auto& page = maps[first + i]->m_webgpu;
			packed = page.m_extent.x == 1 || (page.m_image.Get() == storage.m_image.Get() && page.m_layer == i);
		}
		if (!packed)
		{
			// Republish only when pages change. Render straight into the layers
			// thereafter so cached shadow tiles need no per-frame copies.
			wgpu::TextureDescriptor desc;
			desc.label = "Local shadow atlas";
			desc.size = { uint32_t(storage.m_extent.x), uint32_t(storage.m_extent.y), count };
			desc.format = storage.m_format;
			desc.usage = storage.m_image.GetUsage();
			const auto array = device.CreateTexture(&desc);
			auto encoder = device.CreateCommandEncoder();
			const wgpu::Extent3D size{ desc.size.width, desc.size.height, 1 };
			for (uint32_t i = 0; i < count; ++i)
			{
				auto page = maps[first + i].DynamicCast<RHIRenderTarget>();
				if (!page || page->m_webgpu.m_extent.x == 1)
				{
					continue;
				}
				wgpu::TexelCopyTextureInfo src, dst;
				src.texture = page->m_webgpu.m_image;
				src.origin.z = page->m_webgpu.m_layer;
				dst.texture = array;
				dst.origin.z = i;
				encoder.CopyTextureToTexture(&src, &dst, &size);
				page->m_webgpu.m_image = array;
				MakeView(*page, *page, 0, 1, i);
				page->GetMipLayer(0)->m_webgpu = page->m_webgpu;
			}
			const auto commands = encoder.Finish();
			device.GetQueue().Submit(1, &commands);
		}
		return ArrayView(last, false);
	}

	RHIShaderBindingPtr AddBinding(RHIShaderBindingSetPtr& set, StringHash name, uint32_t slot,
		EShaderBindingType type, uint32_t size = 0)
	{
		ShaderLayoutBinding layout;
		for (const auto& existing : set->GetLayoutBindings())
		{
			if (existing.m_name == name)
			{
				layout = existing;
				break;
			}
		}
		layout.m_name = name;
		layout.m_binding = uint8_t(slot);
		layout.m_type = type;
		layout.m_size = (std::max)(layout.m_size, size);
		auto binding = set->GetOrAddShaderBinding(name);
		binding->SetLayout(layout);
		set->UpdateLayoutShaderBinding(layout);
		set->AdvanceDescriptorRevision();
		return binding;
	}

	RHIShaderBindingPtr AddImages(RHIShaderBindingSetPtr& set, StringHash name, const TVector<RHITexturePtr>& array,
		uint32_t slot, EShaderBindingType type)
	{
		auto binding = AddBinding(set, name, slot, type);
		binding->SetTextureBindings(array);
		set->RecalculateCompatibility();
		return binding;
	}
}

RHIShaderPtr WebGPUGraphicsDriver::LoadShaderModule(std::string_view label, std::string_view source, ShaderStageLayout layout)
{
	wgpu::ShaderSourceWGSL code;
	code.code = source;
	wgpu::ShaderModuleDescriptor desc;
	desc.label = label;
	desc.nextInChain = &code;
	return TRefPtr<Shader>::Make(std::move(layout), m_device.CreateShaderModule(&desc), label);
}

RHIShaderPtr WebGPUGraphicsDriver::CreateShader(EShaderStage shaderStage, const ShaderByteCode& shaderSpirv, const ShaderStageLayout* layout)
{
	if (!layout || shaderSpirv.IsEmpty() || shaderSpirv[0] == 0x07230203u)
	{
		throw std::runtime_error("WebGPU needs the cooked WGSL module and its reflected layout.");
	}
	std::string_view source(reinterpret_cast<const char*>(shaderSpirv.GetData()), shaderSpirv.Num() * 4);
	return LoadShaderModule("Shader", source.substr(0, source.find('\0')), *layout);
}

RHIMaterialPtr WebGPUGraphicsDriver::CreateMaterial(const RHIVertexDescriptionPtr& vertexDescription, EPrimitiveTopology topology, const RenderState& renderState, const Sailor::ShaderSetPtr& shader)
{
	auto bindings = CreateShaderBindings();
	FillShadersLayout(bindings, { shader->GetVertexShaderRHI(), shader->GetFragmentShaderRHI() }, 3);
	return CreateMaterial(vertexDescription, topology, renderState, shader, bindings);
}

RHIMaterialPtr WebGPUGraphicsDriver::CreateMaterial(const RHIVertexDescriptionPtr& vertexDescription, EPrimitiveTopology topology, const RenderState& renderState, const Sailor::ShaderSetPtr& shader, const RHIShaderBindingSetPtr& shaderBindings)
{
	auto material = RHIMaterialPtr::Make(renderState, shader->GetVertexShaderRHI(), shader->GetFragmentShaderRHI(),
		vertexDescription, topology, shader);
	material->SetBindings(shaderBindings);
	return material;
}

RHIShaderBindingSetPtr WebGPUGraphicsDriver::CreateShaderBindings()
{
	return RHIShaderBindingSetPtr::Make();
}

RHIShaderBindingSetPtr WebGPUGraphicsDriver::CloneMaterialShaderBindings(const RHIShaderBindingSetPtr& source)
{
	auto copy = CreateShaderBindings();
	copy->SetLayoutShaderBindings(source->GetLayoutBindings());
	for (const auto& pair : source->GetShaderBindings())
	{
		auto& dest = copy->GetOrAddShaderBinding(pair.m_first);
		const auto& binding = pair.m_second;
		dest->SetLayout(binding->GetLayout());
		dest->SetTextureBindings(binding->GetTextureBindings());
		if (auto buffer = binding->m_buffer)
		{
			dest->m_buffer = CreateBuffer(buffer->GetSize(), buffer->GetUsage(), buffer->GetMemoryProperty());
			CopyBuffer_Immediate(buffer, dest->m_buffer, buffer->GetSize(), 0, 0);
		}
	}
	copy->RecalculateCompatibility();
	return copy;
}

RHIShaderBindingPtr WebGPUGraphicsDriver::AddBufferToShaderBindings(RHIShaderBindingSetPtr& pShaderBindings, RHIBufferPtr buffer, StringHash name, uint32_t shaderBinding)
{
	const auto type = buffer->GetUsage() & UniformBuffer_Bit ? EShaderBindingType::UniformBuffer : EShaderBindingType::StorageBuffer;
	auto binding = AddBinding(pShaderBindings, name, shaderBinding, type, buffer->GetSize());
	buffer->m_buffer.SetLabel(std::string_view(name.ToString()));
	binding->m_buffer = std::move(buffer);
	pShaderBindings->RecalculateCompatibility();
	return binding;
}

RHIShaderBindingPtr WebGPUGraphicsDriver::AddSsboToShaderBindings(RHIShaderBindingSetPtr& pShaderBindings, StringHash name, size_t elementSize, size_t numElements, uint32_t shaderBinding, bool bBindSsboWithOffset)
{
	return AddBufferToShaderBindings(pShaderBindings, name, elementSize * numElements, shaderBinding, EShaderBindingType::StorageBuffer);
}

RHIShaderBindingPtr WebGPUGraphicsDriver::AddBufferToShaderBindings(RHIShaderBindingSetPtr& pShaderBindings, StringHash name, size_t size, uint32_t shaderBinding, EShaderBindingType bufferType)
{
	const bool uniform = bufferType == EShaderBindingType::UniformBuffer;
	const size_t allocation = uniform ? (size + 15u) & ~size_t(15u) : (std::max)(size, size_t(4));
	return AddBufferToShaderBindings(pShaderBindings, CreateBuffer(allocation, uniform ? UniformBuffer_Bit : StorageBuffer_Bit,
		DeviceLocal), name, shaderBinding);
}

RHIShaderBindingPtr WebGPUGraphicsDriver::AddSamplerToShaderBindings(RHIShaderBindingSetPtr& pShaderBindings, StringHash name, RHITexturePtr texture, uint32_t shaderBinding, bool bVariableDescriptorCount, uint32_t variableDescriptorUpperBound)
{
	return AddImages(pShaderBindings, name, { texture }, shaderBinding, EShaderBindingType::CombinedImageSampler);
}

RHIShaderBindingPtr WebGPUGraphicsDriver::AddSamplerToShaderBindings(RHIShaderBindingSetPtr& pShaderBindings, StringHash name, const TVector<RHITexturePtr>& array, uint32_t shaderBinding, bool bVariableDescriptorCount, uint32_t variableDescriptorUpperBound)
{
	if (name == "shadowMaps"_h && array.Num() > Settings::MaxShadowCascades)
	{
		// Cascades have different extents, so they cannot share a WebGPU array texture.
		constexpr StringHash cascadeNames[] = { "webCascade1"_h, "webCascade2"_h, "webCascade3"_h };
		for (uint32_t i = 0; i < std::size(cascadeNames); ++i)
		{
			AddImages(pShaderBindings, cascadeNames[i], { array[i + 1] }, 26 + i, EShaderBindingType::CombinedImageSampler);
		}
		AddImages(pShaderBindings, "webLocalShadows"_h, { ShadowPages(m_device, array) }, 29, EShaderBindingType::CombinedImageSampler);
	}
	if (name == "reflectionTextures"_h && array.Num())
	{
		const bool packed = array.Num() > 1 && array[0] != array[1];
		auto cube = packed ? array[0] : ArrayView(array[0], true);
		AddImages(pShaderBindings, "reflectionSheen"_h, { packed ? array[1] : cube }, 25, EShaderBindingType::CombinedImageSampler);
		return AddImages(pShaderBindings, name, { cube }, shaderBinding, EShaderBindingType::CombinedImageSampler);
	}
	return AddImages(pShaderBindings, name, array, shaderBinding, EShaderBindingType::CombinedImageSampler);
}

RHIShaderBindingPtr WebGPUGraphicsDriver::AddStorageImageToShaderBindings(RHIShaderBindingSetPtr& pShaderBindings, StringHash name, RHITexturePtr texture, uint32_t shaderBinding)
{
	return AddImages(pShaderBindings, name, { texture }, shaderBinding, EShaderBindingType::StorageImage);
}

RHIShaderBindingPtr WebGPUGraphicsDriver::AddStorageImageToShaderBindings(RHIShaderBindingSetPtr& pShaderBindings, StringHash name, const TVector<RHITexturePtr>& array, uint32_t shaderBinding)
{
	return AddImages(pShaderBindings, name, array, shaderBinding, EShaderBindingType::StorageImage);
}

RHIShaderBindingPtr WebGPUGraphicsDriver::AddShaderBinding(RHIShaderBindingSetPtr& pShaderBindings, const RHIShaderBindingPtr& binding, StringHash name, uint32_t shaderBinding)
{
	if (!binding)
	{
		return {};
	}
	auto copy = AddBinding(pShaderBindings, name, shaderBinding, binding->GetLayout().m_type, binding->GetLayout().m_size);
	copy->m_buffer = binding->m_buffer;
	copy->SetTextureBindings(binding->GetTextureBindings());
	pShaderBindings->RecalculateCompatibility();
	return copy;
}

bool WebGPUGraphicsDriver::FillShadersLayout(RHIShaderBindingSetPtr& pShaderBindings, const TVector<RHIShaderPtr>& shaders, uint32_t setNum)
{
	for (const auto& shader : shaders)
	{
		if (!shader)
		{
			continue;
		}
		const auto& sets = static_cast<Shader*>(shader.GetRawPtr())->m_layout.m_bindings;
		if (setNum < sets.Num())
		{
			for (const auto& layout : sets[setNum])
			{
				if (layout.m_type != EShaderBindingType::Sampler)
				{
					pShaderBindings->UpdateLayoutShaderBinding(layout);
				}
			}
		}
	}
	return true;
}

bool WebGPUGraphicsDriver::UpdateShaderBinding(RHIShaderBindingSetPtr bindings, StringHash binding, RHITexturePtr value, uint32_t index)
{
	if (!bindings || !value)
	{
		return false;
	}
	auto& entry = bindings->GetOrAddShaderBinding(binding);
	if (entry->GetTextureBinding(index) == value)
	{
		return true;
	}
	for (const auto& layout : bindings->GetLayoutBindings())
	{
		if (layout.m_name == binding)
		{
			entry->SetLayout(layout);
			break;
		}
	}
	entry->SetTextureBinding(index, std::move(value));
	bindings->AdvanceDescriptorRevision();
	bindings->RecalculateCompatibility();
	return true;
}

bool WebGPUGraphicsDriver::UpdateShaderBinding_Immediate(RHIShaderBindingSetPtr bindings, StringHash binding, const void* value, size_t size)
{
	const RHIShaderBindingPtr* found = nullptr;
	if (!bindings->GetShaderBindings().Find(binding, found) || !(*found)->m_buffer)
	{
		return false;
	}
	UpdateBuffer({}, (*found)->m_buffer, value, size, 0);
	return true;
}

void WebGPUGraphicsDriver::UpdateShaderBindingVariable(RHICommandListPtr cmd, RHIShaderBindingPtr binding, StringHash variable, const void* value, size_t size)
{
	ShaderLayoutBindingMember member;
	if (binding && binding->FindVariableInUniformBuffer(variable, member))
	{
		UpdateShaderBinding(cmd, binding, value, (std::min)(size, size_t(member.m_size)), member.m_absoluteOffset);
	}
}

void WebGPUGraphicsDriver::UpdateShaderBinding(RHICommandListPtr cmd, RHIShaderBindingPtr binding, const void* data, size_t size, size_t variableOffset)
{
	if (!binding || !binding->m_buffer)
	{
		throw std::runtime_error("Cannot upload to an unbound WebGPU buffer.");
	}
	UpdateBuffer(cmd, binding->m_buffer, data, size, variableOffset);
}

void WebGPUGraphicsDriver::SetMaterialParameter(RHICommandListPtr cmd, RHIShaderBindingSetPtr bindings, StringHash binding, StringHash variable, const void* value, size_t size)
{
	const RHIShaderBindingPtr* entry = nullptr;
	if (bindings->GetShaderBindings().Find(binding, entry))
	{
		UpdateShaderBindingVariable(cmd, *entry, variable, value, size);
	}
}

void WebGPUGraphicsDriver::PushConstants(RHICommandListPtr cmd, RHIMaterialPtr material, size_t size, const void* ptr)
{
	auto& cache = *m_pipelines;
	// Shadow batches in the same view push the same light matrix. A queued
	// draw keeps its buffer, so share identical values and advance only on change.
	if (!cache.nextUniform || cache.lastConstants.Num() != size ||
		std::memcmp(cache.lastConstants.GetData(), ptr, size) != 0)
	{
		const size_t bytes = (size + 15) & ~size_t(15);
		if (cache.nextUniform == cache.uniforms.Num())
		{
			cache.uniforms.Add({});
		}
		auto& slot = cache.uniforms[cache.nextUniform++];
		if (!slot || slot->GetSize() < bytes)
		{
			slot = CreateBuffer(bytes, UniformBuffer_Bit, DeviceLocal);
		}
		UpdateBuffer(cmd, slot, ptr, size, 0);
		cache.lastConstants.Resize(size);
		std::memcpy(cache.lastConstants.GetData(), ptr, size);
	}
	auto& list = List(cmd);
	list.constants = cache.uniforms[cache.nextUniform - 1];
	list.changedSources |= 1u;
	list.dirty = true;
}
