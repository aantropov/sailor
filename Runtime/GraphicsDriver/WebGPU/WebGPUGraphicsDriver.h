#pragma once

#include "RHI/GraphicsDriver.h"
#include "RHI/ShaderLayout.h"
#include "RHI/Material.h"
#include "RHI/Buffer.h"
#include "RHI/RenderTarget.h"
#include "RHI/CommandList.h"
#include "RHI/Reflections.h"
#include <webgpu/webgpu_cpp.h>

namespace Sailor::GraphicsDriver::WebGPU
{
	using namespace Sailor::RHI;

	class PipelineCache;

	// Render bundles have no dynamic scissors. Secondary lists with dynamic
	// state record their draw calls into the enclosing RHI pass on execution.
	struct InlineCommands : RHICommandList
	{
		InlineCommands() : RHICommandList(ECommandListQueue::Graphics) {}
		virtual void Encode(const RHICommandListPtr& primary) = 0;
	};

	class WebGPUGraphicsDriver final : public IGraphicsDriver, public IGraphicsDriverCommands
	{
	public:
		WebGPUGraphicsDriver();
		~WebGPUGraphicsDriver() override;

		void PrepareReflectionTextures(RHISceneReflectionsSnapshot& snapshot) override;
		const wgpu::Queue& Queue() const { return m_queue; }
		uint64_t GetPresentedFrameCount() const override { return m_presented; }
		void Resize(glm::ivec2 extent);
		void SetBuiltin(StringHash id, const ShaderSetPtr& shader);
		RHIShaderPtr LoadShaderModule(std::string_view label, std::string_view source, ShaderStageLayout layout);

		void Initialize(Platform::Window* pViewport, EMsaaSamples msaaSamples, bool bIsDebug) override;
		bool BeginConditionalDestroy() override { return true; }

		// The browser owns presentation timing. The optional RHI timestamp API is disabled.
		bool StartGpuTracking() override { return false; }
		GpuStats FinishGpuTracking() override { return {}; }
		bool SupportsIndirectFirstInstance() const override { return m_bIndirectFirstInstance; }
		bool PrefersDirectDraws() const override { return true; }
		bool SupportsGpuFrameTimeQueries() const override { return false; }
		bool BeginGpuFrameTimeQuery(uint64_t generation) override { return false; }
		uint32_t BeginGpuFrameTimeRange(RHICommandListPtr commandList) override { return InvalidGpuFrameTimeRange; }
		void EndGpuFrameTimeRange(RHICommandListPtr commandList, uint32_t range) override {  }
		void EndGpuFrameTimeQuery() override {  }
		void CommitGpuFrameTimeQuery() override {  }
		void CancelGpuFrameTimeQuery() override {  }
		std::optional<GpuTimingResult> TakeGpuTimingResult() override { return {}; }
		uint32_t GetNumSubmittedCommandBuffers() const override { return m_submissions; }
		bool ShouldFixLostDevice(const Platform::Window* pViewport) override { return false; }
		bool FixLostDevice(Platform::Window* pViewport) override { return false; }

		bool BeginRenderSubmission(uint32_t& outFlightSlot, bool& outHasSwapchainImage, bool bDeferPresentation) override;
		uint32_t GetMaxFramesInFlight() const override { return FlightCount; }
		bool CanSubmit() const;
		bool AcquireNextImage() override;
		FrameSubmissionResult PresentFrame(const Sailor::FrameState& state, const TVector<RHICommandListPtr>& primaryCommandBuffers,
			const TVector<RHISemaphorePtr>& waitSemaphores, RHIFencePtr completion) override;
		FrameSubmissionResult SubmitFrameWithoutPresent(const TVector<RHICommandListPtr>& primaryCommandBuffers,
			const TVector<RHISemaphorePtr>& waitSemaphores, RHIFencePtr completion) override;

