#pragma once
#include "Containers/Map.h"
#include "Containers/ConcurrentMap.h"
#include "VulkanApi.h"
#include "VulkanDescriptors.h"
#include "VulkanSamplers.h"
#include "Memory/RefPtr.hpp"
#include "Memory/UniquePtr.hpp"
#include "RHI/Types.h"
#include "VulkanMemory.h"
#include "VulkanBufferMemory.h"
#include "VulkanPipileneStates.h"
#include "Tasks/Tasks.h"

using namespace Sailor;

namespace Sailor
{
	class FrameState;
}

namespace Sailor::Platform
{
	class Window;
}

using namespace Sailor::Memory;

namespace Sailor::GraphicsDriver::Vulkan
{
	using VulkanDeviceMemoryAllocator = TBlockAllocator<Sailor::Memory::GlobalVulkanMemoryAllocator, VulkanMemoryPtr>;

	enum class EVulkanMemoryClass
	{
		Linear,
		OptimalImage
	};

	// Thread independent resources
	struct ThreadContext
	{
		VulkanCommandPoolPtr m_commandPool;
		VulkanCommandPoolPtr m_transferCommandPool;
		VulkanCommandPoolPtr m_computeCommandPool;
		VulkanDescriptorPoolPtr m_descriptorPool;
		TSharedPtr<VulkanBufferAllocator> m_stagingBufferAllocator;
	};

	class VulkanDevice final : public RHI::RHIResource
	{

	public:

		SAILOR_API operator VkDevice() const { return m_device; }

		SAILOR_API VulkanDevice(Platform::Window* pViewport, RHI::EMsaaSamples requestMsaa);
		SAILOR_API virtual ~VulkanDevice();

		SAILOR_API bool BeginConditionalDestroy();
		SAILOR_API void Shutdown();

		SAILOR_API VkPhysicalDevice GetPhysicalDevice() const { return m_physicalDevice; }
		SAILOR_API VulkanSurfacePtr GetSurface() const;
		SAILOR_API VulkanRenderPassPtr GetRenderPass() { return m_renderPass; }
		SAILOR_API const VulkanQueueFamilyIndices& GetQueueFamilies() const { return m_queueFamilies; }
		SAILOR_API const TUniquePtr<VulkanSamplerCache>& GetSamplers() const { return m_samplers; }
		SAILOR_API TUniquePtr<VulkanPipelineStateBuilder>& GetPipelineBuilder() { return m_pipelineBuilder; }

		SAILOR_API VkResult WaitIdle();
		SAILOR_API void WaitIdlePresentQueue();

		SAILOR_API bool BeginRenderSubmission(uint32_t& outFlightSlot, bool& outHasSwapchainImage,
			bool bDeferPresentation = false);
		SAILOR_API bool AcquireNextImage();
		SAILOR_API uint32_t GetMaxFramesInFlight() const;
		VulkanFencePtr GetCurrentFrameFence() const { return m_syncFences[m_currentFrame]; }

		SAILOR_API VulkanImageViewPtr GetBackBuffer() const;
		SAILOR_API VulkanImageViewPtr GetDepthBuffer() const;

		SAILOR_API bool PresentFrame(const FrameState& state, const TVector<VulkanCommandBufferPtr>& primaryCommandBuffers, const TVector<VulkanSemaphorePtr>& waitSemaphores);
		SAILOR_API bool WasLastFrameSubmitSuccessful() const { return m_bLastFrameSubmitSuccessful; }
		bool WasLastFramePresented() const { return m_bLastFramePresented; }
		uint64_t GetPresentedFrameCount() const { return m_presentedFrameCount.load(); }
		SAILOR_API bool SubmitFrameWithoutPresent(const TVector<VulkanCommandBufferPtr>& primaryCommandBuffers, const TVector<VulkanSemaphorePtr>& waitSemaphores);

		SAILOR_API bool IsSwapChainOutdated() const { return m_bIsSwapChainOutdated; }
		SAILOR_API VulkanCommandBufferPtr CreateCommandBuffer(RHI::ECommandListQueue queue = RHI::ECommandListQueue::Graphics);

		SAILOR_API bool SubmitCommandBuffer(VulkanCommandBufferPtr commandBuffer,
			VulkanFencePtr fence = nullptr,
			TVector<VulkanSemaphorePtr> signalSemaphores = {},
			TVector<VulkanSemaphorePtr> waitSemaphores = {},
			const void* submitNext = nullptr);

