#pragma once
#include "VulkanApi.h"
#include "VulkanBufferMemory.h"
#include "Memory/RefPtr.hpp"
#include "RHI/Types.h"
#include "VulkanGraphicsDriver.h"
#include "Containers/Pair.h"
#include <span>

#ifdef MemoryBarrier
#undef MemoryBarrier
#endif

namespace Sailor::GraphicsDriver::Vulkan
{
	struct VulkanRenderPassClearValues
	{
		VkClearColorValue m_color = VulkanApi::DefaultClearColor.color;
		VkClearDepthStencilValue m_depthStencil = VulkanApi::DefaultClearDepthStencilValue;

		VulkanRenderPassClearValues() = default;
		VulkanRenderPassClearValues(const glm::vec4& color, float depth, uint32_t stencil = 0u) :
			m_color{ { color.x, color.y, color.z, color.w } },
			m_depthStencil{ depth, stencil }
		{}
	};

	class VulkanRenderingAttachments final
	{
	public:
		SAILOR_SHARED_API VulkanRenderingAttachments(
			const TVector<VulkanImageViewPtr>& colorAttachments,
			const TVector<VulkanImageViewPtr>& colorAttachmentResolves,
			const VulkanImageViewPtr& depthStencilAttachment,
			const VulkanImageViewPtr& depthStencilAttachmentResolve,
			bool bClearRenderTargets,
			const VulkanRenderPassClearValues& clearValues,
			bool bStoreDepth,
			const VkPhysicalDeviceDepthStencilResolveProperties& resolveProperties);

		// The returned pointers borrow this object's attachment storage until recording completes.
		SAILOR_SHARED_API VkRenderingInfo GetRenderingInfo(VkRect2D renderArea, VkRenderingFlags flags) const;

	private:
		TVector<VkRenderingAttachmentInfo> m_colors;
		VkRenderingAttachmentInfo m_depth{};
		VkRenderingAttachmentInfo m_stencil{};
	};

	// TODO: Implement the possibility to reuse command lists (read: NOT one_time_submit for secondary command buffers?)
	class VulkanCommandBuffer final : public RHI::RHIResource
	{

	public:

		SAILOR_API const VkCommandBuffer* GetHandle() const { return &m_commandBuffer; }
		SAILOR_API operator VkCommandBuffer() const { return m_commandBuffer; }

		SAILOR_API VulkanCommandPoolPtr GetCommandPool() const;

		SAILOR_API VulkanCommandBuffer(VulkanDevicePtr device, VulkanCommandPoolPtr commandPool, VkCommandBufferLevel level = VK_COMMAND_BUFFER_LEVEL_PRIMARY);

		SAILOR_API virtual ~VulkanCommandBuffer() override;

		SAILOR_API void BeginCommandList(VkCommandBufferUsageFlags flags = 0);
		SAILOR_API void BeginSecondaryCommandList(VulkanRenderPassPtr renderPass, uint32_t subpassIndex = 0, VkCommandBufferUsageFlags flags = 0);
		SAILOR_API void BeginSecondaryCommandList(const TVector<VkFormat>& colorAttachments, VkFormat depthStencilAttachment, VkCommandBufferUsageFlags flags = 0, VkRenderingFlags inheritanceFlags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT, bool bSupportMultisampling = true);

		SAILOR_API void EndCommandList();

		SAILOR_API void BeginRenderPassEx(const TVector<VulkanImageViewPtr>& colorAttachments,
			const TVector<VulkanImageViewPtr>& colorAttachmentResolves,
			VulkanImageViewPtr depthStencilAttachment,
			VulkanImageViewPtr depthStencilAttachmentResolve,
			VkRect2D renderArea,
			VkRenderingFlags renderingFlags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT_KHR,
			VkOffset2D offset = { 0,0 },
			bool bClearRenderTargets = true,
			const VulkanRenderPassClearValues& clearValues = {},
			bool bStoreDepth = true);

		SAILOR_API bool BeginRenderPassEx(const TVector<VulkanImageViewPtr>& colorAttachments,
			VulkanImageViewPtr depthStencilAttachment,
			VkRect2D renderArea,
			VkRenderingFlags renderingFlags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT_KHR,
			VkOffset2D offset = { 0,0 },
			bool bSupportMultisampling = true,
			bool bClearRenderTargets = true,
			const VulkanRenderPassClearValues& clearValues = {},
			bool bStoreDepth = true);
		SAILOR_API void EndRenderPassEx();

		SAILOR_API void BeginRenderPass(VulkanRenderPassPtr renderPass,
			VulkanFramebufferPtr frameBuffer,
			VkExtent2D extent,
			VkSubpassContents content = VK_SUBPASS_CONTENTS_INLINE,
			VkOffset2D offset = { 0,0 },
			VkClearValue clearColor = VulkanApi::DefaultClearColor);

		SAILOR_API void EndRenderPass();