		void SetDebugName(RHIResourcePtr resource, const std::string& name) override;
		void SetDebugName(RHIResourcePtr resource, StringHash name) override;
		void WaitIdle() override;
		RHIRenderTargetPtr GetBackBuffer() const override { return m_backBuffer; }
		RHIRenderTargetPtr GetDepthBuffer() const override { return m_depth; }
		RHISemaphorePtr CreateWaitSemaphore() override;

		RHICommandListPtr CreateCommandList(bool bIsSecondary, ECommandListQueue queue) override;
		RHIBufferPtr CreateBuffer(size_t size, EBufferUsageFlags usage, EMemoryPropertyFlags properties) override;
		RHIBufferPtr CreateBuffer(RHICommandListPtr& cmdBuffer, const void* pData, size_t size, EBufferUsageFlags usage,
			EMemoryPropertyFlags properties) override;
		RHIBufferPtr CreateIndirectBuffer(size_t size) override;
		RHIShaderPtr CreateShader(EShaderStage shaderStage, const ShaderByteCode& shaderSpirv, const ShaderStageLayout* layout) override;
		RHITexturePtr CreateTexture(const void* pData, size_t size, glm::ivec3 extent, uint32_t mipLevels, ETextureType type,
			ETextureFormat format, ETextureFiltration filtration, ETextureClamping clamping, ETextureUsageFlags usage,
			ESamplerReductionMode reduction) override;
		RHIRenderTargetPtr CreateRenderTarget(glm::ivec2 extent, uint32_t mipMapLevel, ETextureFormat format,
			ETextureFiltration filtration, ETextureClamping clamping, ETextureUsageFlags usage, ESamplerReductionMode reduction) override;
		RHIRenderTargetPtr CreateRenderTarget(RHICommandListPtr cmdList, glm::ivec2 extent, uint32_t mipMapLevel, ETextureFormat format,
			ETextureFiltration filtration, ETextureClamping clamping, ETextureUsageFlags usage, ESamplerReductionMode reduction) override;
		RHISurfacePtr CreateSurface(glm::ivec2 extent, uint32_t mipMapLevel, ETextureFormat format, ETextureFiltration filtration,
			ETextureClamping clamping, ETextureUsageFlags usage) override;
		RHISurfacePtr CreateSurface(RHIRenderTargetPtr resolved) override;
		RHICubemapPtr CreateCubemap(glm::ivec2 extent, uint32_t mipMapLevel, ETextureFormat format, ETextureFiltration filtration,
			ETextureClamping clamping, ETextureUsageFlags usage, ESamplerReductionMode reduction) override;

		RHIMaterialPtr CreateMaterial(const RHIVertexDescriptionPtr& vertexDescription, EPrimitiveTopology topology,
			const RenderState& renderState, const Sailor::ShaderSetPtr& shader) override;
		RHIMaterialPtr CreateMaterial(const RHIVertexDescriptionPtr& vertexDescription, EPrimitiveTopology topology,
			const RenderState& renderState, const Sailor::ShaderSetPtr& shader, const RHIShaderBindingSetPtr& shaderBindings) override;
		bool SubmitCommandList(RHICommandListPtr commandList, RHIFencePtr fence, RHISemaphorePtr signalSemaphore,
			RHISemaphorePtr waitSemaphore) override;

