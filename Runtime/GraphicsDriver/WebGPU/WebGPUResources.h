#pragma once

#include "WebGPUGraphicsDriver.h"
#include <array>
#include "RHI/Shader.h"
#include "RHI/Surface.h"
#include "RHI/Cubemap.h"
#include "RHI/Fence.h"
#include "RHI/VertexDescription.h"

namespace Sailor::GraphicsDriver::WebGPU
{
	struct Shader final : RHIShader
	{
		Shader(ShaderStageLayout layout, wgpu::ShaderModule module, std::string_view label) :
			RHIShader(layout.m_stage), m_layout(std::move(layout)), m_module(std::move(module)), m_name(StringHash::Runtime(label)) {}

		ShaderStageLayout m_layout;
		wgpu::ShaderModule m_module;
		StringHash m_name;
	};

	inline constexpr uint32_t MaxSourceSets = 8;

	struct Pipeline
	{
		wgpu::RenderPipeline graphics;
		wgpu::ComputePipeline compute;
		TRefPtr<Shader> vertex, fragment;
		TVector<wgpu::BindGroupLayout> layouts;
		TVector<TVector<ShaderLayoutBinding>> groups;
		std::array<uint32_t, 4> sources{};
	};

	struct Commands final : RHICommandList
	{
		explicit Commands(ECommandListQueue queue) : RHICommandList(queue) {}

		// Queue writes bypass command encoding. An unused list may be discarded
		// by the frame graph without submission, so allocate on first use.
		wgpu::CommandEncoder& Encoder(const wgpu::Device& device)
		{
			if (!encoder)
			{
				wgpu::CommandEncoderDescriptor desc;
				if (!regions.IsEmpty())
				{
					desc.label = std::string_view(regions[0].ToString());
				}
				encoder = device.CreateCommandEncoder(&desc);
			}
			return encoder;
		}

		wgpu::CommandEncoder encoder;
		wgpu::CommandBuffer recorded;
		bool queueOnly = false;
		wgpu::RenderPassEncoder pass;
		wgpu::RenderBundleEncoder secondary;
		wgpu::RenderBundle bundle;
		TVector<wgpu::TextureFormat> colors;
		wgpu::TextureFormat depth{};
		RHITexturePtr depthSource, depthResolve;
		uint32_t samples = 1;
		glm::ivec2 extent{};
		glm::vec4 viewport{}, scissor{};
		glm::vec2 depthRange{ 0, 1 };
		TVector<StringHash> regions;
		TSharedPtr<Pipeline> pipeline;
		WGPURenderPipeline activePipeline = nullptr;
		std::array<WGPUBindGroup, 4> activeGroups{};
		std::array<uint64_t, MaxSourceSets> revisions{};
		uint32_t changedSources = 0;
		RHIMaterialPtr material;
		TVector<RHIShaderBindingSetPtr> bindings;
		RHIBufferPtr constants, vertices, indices;
		uint32_t vertexOffset = 0, indexOffset = 0;
		wgpu::IndexFormat indexFormat = wgpu::IndexFormat::Uint32;
		bool meshDirty = false;
		bool dirty = false;

		std::string_view Label() const
		{
			return regions.IsEmpty() ? std::string_view{} : regions.Last()->ToString();
		}
	};

	inline Commands& List(const RHICommandListPtr& list)
	{
		return *static_cast<Commands*>(list.GetRawPtr());
	}

	struct CachedGroup
	{
		wgpu::BindGroup group;
		uint64_t lastUse = 0;
		TVector<wgpu::Buffer> buffers;
		TVector<wgpu::TextureView> views;
	};

	class PipelineCache
	{
	public:
		explicit PipelineCache(const wgpu::Device& device);
		TSharedPtr<Pipeline> Graphics(const Commands& cmd, const RHIMaterial& material);
		TSharedPtr<Pipeline> Compute(const RHIShaderPtr& shader);
		void Bind(Commands& cmd, wgpu::ComputePassEncoder* compute = nullptr);
		void Collect();

		wgpu::Device device;
		wgpu::Sampler samplers[4];
		TMap<uint64_t, TSharedPtr<Pipeline>> pipelines;
		TMap<uint64_t, CachedGroup> groups;
		wgpu::Queue queue;
		TVector<RHIBufferPtr> uniforms;
		TVector<uint8_t> lastConstants;
		uint32_t nextUniform = 0;
		uint64_t frame = 0;
	};

	wgpu::TextureFormat Format(EFormat format);
	uint32_t PixelSize(EFormat format);
	void MakeView(RHITexture& dst, const RHITexture& src, uint32_t baseMip, uint32_t levels, uint32_t layer = 0,
		wgpu::TextureViewDimension dimension = wgpu::TextureViewDimension::e2D);
}