		SAILOR_API void SetDepthBias(float depthBiasConstantFactor, float depthBiasClamp = 0.0f, float depthBiasSlopeFactor = 0.0f);

		SAILOR_API void BindVertexBuffers(const TVector<VulkanBufferMemoryPtr>& buffers, TVector<VkDeviceSize> offsets = { 0 }, uint32_t firstBinding = 0, uint32_t bindingCount = 1);
		SAILOR_API void BindIndexBuffer(VulkanBufferMemoryPtr indexBuffer);

		SAILOR_API void BindVertexBuffers(const TVector<VulkanBufferPtr>& buffers, const TVector<VkDeviceSize>& offsets = { 0 }, uint32_t firstBinding = 0, uint32_t bindingCount = 1);
		SAILOR_API void BindIndexBuffer(VulkanBufferPtr indexBuffer, uint32_t offset = 0, bool bUint16InsteadOfUint32 = false);
		SAILOR_API void BindDescriptorSet(VulkanPipelineLayoutPtr pipelineLayout, const TVector<VulkanDescriptorSetPtr>& descriptorSet, VkPipelineBindPoint bindPoint);
		SAILOR_API void BindDescriptorSet(VulkanPipelineLayoutPtr pipelineLayout, uint32_t binding, VulkanDescriptorSetPtr descriptorSet, VkPipelineBindPoint bindPoint);

		SAILOR_API void BindPipeline(VulkanGraphicsPipelinePtr pipeline);
		SAILOR_API void BindPipeline(VulkanComputePipelinePtr pipeline);
		SAILOR_API void Dispatch(uint32_t groupX, uint32_t groupY, uint32_t groupZ);

		SAILOR_API void DrawIndexedIndirect(VulkanBufferMemoryPtr buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride);
		SAILOR_API void DrawIndexed(uint32_t indexCount, uint32_t instanceCount = 1, uint32_t firstIndex = 0, uint32_t vertexOffset = 0, uint32_t firstInstance = 0);

		SAILOR_API void PushConstants(VulkanPipelineLayoutPtr pipelineLayout, size_t offset, size_t size, const void* ptr);
		SAILOR_API void Execute(VulkanCommandBufferPtr secondaryCommandBuffer);
		SAILOR_API void CopyBuffer(VulkanBufferMemoryPtr  src, VulkanBufferMemoryPtr dst, VkDeviceSize size, VkDeviceSize srcOffset = 0, VkDeviceSize dstOffset = 0);
		SAILOR_API void CopyBufferToImage(VulkanBufferMemoryPtr src, VulkanImagePtr image, uint32_t width, uint32_t height, uint32_t depth, VkDeviceSize srcOffset = 0, uint32_t layerCount = 1);
		void CopyBufferToImage(VulkanBufferMemoryPtr src, VulkanImagePtr image, std::span<const VkBufferImageCopy> regions);
		SAILOR_API void CopyImageToBuffer(VulkanBufferMemoryPtr dst, VulkanImagePtr image, uint32_t width, uint32_t height, uint32_t depth, uint32_t mipLevel = 0, uint32_t baseArrayLayer = 0, VkDeviceSize srcOffset = 0);

		SAILOR_API void SetViewport(VulkanStateViewportPtr viewport);
		SAILOR_API void SetScissor(VulkanStateViewportPtr viewport);

		SAILOR_API void MemoryBarrier(VkAccessFlags srcAccess, VkAccessFlags dstAccess);

		SAILOR_API void ImageMemoryBarrier(VulkanImageViewPtr image,
			VkFormat format,
			VkImageLayout oldLayout,
			VkImageLayout newLayout,
			VkAccessFlags srcAccess,
			VkAccessFlags dstAccess,
			VkPipelineStageFlags srcStage,
			VkPipelineStageFlags dstStage,
			uint32_t srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
			uint32_t dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED);

		SAILOR_API void ImageMemoryBarrier(VulkanImageViewPtr image, VkFormat format, VkImageLayout oldLayout, VkImageLayout newLayout);
		SAILOR_API void ImageMemoryBarrier(VulkanImagePtr image, VkFormat format, VkImageLayout oldLayout, VkImageLayout newLayout);
		SAILOR_API void ImageMemoryBarrier(VulkanImagePtr image, const VkImageSubresourceRange& range,
			RHI::EImageLayout oldLayout, RHI::EImageLayout newLayout, bool bComputeSampling = false);
		SAILOR_API void ImageMemoryBarrier(RHI::RHITexturePtr image, RHI::EImageLayout newLayout, bool bComputeSampling = false);
		SAILOR_API void RestoreImageBarriers();

		SAILOR_API void Blit(VulkanImagePtr srcImage, VkImageLayout srcImageLayout, VulkanImagePtr dstImage, VkImageLayout dstImageLayout,
			uint32_t regionCount, const VkImageBlit* pRegions, VkFilter filter);