		RHIShaderBindingSetPtr CreateShaderBindings() override;
		RHIShaderBindingSetPtr CloneMaterialShaderBindings(const RHIShaderBindingSetPtr& source) override;
		RHIShaderBindingPtr AddBufferToShaderBindings(RHIShaderBindingSetPtr& pShaderBindings, RHIBufferPtr buffer, StringHash name,
			uint32_t shaderBinding) override;
		RHIShaderBindingPtr AddSsboToShaderBindings(RHIShaderBindingSetPtr& pShaderBindings, StringHash name, size_t elementSize,
			size_t numElements, uint32_t shaderBinding, bool bBindSsboWithOffset) override;
		RHIShaderBindingPtr AddBufferToShaderBindings(RHIShaderBindingSetPtr& pShaderBindings, StringHash name, size_t size,
			uint32_t shaderBinding, EShaderBindingType bufferType) override;
		RHIShaderBindingPtr AddSamplerToShaderBindings(RHIShaderBindingSetPtr& pShaderBindings, StringHash name, RHITexturePtr texture,
			uint32_t shaderBinding, bool bVariableDescriptorCount, uint32_t variableDescriptorUpperBound) override;
		RHIShaderBindingPtr AddSamplerToShaderBindings(RHIShaderBindingSetPtr& pShaderBindings, StringHash name,
			const TVector<RHITexturePtr>& array, uint32_t shaderBinding, bool bVariableDescriptorCount,
			uint32_t variableDescriptorUpperBound) override;
		RHIShaderBindingPtr AddStorageImageToShaderBindings(RHIShaderBindingSetPtr& pShaderBindings, StringHash name,
			RHITexturePtr texture, uint32_t shaderBinding) override;
		RHIShaderBindingPtr AddStorageImageToShaderBindings(RHIShaderBindingSetPtr& pShaderBindings, StringHash name,
			const TVector<RHITexturePtr>& array, uint32_t shaderBinding) override;
		RHIShaderBindingPtr AddShaderBinding(RHIShaderBindingSetPtr& pShaderBindings, const RHIShaderBindingPtr& binding,
			StringHash name, uint32_t shaderBinding) override;
		bool FillShadersLayout(RHIShaderBindingSetPtr& pShaderBindings, const TVector<RHIShaderPtr>& shaders, uint32_t setNum) override;
		bool UpdateShaderBinding(RHIShaderBindingSetPtr bindings, StringHash binding, RHITexturePtr value, uint32_t index) override;

		bool UpdateShaderBinding_Immediate(RHIShaderBindingSetPtr bindings, StringHash binding, const void* value, size_t size) override;
		RHIBufferPtr CreateBuffer_Immediate(const void* pData, size_t size, EBufferUsageFlags usage) override;
		bool CopyBuffer_Immediate(RHIBufferPtr src, RHIBufferPtr dst, size_t size, size_t srcOffset, size_t dstOffset) override;
		RHITexturePtr CreateImage_Immediate(const void* pData, size_t size, glm::ivec3 extent, uint32_t mipLevels, ETextureType type,
			ETextureFormat format, ETextureFiltration filtration, ETextureClamping clamping, ETextureUsageFlags usage) override;
		// Browser resources have no shareable OS handles.
		void* ExportImage(RHITexturePtr image) override { return nullptr; }
		RHITexturePtr ImportImage(void* handle, glm::ivec3 extent, ETextureFormat format, ETextureUsageFlags usage,
			EImageLayout layout) override { return {}; }
		void CollectGarbage_RenderThread() override;
		RHITexturePtr GetOrAddMsaaFramebufferRenderTarget(EFormat textureFormat, glm::ivec2 extent, uint32_t attachmentIndex) override;

		bool FitsViewport(RHICommandListPtr cmd, float x, float y, float width, float height, glm::vec2 scissorOffset,
			glm::vec2 scissorExtent, float minDepth, float maxDepth) override;
		bool FitsDefaultViewport(RHICommandListPtr cmd) override;
		void BeginDebugRegion(RHICommandListPtr cmdList, const std::string& title, const glm::vec4& color) override;
		void BeginDebugRegion(RHICommandListPtr cmdList, StringHash title, const glm::vec4& color) override;
		void EndDebugRegion(RHICommandListPtr cmdList) override;
		uint32_t BeginGpuTimestamp(RHICommandListPtr cmdList, StringHash name) override { return InvalidGpuTimestampQuery; }
		void EndGpuTimestamp(RHICommandListPtr cmdList, uint32_t query) override {  }