		SAILOR_API bool ShouldFixLostDevice(const Platform::Window* pViewport);
		SAILOR_API bool FixLostDevice(Platform::Window* pViewport);

		SAILOR_API bool IsMultiDrawIndirectSupported() const { return m_bSupportsMultiDrawIndirect; };
		SAILOR_API bool IsDescriptorUpdateAfterBindSupported() const { return m_bSupportsDescriptorUpdateAfterBind; }
		SAILOR_API bool IsHostQueryResetSupported() const { return m_bSupportsHostQueryReset; }
		bool SupportsAstcLdr() const { return m_bSupportsAstcLdr; }
		SAILOR_API bool IsSamplerFilterMinmaxSupported() const { return m_bSupportsSamplerFilterMinmax; }
		SAILOR_API bool IsMetalObjectsSupported() const { return m_bSupportsMetalObjects; }
		SAILOR_API float GetMaxAllowedAnisotropy() const { return m_physicalDeviceProperties.limits.maxSamplerAnisotropy; };
		SAILOR_API VkSampleCountFlagBits GetMaxAllowedMsaaSamples() const { return m_maxAllowedMsaaSamples; };
		SAILOR_API VkSampleCountFlagBits GetCurrentMsaaSamples() const { return m_currentMsaaSamples; };
		SAILOR_API static VkSampleCountFlagBits SelectMsaaSamples(VkSampleCountFlags supported, VkSampleCountFlagBits requested);
		SAILOR_API const VkPhysicalDeviceDepthStencilResolveProperties& GetDepthStencilResolveProperties() const { return m_depthStencilResolveProperties; }
		SAILOR_API const VkMemoryRequirements& GetMemoryRequirements_StagingBuffer() const { return m_memoryRequirements_StagingBuffer; }
		SAILOR_API const VkDeviceSize& GetMinUboOffsetAlignment() const { return m_physicalDeviceProperties.limits.minUniformBufferOffsetAlignment; }
		SAILOR_API const VkDeviceSize& GetMinSsboOffsetAlignment() const { return m_physicalDeviceProperties.limits.minStorageBufferOffsetAlignment; }
		SAILOR_API uint32_t GetMaxPushConstantsSize() const { return m_physicalDeviceProperties.limits.maxPushConstantsSize; }
		SAILOR_API const VkDeviceSize& GetBufferImageGranuality() const { return m_physicalDeviceProperties.limits.bufferImageGranularity; }

		template<typename TData>
		VkDeviceSize GetUboOffsetAlignment() const
		{
			return GetUboOffsetAlignment(sizeof(TData));
		}

		VkDeviceSize GetUboOffsetAlignment(size_t size) const
		{
			VkDeviceSize dynamicAlignment = size;
			const VkDeviceSize& uboOffsetAlignment = GetMinUboOffsetAlignment();
			if (uboOffsetAlignment > 0)
			{
				dynamicAlignment = (dynamicAlignment + uboOffsetAlignment - 1) & ~(uboOffsetAlignment - 1);
			}

			return dynamicAlignment;
		}

		VkDeviceSize GetSsboOffsetAlignment(size_t size) const
		{
			VkDeviceSize dynamicAlignment = size;
			const VkDeviceSize& ssbboOffsetAlignment = GetMinSsboOffsetAlignment();
			if (ssbboOffsetAlignment > 0)
			{
				dynamicAlignment = (dynamicAlignment + ssbboOffsetAlignment - 1) & ~(ssbboOffsetAlignment - 1);
			}

			return dynamicAlignment;
		}

		SAILOR_API VkFormat GetColorFormat() const;
		SAILOR_API VkFormat GetDepthFormat() const;
		SAILOR_API bool IsMipsSupported(VkFormat format) const;

		SAILOR_API ThreadContext& GetCurrentThreadContext();
		SAILOR_API ThreadContext& GetOrAddThreadContext(DWORD threadId);
		SAILOR_API VulkanDeviceMemoryAllocator& GetMemoryAllocator(VkMemoryPropertyFlags properties,
			VkMemoryRequirements requirements, EVulkanMemoryClass memoryClass);
		SAILOR_API TSharedPtr<VulkanBufferAllocator> GetStagingBufferAllocator() { return GetCurrentThreadContext().m_stagingBufferAllocator; }
		SAILOR_API VulkanStateViewportPtr GetCurrentFrameViewport() const { return m_pCurrentFrameViewport; }
		SAILOR_API const auto& GetMemoryAllocators() const { return m_memoryAllocators; }