		SAILOR_API void ClearImage(VulkanImageViewPtr dst, const glm::vec4& clearColor);
		SAILOR_API void ClearDepthStencil(VulkanImageViewPtr dst, float depth, uint32_t stencil);
		SAILOR_API void ClearAttachments(VkRect2D renderArea, const glm::vec4& clearColor, float clearDepth);

		SAILOR_API void GenerateMipMaps(VulkanImagePtr image);
		SAILOR_API void GenerateMipMaps(RHI::RHITexturePtr image);
		SAILOR_API void ClearDependencies();
		SAILOR_API void Reset();

		SAILOR_API void AddDependency(RHI::RHIResourcePtr resource);
		SAILOR_API void AddDependency(TManagedMemoryPtr<VulkanBufferMemoryPtr, VulkanBufferAllocator> allocation);
		SAILOR_API void AddDependency(TMemoryPtr<VulkanBufferMemoryPtr> ptr, TWeakPtr<VulkanBufferAllocator> allocator);

		SAILOR_API bool BlitImage(VulkanImageViewPtr src, VulkanImageViewPtr dst, VkRect2D srcRegion, VkRect2D dstRegion, VkFilter filtration = VkFilter::VK_FILTER_LINEAR);

		SAILOR_API VkCommandBufferLevel GetLevel() const { return m_level; }

		// Used to get that the command list should be re-recorded
		SAILOR_API bool FitsViewport(const VkViewport& viewport) const;
		SAILOR_API bool IsRecorded() const { return m_bIsRecorded; }

		SAILOR_API VkQueueFlags GetQueueFlags() const;
		SAILOR_API static VkAccessFlags GetAccessFlags(VkImageLayout layout, VkQueueFlags queueFlags);
		SAILOR_API static VkPipelineStageFlags GetPipelineStage(VkImageLayout layout, VkQueueFlags queueFlags);
		static VkPipelineStageFlags GetShaderPipelineStages(VkQueueFlags queueFlags)
		{
			return ((queueFlags & VK_QUEUE_GRAPHICS_BIT) ? VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT : 0u) |
				((queueFlags & VK_QUEUE_COMPUTE_BIT) ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : 0u);
		}

		SAILOR_API uint32_t GetGPUCost() const { return m_gpuCost; }
		SAILOR_API uint32_t GetNumRecordedCommands() const { return m_numRecordedCommands; }

		SAILOR_API const TVector<VkFormat>& GetCurrentColorAttachments() const { return m_currentAttachments; }
		SAILOR_API VkFormat GetCurrentDepthAttachment() const { return m_currentDepthAttachment; }
		SAILOR_API VkSampleCountFlagBits GetCurrentMsaaSamples() const { return m_currentMsaaSamples; }
		SAILOR_API const auto& GetImageBarriers() const { return m_imageBarriers; }

	protected:

		TVector<VkFormat> m_currentAttachments;
		VkFormat m_currentDepthAttachment = VkFormat::VK_FORMAT_UNDEFINED;
		VkSampleCountFlagBits m_currentMsaaSamples = VK_SAMPLE_COUNT_1_BIT;

		TSet<RHI::RHIResourcePtr> m_rhiDependecies;
		TSet<TManagedMemoryPtr<VulkanBufferMemoryPtr, VulkanBufferAllocator>> m_managedMemoryPtrs;
		TSet<TPair<TMemoryPtr<VulkanBufferMemoryPtr>, TWeakPtr<VulkanBufferAllocator>>> m_memoryPtrs;

		struct ImageLayoutState
		{
			RHI::RHITexturePtr m_texture;
			RHI::EImageLayout m_layout = RHI::EImageLayout::Undefined;
			// Allocate only when views split an otherwise uniform image layout.
			TVector<RHI::EImageLayout> m_subresourceLayouts;
		};
		TMap<VkImage, ImageLayoutState> m_imageBarriers;

		void TransitionImage(const RHI::RHITexturePtr& image, const VkImageSubresourceRange& range,
			RHI::EImageLayout newLayout, bool bComputeSampling = false);
		void ImageMemoryBarrier(VulkanImagePtr image, const VkImageSubresourceRange& range,
			VkImageLayout oldLayout, VkImageLayout newLayout, VkAccessFlags srcAccess, VkAccessFlags dstAccess,
			VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
			uint32_t srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, uint32_t dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED);

		VulkanDevicePtr m_device;
		VulkanCommandPoolPtr m_commandPool;
		VkCommandBuffer m_commandBuffer;
		VkCommandBufferLevel m_level;

		DWORD m_currentThreadId = 0;
		bool m_bIsMainThreadOwned = false;

		bool m_bIsRecorded = false;
		bool m_bGraphicsPipelineBound = false;

		// We're tracking only viewport due to scissor almost never changed
		bool m_bHasViewport = false;
		VkViewport m_cachedViewportSettings{};

		uint32_t m_numRecordedCommands = 0;
		uint32_t m_gpuCost = 0;
	};
}