		bool RenderSecondaryCommandBuffers(RHICommandListPtr cmd, TVector<RHICommandListPtr> secondaryCmds,
			const TVector<RHITexturePtr>& colorAttachments, RHITexturePtr depthStencilAttachment, glm::ivec4 renderArea,
			glm::ivec2 offset, bool bClearRenderTargets, glm::vec4 clearColor, float clearDepth, bool bSupportMultisampling,
			bool bStoreDepth) override;
		bool RenderSecondaryCommandBuffers(RHICommandListPtr cmd, TVector<RHICommandListPtr> secondaryCmds,
			const TVector<RHISurfacePtr>& colorAttachments, RHITexturePtr depthStencilAttachment, glm::ivec4 renderArea,
			glm::ivec2 offset, bool bClearRenderTargets, glm::vec4 clearColor, float clearDepth, bool bStoreDepth) override;
		bool BeginRenderPass(RHICommandListPtr cmd, const TVector<RHITexturePtr>& colorAttachments,
			RHITexturePtr depthStencilAttachment, glm::ivec4 renderArea, glm::ivec2 offset, bool bClearRenderTargets,
			glm::vec4 clearColor, float clearDepth, bool bSupportMultisampling, bool bStoreDepth) override;
		bool BeginRenderPass(RHICommandListPtr cmd, const TVector<RHISurfacePtr>& colorAttachments,
			RHITexturePtr depthStencilAttachment, glm::ivec4 renderArea, glm::ivec2 offset, bool bClearRenderTargets,
			glm::vec4 clearColor, float clearDepth, bool bStoreDepth) override;
		bool BeginRenderPass(RHICommandListPtr cmd, const TVector<RHITexturePtr>& colorAttachments,
			const TVector<RHITexturePtr>& colorAttachmentResolves, RHITexturePtr depthStencilAttachment,
			RHITexturePtr depthStencilResolve, glm::ivec4 renderArea, glm::ivec2 offset, bool bClearRenderTargets, glm::vec4 clearColor,
			float clearDepth, bool bSupportMultisampling, bool bStoreDepth) override;
		void EndRenderPass(RHICommandListPtr cmd) override;

		// WebGPU validates usage scopes and inserts transitions between passes.
		void RestoreImageBarriers(RHICommandListPtr cmd) override {  }
		void MemoryBarrier(RHICommandListPtr cmd, EAccessFlags srcBit, EAccessFlags dstBit) override {  }
		void ImageMemoryBarrier(RHICommandListPtr cmd, RHITexturePtr image, EImageLayout newLayout) override {  }
		void ImageMemoryBarrierForComputeSampling(RHICommandListPtr cmd, RHITexturePtr image) override {  }
		void ImageMemoryBarrier(RHICommandListPtr cmd, RHITexturePtr image, EFormat format, EImageLayout layout,
			bool bAllowToWriteFromComputeShader) override {  }
		void ImageMemoryBarrier(RHICommandListPtr cmd, RHITexturePtr image, EFormat format, EImageLayout oldLayout,
			EImageLayout newLayout) override {  }

		bool BlitImage(RHICommandListPtr cmd, RHITexturePtr src, RHITexturePtr dst, glm::ivec4 srcRegionRect, glm::ivec4 dstRegionRect,
			ETextureFiltration filtration) override;
		void ClearImage(RHICommandListPtr cmd, RHITexturePtr dst, const glm::vec4& clearColor) override;
		void ClearDepthStencil(RHICommandListPtr cmd, RHITexturePtr dst, float depth, uint32_t stencil) override;
		void ClearAttachments(RHICommandListPtr cmd, glm::ivec4 renderArea, const glm::vec4& clearColor, float clearDepth) override;
		void BeginSecondaryCommandList(RHICommandListPtr cmd, bool bOneTimeSubmit, bool bSupportMultisampling, EFormat colorAttachment) override;
		void BeginCommandList(RHICommandListPtr cmd, bool bOneTimeSubmit) override;
		void EndCommandList(RHICommandListPtr cmd) override;