		SAILOR_API void GetOccupiedVideoMemory(VkMemoryHeapFlags memFlags, size_t& outHeapBudget, size_t& outHeapUsage);

		// Device specific extensions
		SAILOR_API void vkCmdBeginRenderingKHR(VkCommandBuffer commandBuffer, const VkRenderingInfo* pRenderingInfo);
		SAILOR_API void vkCmdEndRenderingKHR(VkCommandBuffer commandBuffer);

		SAILOR_API VulkanSwapchainPtr GetSwapchain() { return m_swapchain; }

		SAILOR_API uint32_t GetNumSubmittedCommandBufers() const { return m_numSubmittedCommandBuffers; }
		bool IsDeviceLost() const { return m_bIsDeviceLost.load(); }

		SAILOR_API VulkanQueuePtr GetGraphicsQueue() { return m_graphicsQueue; }

		// Debug specific extensions
		SAILOR_API void vkCmdDebugMarkerBegin(VulkanCommandBufferPtr cmdBuffer, const VkDebugMarkerMarkerInfoEXT* markerInfo);
		SAILOR_API void vkCmdDebugMarkerEnd(VulkanCommandBufferPtr cmdBuffer);
		SAILOR_API void SetDebugName(VkObjectType type, uint64_t objectHandle, const std::string& name);
		void SetDebugName(VkObjectType type, uint64_t objectHandle, StringHash name)
		{
#ifndef _SHIPPING
			SetDebugName(type, objectHandle, name.ToString());
#endif
		}

	protected:

		SAILOR_API TUniquePtr<ThreadContext> CreateThreadContext();

		SAILOR_API bool CreateLogicalDevice(VkPhysicalDevice physicalDevice);
		SAILOR_API void CreateSurface(const Platform::Window* pViewport);
		SAILOR_API bool CreateSwapchain(Platform::Window* pViewport);
		SAILOR_API bool RecreateSwapchain(Platform::Window* pViewport);
		SAILOR_API VulkanStateViewportPtr CreateSwapchainViewport() const;
		SAILOR_API void CreateDefaultRenderPass();
		SAILOR_API void CreateFrameDependencies();
		SAILOR_API void CreateFrameSyncSemaphores();
		SAILOR_API void CleanupSwapChain();
		void PrepareFrameCommands(const TVector<VulkanCommandBufferPtr>& primaryCommandBuffers,
			bool hasSwapchainImage, TVector<VkCommandBuffer>& outCommands);
		bool SubmitFrame(const VkSubmitInfo& submitInfo);
		bool ConsumeAcquiredImage();
		void DrainPresentationTasks();
		bool PresentScene(uint32_t output);
		bool QueuePresent(uint32_t image);
		bool CreateSceneOutputs();
		bool SubmitScene(const TVector<VulkanCommandBufferPtr>& commands,
			const TVector<VulkanSemaphorePtr>& waits, VulkanSemaphorePtr ready = {});

		VkPhysicalDeviceProperties m_physicalDeviceProperties{};
		VkPhysicalDeviceDepthStencilResolveProperties m_depthStencilResolveProperties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES };

		VkSampleCountFlagBits m_maxAllowedMsaaSamples = VK_SAMPLE_COUNT_1_BIT;
		VkSampleCountFlagBits m_currentMsaaSamples = VK_SAMPLE_COUNT_1_BIT;
		bool m_bSupportsMultiDrawIndirect = false;
		bool m_bSupportsAstcLdr = false;
		bool m_bSupportsDescriptorUpdateAfterBind = false;
		bool m_bSupportsHostQueryReset = false;
		bool m_bSupportsSamplerFilterMinmax = false;
		bool m_bSupportsMetalObjects = false;
		bool m_bSupportsPresentFences = false;

		VkMemoryRequirements m_memoryRequirements_StagingBuffer;

		// Internal command buffers
		VulkanCommandPoolPtr m_commandPool;
		TVector<TVector<RHI::RHIResourcePtr>> m_frameDeps;

		// Render Pass
		VulkanRenderPassPtr m_renderPass;

		// We have one global present queeueu
		VulkanQueuePtr m_presentQueue;
		VulkanQueuePtr m_presentationCopyQueue;
		VulkanQueuePtr m_graphicsQueue;
		VulkanQueuePtr m_computeQueue;
		VulkanQueuePtr m_transferQueue;

		VulkanSurfacePtr m_surface;

		VkPhysicalDevice m_physicalDevice = 0;
		VkDevice m_device = 0;
		PFN_vkGetFenceStatus m_getFenceStatus{};
		PFN_vkWaitForFences m_waitForFences{};
		VulkanQueueFamilyIndices m_queueFamilies;