		void UpdateShaderBindingVariable(RHICommandListPtr cmd, RHIShaderBindingPtr binding, StringHash variable, const void* value,
			size_t size) override;
		void UpdateShaderBinding(RHICommandListPtr cmd, RHIShaderBindingPtr binding, const void* data, size_t size,
			size_t variableOffset) override;
		void UpdateBuffer(RHICommandListPtr cmd, RHIBufferPtr buffer, const void* data, size_t size, size_t offset) override;
		void SetMaterialParameter(RHICommandListPtr cmd, RHIShaderBindingSetPtr bindings, StringHash binding, StringHash variable,
			const void* value, size_t size) override;
		void ExecuteSecondaryCommandList(RHICommandListPtr cmd, RHICommandListPtr cmdSecondary) override;

		void BindMaterial(RHICommandListPtr cmd, RHIMaterialPtr material) override;
		void Dispatch(RHICommandListPtr cmd, RHIShaderPtr computeShader, uint32_t groupSizeX, uint32_t groupSizeY, uint32_t groupSizeZ,
			const TVector<RHIShaderBindingSetPtr>& bindings, const void* pPushConstantsData, uint32_t sizePushConstantsData) override;
		void BindVertexBuffer(RHICommandListPtr cmd, RHIBufferPtr vertexBuffer, uint32_t offset) override;
		void BindIndexBuffer(RHICommandListPtr cmd, RHIBufferPtr indexBuffer, uint32_t offset, bool bUint16InsteadOfUint32) override;
		void SetViewport(RHICommandListPtr cmd, float x, float y, float width, float height, glm::vec2 scissorOffset,
			glm::vec2 scissorExtent, float minDepth, float maxDepth) override;
		void SetDefaultViewport(RHICommandListPtr cmd) override;
		bool BindShaderBindings(RHICommandListPtr cmd, RHIMaterialPtr material, const TVector<RHIShaderBindingSetPtr>& bindings) override;
		void DrawIndexed(RHICommandListPtr cmd, uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, uint32_t vertexOffset,
			uint32_t firstInstance) override;
		void DrawIndexedIndirect(RHICommandListPtr cmd, RHIBufferPtr buffer, size_t offset, uint32_t drawCount, uint32_t stride) override;
		void PushConstants(RHICommandListPtr cmd, RHIMaterialPtr material, size_t size, const void* ptr) override;
		void GenerateMipMaps(RHICommandListPtr cmd, RHITexturePtr target) override;
		bool ConvertEquirect2Cubemap(RHICommandListPtr cmd, RHITexturePtr equirect, RHICubemapPtr cubemap) override;
		void CopyBufferToImage(RHICommandListPtr cmd, RHIBufferPtr src, RHITexturePtr dst) override;
		void CopyImageToBuffer(RHICommandListPtr cmd, RHITexturePtr src, RHIBufferPtr dst) override;

	private:
		void DrawTransfer(const RHICommandListPtr& cmd, StringHash operation, const RHITexturePtr& source = {});
		void ResolveDepth(const RHICommandListPtr& cmd, RHITexturePtr source, RHITexturePtr resolve);
		TMap<StringHash, RHIMaterialPtr> m_transfers;
		RHIShaderPtr m_equirect;
		wgpu::Device m_device;
		void SignalAfterSubmit(const RHIFencePtr& fence);
		static constexpr uint32_t FlightCount = 2;
		RHIFencePtr m_flights[FlightCount];
		uint32_t m_nextFlight = 0;
		wgpu::Queue m_queue;
		wgpu::Surface m_surface;
		wgpu::TextureFormat m_displayFormat{};
		glm::ivec2 m_extent{};
		bool m_bIndirectFirstInstance = false;
		EMsaaSamples m_samples = EMsaaSamples::Samples_1;
		RHIRenderTargetPtr m_backBuffer;
		RHIRenderTargetPtr m_depth;
		uint32_t m_submissions = 0;
		uint64_t m_presented = 0;
		TMap<size_t, RHITexturePtr> m_msaa;
		TUniquePtr<PipelineCache> m_pipelines;
	};
}