		// Swapchain
		VulkanSwapchainPtr m_swapchain;
		VulkanSwapchainPtr m_oldSwapchain;

		// TODO: Use VK_NV_inherited_viewport_scissor extension if possible
		// TODO: Move current viewport settings to rendering pipeline
		VulkanStateViewportPtr m_pCurrentFrameViewport;

		// Frame sync
		const uint32_t m_maxFramesInFlight;
		TVector<VulkanSemaphorePtr> m_imageAvailableSemaphores;
		TVector<VulkanSemaphorePtr> m_renderFinishedSemaphores;
		TVector<VulkanFencePtr> m_syncFences;
		TVector<VulkanFencePtr> m_syncImages;
		TVector<VulkanFencePtr> m_presentFences;
		TVector<bool> m_swapchainImagesInitialized;
		TVector<VulkanImageViewPtr> m_sceneOutputs;
		// Present retains at most m_maxFramesInFlight outputs. Reserve the same
		// number for Render so it can keep submitting while presentation is blocked.
		TVector<Tasks::TaskPtr<bool>> m_presentationTasks;
		TVector<VulkanSemaphorePtr> m_sceneReadySemaphores;
		uint32_t m_currentSceneOutput = 0;
		VulkanCommandPoolPtr m_presentationCommandPool;
		VulkanCommandBufferPtr m_sceneOutputInitialization;
		VulkanFencePtr m_sceneOutputInitializationFence;
		TVector<VulkanCommandBufferPtr> m_presentationCommands;
		TVector<VulkanFencePtr> m_presentationCopyFences;
		bool m_bDeferredPresentation = false;
		bool m_bLastFramePresented = false;
		std::atomic<uint64_t> m_presentedFrameCount = 0;
		std::atomic<VkResult> m_presentationError = VK_SUCCESS;
		std::optional<uint32_t> m_acquiredImageFlight;
		size_t m_currentFrame = 0;
		uint32_t m_currentSwapchainImageIndex = 0;
		bool m_bDepthBufferInitialized = false;
		VkResult m_frameSubmissionError = VK_SUCCESS;

		std::atomic<bool> m_bIsSwapChainOutdated = true;
		std::atomic<bool> m_bIsSwapChainSuboptimal = false;

		TUniquePtr<VulkanSamplerCache> m_samplers;
		TUniquePtr<VulkanPipelineStateBuilder> m_pipelineBuilder;

		TConcurrentMap<DWORD, TUniquePtr<ThreadContext>> m_threadContext;

		struct MemoryAllocatorKey
		{
			VkMemoryPropertyFlags m_properties = 0;
			uint32_t m_memoryTypeBits = 0;
			EVulkanMemoryClass m_memoryClass = EVulkanMemoryClass::Linear;

			bool operator==(const MemoryAllocatorKey& rhs) const = default;

			size_t GetHash() const
			{
				size_t hash{};
				HashCombine(hash, m_properties, m_memoryTypeBits, static_cast<uint32_t>(m_memoryClass));
				return hash;
			}
		};

		// Linear resources and optimal images must not share device-memory blocks.
		TConcurrentMap<MemoryAllocatorKey, TUniquePtr<VulkanDeviceMemoryAllocator>, 16u, ERehashPolicy::Never> m_memoryAllocators;

		// Dynamic rendering extension
		PFN_vkCmdBeginRendering pVkCmdBeginRendering{};
		PFN_vkCmdEndRendering pVkCmdEndRendering{};

		PFN_vkSetDebugUtilsObjectNameEXT m_pSetDebugUtilsObjectNameEXT{};
		PFN_vkCmdDebugMarkerBeginEXT m_pCmdDebugMarkerBegin{};
		PFN_vkCmdDebugMarkerEndEXT m_pCmdDebugMarkerEnd{};
		PFN_vkCmdDebugMarkerInsertEXT m_pCmdDebugMarkerInsert{};

		TSet<string> supportedDeviceExtensions{};

		// Stats
		std::atomic<uint32_t> m_numSubmittedCommandBuffersAcc = 0;
		uint32_t m_numSubmittedCommandBuffers = 0;

		std::atomic<bool> m_bIsDeviceLost = false;
		bool m_bLastFrameSubmitSuccessful = false;
		friend class VulkanFence;
		friend class VulkanSubmissionTestAccess;
		friend class FrameGraphNodeTestAccess;
	};
}
