#include <algorithm>
#include <array>

#include "VulkanApi.h"
#include "VulkanCommandBuffer.h"
#include "VulkanCommandPool.h"
#include "VulkanBuffer.h"
#include "VulkanDevice.h"
#include "VulkanRenderPass.h"
#include "VulkanFramebuffer.h"
#include "VulkanBuffer.h"
#include "VulkanPipeline.h"
#include "VulkanImageView.h"
#include "VulkanPipileneStates.h"
#include "VulkanDescriptors.h"
#include "VulkanSwapchain.h"
#include "Tasks/Scheduler.h"
#include "VulkanImage.h"
#include "Containers/Pair.h"
#include "Memory/RefPtr.hpp"

#include "RHI/Renderer.h"
#include "RHI/GraphicsDriver.h"
#include "RHI/RenderTarget.h"

using namespace Sailor;
using namespace Sailor::GraphicsDriver::Vulkan;

VulkanCommandBuffer::VulkanCommandBuffer(VulkanDevicePtr device, VulkanCommandPoolPtr commandPool, VkCommandBufferLevel level) :
	m_device(device),
	m_commandPool(commandPool),
	m_level(level)
{
	VkCommandBufferAllocateInfo allocateInfo = {};
	allocateInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	allocateInfo.commandPool = *commandPool;
	allocateInfo.level = level;
	allocateInfo.commandBufferCount = 1;

	VK_CHECK(vkAllocateCommandBuffers(*m_device, &allocateInfo, &m_commandBuffer));

	m_currentThreadId = GetCurrentThreadId();
	if (auto* scheduler = App::GetSubmodule<Tasks::Scheduler>())
	{
		m_bIsMainThreadOwned = scheduler->IsMainThread();
	}
}

VulkanCommandBuffer::~VulkanCommandBuffer()
{
	auto pReleaseResource = Tasks::CreateTask("Release command buffer"_h,
		[
			duplicatedCommandBuffer = m_commandBuffer,
			duplicatedCommandPool = m_commandPool,
			duplicatedDevice = m_device
		]()
		{
			if (duplicatedCommandBuffer)
			{
				vkFreeCommandBuffers(*duplicatedDevice, *duplicatedCommandPool, 1, &duplicatedCommandBuffer);
			}
		}, m_bIsMainThreadOwned ? EThreadType::Main : EThreadType::Worker);

	auto* scheduler = App::GetSubmodule<Tasks::Scheduler>();
	const bool bIsOwnerThread = m_bIsMainThreadOwned ? scheduler && scheduler->IsMainThread() :
		m_currentThreadId == GetCurrentThreadId();
	if (!scheduler || bIsOwnerThread || (!m_bIsMainThreadOwned && !scheduler->HasThread(m_currentThreadId)))
	{
		pReleaseResource->Execute();
		m_device.Clear();
	}
	else if (m_bIsMainThreadOwned)
	{
		// Main can move from the bootstrap caller to the engine loop or shutdown caller.
		scheduler->Run(pReleaseResource);
	}
	else
	{
		scheduler->Run(pReleaseResource, m_currentThreadId);
	}
	ClearDependencies();
}

VulkanCommandPoolPtr VulkanCommandBuffer::GetCommandPool() const
{
	return m_commandPool;
}

void VulkanCommandBuffer::BeginCommandList(VkCommandBufferUsageFlags flags)
{
	VkCommandBufferBeginInfo beginInfo{};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	beginInfo.flags = flags;
	beginInfo.pInheritanceInfo = nullptr;

	VK_CHECK(vkBeginCommandBuffer(m_commandBuffer, &beginInfo));

	m_numRecordedCommands = 0;
	m_gpuCost = 0;
	m_bGraphicsPipelineBound = false;

	ClearDependencies();
}

void VulkanCommandBuffer::BeginSecondaryCommandList(const TVector<VkFormat>& colorAttachments, VkFormat depthStencilAttachment, VkCommandBufferUsageFlags flags, VkRenderingFlags inheritanceFlags, bool bSupportMultisampling)
{
	ClearDependencies();
	m_bGraphicsPipelineBound = false;

	//TODO: Pass inheritanceFlags
	const bool bHasStencil = depthStencilAttachment != VkFormat::VK_FORMAT_UNDEFINED && (VulkanApi::ComputeAspectFlagsForFormat(depthStencilAttachment) & VK_IMAGE_ASPECT_STENCIL_BIT);

	VkCommandBufferInheritanceRenderingInfoKHR attachments{};
	attachments.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO;
	attachments.colorAttachmentCount = (uint32_t)colorAttachments.Num();
	attachments.depthAttachmentFormat = depthStencilAttachment;
	attachments.stencilAttachmentFormat = bHasStencil ? depthStencilAttachment : VK_FORMAT_UNDEFINED;
	attachments.pColorAttachmentFormats = colorAttachments.GetData();

	// TODO: Should we always use MSAA?
	attachments.rasterizationSamples = bSupportMultisampling ? m_device->GetCurrentMsaaSamples() : VK_SAMPLE_COUNT_1_BIT;

	VkCommandBufferInheritanceInfo inheritanceInfo{};
	inheritanceInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
	inheritanceInfo.renderPass = nullptr;
	inheritanceInfo.subpass = 0;
	inheritanceInfo.pNext = &attachments;

	VkCommandBufferBeginInfo beginInfo{};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	beginInfo.flags = flags;
	beginInfo.pInheritanceInfo = &inheritanceInfo;

	m_currentAttachments = colorAttachments;
	m_currentDepthAttachment = depthStencilAttachment;
	m_currentMsaaSamples = attachments.rasterizationSamples;

	VK_CHECK(vkBeginCommandBuffer(m_commandBuffer, &beginInfo));
}

void VulkanCommandBuffer::BeginSecondaryCommandList(VulkanRenderPassPtr renderPass, uint32_t subpassIndex, VkCommandBufferUsageFlags flags)
{
	ClearDependencies();
	m_bGraphicsPipelineBound = false;

	// We can omit framebuffer for now
	VkCommandBufferInheritanceInfo inheritanceInfo{};
	inheritanceInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
	inheritanceInfo.renderPass = *renderPass;
	inheritanceInfo.subpass = subpassIndex;
	m_currentMsaaSamples = renderPass->GetMaxMSSamples();

	VkCommandBufferBeginInfo beginInfo{};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	beginInfo.flags = flags;
	beginInfo.pInheritanceInfo = &inheritanceInfo;

	VK_CHECK(vkBeginCommandBuffer(m_commandBuffer, &beginInfo));

	m_rhiDependecies.Insert(renderPass);
}

void VulkanCommandBuffer::CopyBuffer(VulkanBufferMemoryPtr src, VulkanBufferMemoryPtr dst, VkDeviceSize size, VkDeviceSize srcOffset, VkDeviceSize dstOffset)
{
	VkBufferCopy copyRegion{};
	copyRegion.srcOffset = srcOffset + src.m_offset; // Optional
	copyRegion.dstOffset = dstOffset + dst.m_offset; // Optional
	copyRegion.size = size;

	vkCmdCopyBuffer(m_commandBuffer, *src.m_buffer, *dst.m_buffer, 1, &copyRegion);

	m_rhiDependecies.Insert(src.m_buffer);
	m_rhiDependecies.Insert(dst.m_buffer);

	m_numRecordedCommands++;
	m_gpuCost += 3;
}

void VulkanCommandBuffer::CopyBufferToImage(VulkanBufferMemoryPtr src, VulkanImagePtr image, uint32_t width, uint32_t height, uint32_t depth,
	VkDeviceSize srcOffset, uint32_t layerCount)
{
	VkBufferImageCopy region{};
	region.bufferOffset = srcOffset + src.m_offset;
	region.bufferRowLength = 0;
	region.bufferImageHeight = 0;

	region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	region.imageSubresource.mipLevel = 0;
	region.imageSubresource.baseArrayLayer = 0;
	region.imageSubresource.layerCount = layerCount;

	region.imageOffset = { 0, 0, 0 };
	region.imageExtent = {
		width,
		height,
		depth
	};

	CopyBufferToImage(src, image, { &region, 1 });
}

void VulkanCommandBuffer::CopyBufferToImage(VulkanBufferMemoryPtr src, VulkanImagePtr image,
	std::span<const VkBufferImageCopy> regions)
{
	vkCmdCopyBufferToImage(
		m_commandBuffer,
		*src.m_buffer,
		*image,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		static_cast<uint32_t>(regions.size()),
		regions.data()
	);

	m_rhiDependecies.Insert(src.m_buffer);
	m_rhiDependecies.Insert(image);

	m_numRecordedCommands++;
	m_gpuCost += 10;
}

void VulkanCommandBuffer::CopyImageToBuffer(VulkanBufferMemoryPtr dst, VulkanImagePtr image, uint32_t width, uint32_t height, uint32_t depth,
	uint32_t mipLevel, uint32_t baseArrayLayer, VkDeviceSize dstOffset)
{
	VkBufferImageCopy region{};
	region.bufferOffset = dstOffset + dst.m_offset;
	region.bufferRowLength = 0;
	region.bufferImageHeight = 0;

	region.imageSubresource.aspectMask = VulkanApi::ComputeAspectFlagsForFormat(image->m_format);
	region.imageSubresource.mipLevel = mipLevel;
	region.imageSubresource.baseArrayLayer = baseArrayLayer;
	region.imageSubresource.layerCount = 1;

	region.imageOffset = { 0, 0, 0 };
	region.imageExtent = {
		width,
		height,
		depth
	};

	vkCmdCopyImageToBuffer(
		m_commandBuffer,
		*image,
		VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		*dst.m_buffer,
		1,
		&region
	);

	m_rhiDependecies.Insert(dst.m_buffer);
	m_rhiDependecies.Insert(image);

	m_numRecordedCommands++;
	m_gpuCost += 10;
}

void VulkanCommandBuffer::EndCommandList()
{
	m_bIsRecorded = true;
	VK_CHECK(vkEndCommandBuffer(m_commandBuffer));
}

VulkanRenderingAttachments::VulkanRenderingAttachments(const TVector<VulkanImageViewPtr>& colorAttachments,
	const TVector<VulkanImageViewPtr>& colorAttachmentResolves,
	const VulkanImageViewPtr& depthStencilAttachment,
	const VulkanImageViewPtr& depthStencilAttachmentResolve,
	bool bClearRenderTargets,
	const VulkanRenderPassClearValues& clearValues,
	bool bStoreDepth,
	const VkPhysicalDeviceDepthStencilResolveProperties& resolveProperties)
{
	check(colorAttachmentResolves.IsEmpty() || colorAttachmentResolves.Num() == colorAttachments.Num());
	const bool bHasStencil = depthStencilAttachment && (VulkanApi::ComputeAspectFlagsForFormat(depthStencilAttachment->m_format) & VK_IMAGE_ASPECT_STENCIL_BIT);

	m_depth =
	{
		.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
		.imageView = depthStencilAttachment ? *depthStencilAttachment : VK_NULL_HANDLE,
		.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
		.loadOp = bClearRenderTargets ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
		.storeOp = bStoreDepth ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
	};
	m_depth.clearValue.depthStencil = clearValues.m_depthStencil;

	m_stencil =
	{
		.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
		.imageView = bHasStencil ? *depthStencilAttachment : VK_NULL_HANDLE,
		.imageLayout = bHasStencil ? VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
		.loadOp = bClearRenderTargets ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
		.storeOp = VK_ATTACHMENT_STORE_OP_STORE,
	};
	m_stencil.clearValue.depthStencil = clearValues.m_depthStencil;

	VkRenderingAttachmentInfoKHR colorAttachmentInfo
	{
		.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO_KHR,
		.imageLayout = VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL,
		.loadOp = bClearRenderTargets ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
		.storeOp = VK_ATTACHMENT_STORE_OP_STORE,
	};
	colorAttachmentInfo.clearValue.color = clearValues.m_color;

	m_colors.Resize(colorAttachments.Num());
	for (size_t i = 0u; i < colorAttachments.Num(); ++i)
	{
		auto& attachment = m_colors[i];
		attachment = colorAttachmentInfo;
		attachment.imageView = *colorAttachments[i];
		if (i < colorAttachmentResolves.Num() && colorAttachmentResolves[i])
		{
			attachment.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
			attachment.resolveImageView = *colorAttachmentResolves[i];
			attachment.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		}
	}

	if (depthStencilAttachmentResolve)
	{
		// Reverse-Z needs the farthest sample. Coupled stencil resolves must use
		// the same supported mode; SAMPLE_ZERO is the guaranteed native fallback.
		const bool bCoupledStencil = bHasStencil && !resolveProperties.independentResolveNone;
		const bool bSupportsMin = (resolveProperties.supportedDepthResolveModes & VK_RESOLVE_MODE_MIN_BIT) &&
			(!bCoupledStencil || (resolveProperties.supportedStencilResolveModes & VK_RESOLVE_MODE_MIN_BIT));
		m_depth.resolveMode = bSupportsMin ? VK_RESOLVE_MODE_MIN_BIT : VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
		m_depth.resolveImageView = *depthStencilAttachmentResolve;
		m_depth.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;

		if (bCoupledStencil)
		{
			m_stencil.resolveMode = m_depth.resolveMode;
			m_stencil.resolveImageView = *depthStencilAttachmentResolve;
			m_stencil.resolveImageLayout = VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL;
		}
	}
}

VkRenderingInfo VulkanRenderingAttachments::GetRenderingInfo(VkRect2D renderArea, VkRenderingFlags flags) const
{
	return
	{
		.sType = VK_STRUCTURE_TYPE_RENDERING_INFO_KHR,
		.pNext = VK_NULL_HANDLE,
		.flags = flags,
		.renderArea = renderArea,
		.layerCount = 1,
		.colorAttachmentCount = (uint32_t)m_colors.Num(),
		.pColorAttachments = m_colors.GetData(),
		.pDepthAttachment = &m_depth,
		.pStencilAttachment = m_stencil.imageView != VK_NULL_HANDLE ? &m_stencil : nullptr,
	};
}

void VulkanCommandBuffer::BeginRenderPassEx(const TVector<VulkanImageViewPtr>& colorAttachments,
	const TVector<VulkanImageViewPtr>& colorAttachmentResolves,
	VulkanImageViewPtr depthStencilAttachment,
	VulkanImageViewPtr depthStencilAttachmentResolve,
	VkRect2D renderArea,
	VkRenderingFlags renderingFlags,
	VkOffset2D offset,
	bool bClearRenderTargets,
	const VulkanRenderPassClearValues& clearValues,
	bool bStoreDepth)
{
	const VulkanRenderingAttachments attachments(colorAttachments, colorAttachmentResolves,
		depthStencilAttachment, depthStencilAttachmentResolve, bClearRenderTargets, clearValues, bStoreDepth,
		m_device->GetDepthStencilResolveProperties());
	const VkRenderingInfo renderInfo = attachments.GetRenderingInfo(renderArea, renderingFlags);

	if (depthStencilAttachmentResolve)
	{
		m_rhiDependecies.Insert(depthStencilAttachmentResolve);
	}

	for (auto& attachment : colorAttachments)
	{
		m_rhiDependecies.Insert(attachment);
	}

	for (auto& attachment : colorAttachmentResolves)
	{
		if (attachment)
		{
			m_rhiDependecies.Insert(attachment);
		}
	}

	if (depthStencilAttachment)
	{
		m_rhiDependecies.Insert(depthStencilAttachment);
	}

	m_device->vkCmdBeginRenderingKHR(m_commandBuffer, &renderInfo);

	m_currentAttachments = colorAttachments.Select<VkFormat>([](const auto& lhs) { return lhs->m_format; });
	m_currentDepthAttachment = depthStencilAttachment ? depthStencilAttachment->m_format : VkFormat::VK_FORMAT_UNDEFINED;
	m_currentMsaaSamples = !colorAttachments.IsEmpty() ? colorAttachments[0]->GetImage()->m_samples :
		depthStencilAttachment ? depthStencilAttachment->GetImage()->m_samples : VK_SAMPLE_COUNT_1_BIT;
}

bool VulkanCommandBuffer::BeginRenderPassEx(const TVector<VulkanImageViewPtr>& colorAttachments,
	VulkanImageViewPtr depthStencilAttachment,
	VkRect2D renderArea,
	VkRenderingFlags renderingFlags,
	VkOffset2D offset,
	bool bSupportMultisampling,
	bool bClearRenderTargets,
	const VulkanRenderPassClearValues& clearValues,
	bool bStoreDepth)
{
	// MSAA enabled -> we use the temporary buffers to resolve
	if (bSupportMultisampling && (m_device->GetCurrentMsaaSamples() != VkSampleCountFlagBits::VK_SAMPLE_COUNT_1_BIT))
	{
		TVector<VulkanImageViewPtr> msaaColorTargets;
		VulkanImageViewPtr msaaDepthStencilTarget{};

		auto vulkanRenderer = App::GetSubmodule<RHI::Renderer>()->GetDriver().DynamicCast<VulkanGraphicsDriver>();

		if (depthStencilAttachment)
		{
			const auto depthExtents = glm::ivec2(depthStencilAttachment->GetImage()->m_extent.width, depthStencilAttachment->GetImage()->m_extent.height);
			auto target = vulkanRenderer->GetOrAddMsaaFramebufferRenderTarget((RHI::ETextureFormat)depthStencilAttachment->m_format, depthExtents);
			if (!target)
			{
				return false;
			}
			// The caller transitions its resolve image, not this internal MSAA target.
			ImageMemoryBarrier(target, target->GetDefaultLayout());
			msaaDepthStencilTarget = target->m_vulkan.m_imageView;
		}

		for (uint32_t i = 0u; i < colorAttachments.Num(); ++i)
		{
			const auto extents = glm::ivec2(colorAttachments[i]->GetImage()->m_extent.width, colorAttachments[i]->GetImage()->m_extent.height);
			auto target = vulkanRenderer->GetOrAddMsaaFramebufferRenderTarget((RHI::ETextureFormat)colorAttachments[i]->m_format, extents, i);
			if (!target)
			{
				return false;
			}
			ImageMemoryBarrier(target, target->GetDefaultLayout());
			msaaColorTargets.Add(target->m_vulkan.m_imageView);
		}

		BeginRenderPassEx(msaaColorTargets,
			colorAttachments,
			msaaDepthStencilTarget,
			depthStencilAttachment,
			renderArea,
			renderingFlags,
			offset,
			bClearRenderTargets,
			clearValues,
			bStoreDepth);
	}
	else
	{
		BeginRenderPassEx(colorAttachments,
			{},
			depthStencilAttachment,
			nullptr,
			renderArea,
			renderingFlags,
			offset,
			bClearRenderTargets,
			clearValues,
			bStoreDepth);
	}
	return true;
}

void VulkanCommandBuffer::EndRenderPassEx()
{
	m_device->vkCmdEndRenderingKHR(m_commandBuffer);
}

void VulkanCommandBuffer::BeginRenderPass(VulkanRenderPassPtr renderPass, VulkanFramebufferPtr frameBuffer, VkExtent2D extent, VkSubpassContents content, VkOffset2D offset, VkClearValue clearColor)
{
	m_rhiDependecies.Insert(renderPass);
	m_rhiDependecies.Insert(frameBuffer);
	m_currentMsaaSamples = renderPass->GetMaxMSSamples();

	VkRenderPassBeginInfo renderPassInfo{};
	renderPassInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
	renderPassInfo.renderPass = *renderPass;
	renderPassInfo.framebuffer = *frameBuffer;
	renderPassInfo.renderArea.offset = offset;
	renderPassInfo.renderArea.extent = extent;

	bool bMSSA = frameBuffer->GetAttachments().Num() == 3;

	std::array<VkClearValue, 3> clearValues;
	clearValues[0].color = clearColor.color;
	clearValues[1].color = clearColor.color;
	clearValues[2].depthStencil = VulkanApi::DefaultClearDepthStencilValue;

	renderPassInfo.clearValueCount = bMSSA ? 3U : 2U;
	renderPassInfo.pClearValues = bMSSA ? clearValues.data() : &clearValues.data()[1];

	vkCmdBeginRenderPass(m_commandBuffer, &renderPassInfo, content);
}

void VulkanCommandBuffer::SetDepthBias(float depthBiasConstantFactor, float depthBiasClamp, float depthBiasSlopeFactor)
{
	vkCmdSetDepthBias(m_commandBuffer, depthBiasConstantFactor, depthBiasClamp, depthBiasSlopeFactor);

	m_numRecordedCommands++;
	m_gpuCost += 1;
}

void VulkanCommandBuffer::BindVertexBuffers(const TVector<VulkanBufferMemoryPtr>& buffers, TVector<VkDeviceSize> offsets, uint32_t firstBinding, uint32_t bindingCount)
{
	VkBuffer* vertexBuffers = reinterpret_cast<VkBuffer*>(_malloca(buffers.Num() * sizeof(VkBuffer)));
	for (int i = 0; i < buffers.Num(); i++)
	{
		vertexBuffers[i] = *(buffers[i].m_buffer);
		offsets[i] += buffers[i].m_offset;
		m_rhiDependecies.Insert(buffers[i].m_buffer);
	}

	vkCmdBindVertexBuffers(m_commandBuffer, firstBinding, bindingCount, &vertexBuffers[0], &offsets[0]);

	_freea(vertexBuffers);

	m_numRecordedCommands++;
	m_gpuCost += (uint32_t)buffers.Num();
}

void VulkanCommandBuffer::BindIndexBuffer(VulkanBufferMemoryPtr indexBuffer)
{
	m_rhiDependecies.Insert(indexBuffer.m_buffer);
	vkCmdBindIndexBuffer(m_commandBuffer, *(indexBuffer.m_buffer), indexBuffer.m_offset, VK_INDEX_TYPE_UINT32);

	m_numRecordedCommands++;
	m_gpuCost += 1;
}

void VulkanCommandBuffer::BindVertexBuffers(const TVector<VulkanBufferPtr>& buffers, const TVector<VkDeviceSize>& offsets, uint32_t firstBinding, uint32_t bindingCount)
{
	VkBuffer* vertexBuffers = reinterpret_cast<VkBuffer*>(_malloca(buffers.Num() * sizeof(VkBuffer)));

	for (int i = 0; i < buffers.Num(); i++)
	{
		vertexBuffers[i] = *buffers[i];
	}
	vkCmdBindVertexBuffers(m_commandBuffer, firstBinding, bindingCount, &vertexBuffers[0], &offsets[0]);

	for (const auto& buffer : buffers)
	{
		m_rhiDependecies.Insert(buffer);
	}

	_freea(vertexBuffers);

	m_numRecordedCommands++;
	m_gpuCost += (uint32_t)buffers.Num();
}

void VulkanCommandBuffer::BindIndexBuffer(VulkanBufferPtr indexBuffer, uint32_t offset, bool bUint16InsteadOfUint32)
{
	m_rhiDependecies.Insert(indexBuffer);
	vkCmdBindIndexBuffer(m_commandBuffer, *indexBuffer, offset, bUint16InsteadOfUint32 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);

	m_numRecordedCommands++;
	m_gpuCost += 1;
}

void VulkanCommandBuffer::BindDescriptorSet(VulkanPipelineLayoutPtr pipelineLayout, uint32_t binding, VulkanDescriptorSetPtr descriptorSet, VkPipelineBindPoint bindPoint)
{
	SAILOR_PROFILE_FUNCTION();

	VkDescriptorSet set{};

	set = *descriptorSet;
	m_rhiDependecies.Insert(descriptorSet);

	vkCmdBindDescriptorSets(m_commandBuffer, bindPoint, *pipelineLayout, binding, 1, &set, 0, nullptr);

	m_numRecordedCommands++;
	m_gpuCost += 1;
}

void VulkanCommandBuffer::BindDescriptorSet(VulkanPipelineLayoutPtr pipelineLayout, const TVector<VulkanDescriptorSetPtr>& descriptorSet, VkPipelineBindPoint bindPoint)
{
	SAILOR_PROFILE_FUNCTION();

	VkDescriptorSet* sets = reinterpret_cast<VkDescriptorSet*>(_malloca(descriptorSet.Num() * sizeof(VkDescriptorSet)));

	for (int i = 0; i < descriptorSet.Num(); i++)
	{
		sets[i] = *descriptorSet[i];
		m_rhiDependecies.Insert(descriptorSet[i]);

	}
	vkCmdBindDescriptorSets(m_commandBuffer, bindPoint, *pipelineLayout, 0, (uint32_t)descriptorSet.Num(), &sets[0], 0, nullptr);
	_freea(sets);

	m_numRecordedCommands++;
	m_gpuCost += (uint32_t)descriptorSet.Num();
}

bool VulkanCommandBuffer::BlitImage(VulkanImageViewPtr src, VulkanImageViewPtr dst, VkRect2D srcRegion, VkRect2D dstRegion, VkFilter filtration)
{
	m_numRecordedCommands++;
	m_gpuCost += 24;

	m_rhiDependecies.Insert(dst);
	m_rhiDependecies.Insert(src);

	const bool bRegionsHaveSameExtent =
		srcRegion.extent.width == dstRegion.extent.width &&
		srcRegion.extent.height == dstRegion.extent.height;
	if (src->m_format == dst->m_format &&
		std::memcmp(&src->GetImage()->m_extent, &dst->GetImage()->m_extent, sizeof(VkExtent3D)) == 0 &&
		bRegionsHaveSameExtent)
	{
		// Resolve Multisampling 
		if (src->GetImage()->m_samples != VK_SAMPLE_COUNT_1_BIT && (dst->GetImage()->m_samples & VK_SAMPLE_COUNT_1_BIT))
		{
			VkImageResolve resolve{};
			resolve.dstOffset.x = dstRegion.offset.x;
			resolve.dstOffset.y = dstRegion.offset.y;

			resolve.dstSubresource.mipLevel = dst->m_subresourceRange.baseMipLevel;
			resolve.dstSubresource.layerCount = dst->m_subresourceRange.layerCount;
			resolve.dstSubresource.baseArrayLayer = dst->m_subresourceRange.baseArrayLayer;
			resolve.dstSubresource.aspectMask = VulkanApi::ComputeAspectFlagsForFormat(dst->m_format);

			resolve.srcOffset.x = srcRegion.offset.x;
			resolve.srcOffset.y = srcRegion.offset.y;

			resolve.srcSubresource.mipLevel = src->m_subresourceRange.baseMipLevel;
			resolve.srcSubresource.layerCount = src->m_subresourceRange.layerCount;
			resolve.srcSubresource.baseArrayLayer = src->m_subresourceRange.baseArrayLayer;
			resolve.srcSubresource.aspectMask = VulkanApi::ComputeAspectFlagsForFormat(src->m_format);

			resolve.extent = {
				srcRegion.extent.width,
				srcRegion.extent.height,
				1u };

			vkCmdResolveImage(
				m_commandBuffer,
				*src->GetImage(),
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				*dst->GetImage(),
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				1,
				&resolve);

			return true;
		}

		// Copy texture (no format conversion)
		if (src->GetImage()->m_samples == dst->GetImage()->m_samples)
		{
			VkImageCopy copy{};
			copy.dstOffset.x = dstRegion.offset.x;
			copy.dstOffset.y = dstRegion.offset.y;

			copy.dstSubresource.mipLevel = dst->m_subresourceRange.baseMipLevel;
			copy.dstSubresource.layerCount = dst->m_subresourceRange.layerCount;
			copy.dstSubresource.baseArrayLayer = dst->m_subresourceRange.baseArrayLayer;
			copy.dstSubresource.aspectMask = VulkanApi::ComputeAspectFlagsForFormat(dst->m_format);

			copy.srcOffset.x = srcRegion.offset.x;
			copy.srcOffset.y = srcRegion.offset.y;

			copy.srcSubresource.mipLevel = src->m_subresourceRange.baseMipLevel;
			copy.srcSubresource.layerCount = src->m_subresourceRange.layerCount;
			copy.srcSubresource.baseArrayLayer = src->m_subresourceRange.baseArrayLayer;
			copy.srcSubresource.aspectMask = VulkanApi::ComputeAspectFlagsForFormat(src->m_format);

			copy.extent = {
				srcRegion.extent.width,
				srcRegion.extent.height,
				1u };

			VkImageCopy stencilCopy = copy;
			uint32_t regionCount = 1u;
			if (copy.srcSubresource.aspectMask == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))
			{
				// A copy region addresses one aspect, even when the layouts are coupled.
				copy.srcSubresource.aspectMask = copy.dstSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
				stencilCopy.srcSubresource.aspectMask = stencilCopy.dstSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
				regionCount = 2u;
			}
			const VkImageCopy copies[] = { copy, stencilCopy };
			vkCmdCopyImage(
				m_commandBuffer,
				*src->GetImage(),
				VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				*dst->GetImage(),
				VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				regionCount,
				copies);

			return true;
		}

		return false;
	}
	else if ((dst->GetImage()->m_samples & VK_SAMPLE_COUNT_1_BIT) && (src->GetImage()->m_samples & VK_SAMPLE_COUNT_1_BIT))
	{
		// Blit (format conversion)
		VkImageBlit blit{};
		blit.dstOffsets[0].x = dstRegion.offset.x;
		blit.dstOffsets[0].y = dstRegion.offset.y;
		blit.dstOffsets[0].z = 0;

		blit.dstOffsets[1].x = dstRegion.offset.x + dstRegion.extent.width;
		blit.dstOffsets[1].y = dstRegion.offset.y + dstRegion.extent.height;
		blit.dstOffsets[1].z = 1;

		blit.dstSubresource.mipLevel = dst->m_subresourceRange.baseMipLevel;
		blit.dstSubresource.layerCount = dst->m_subresourceRange.layerCount;
		blit.dstSubresource.baseArrayLayer = dst->m_subresourceRange.baseArrayLayer;
		blit.dstSubresource.aspectMask = VulkanApi::ComputeAspectFlagsForFormat(dst->m_format);

		blit.srcOffsets[0].x = srcRegion.offset.x;
		blit.srcOffsets[0].y = srcRegion.offset.y;
		blit.srcOffsets[0].z = 0;
		blit.srcOffsets[1].x = srcRegion.offset.x + srcRegion.extent.width;
		blit.srcOffsets[1].y = srcRegion.offset.y + srcRegion.extent.height;
		blit.srcOffsets[1].z = 1;

		blit.srcSubresource.mipLevel = src->m_subresourceRange.baseMipLevel;
		blit.srcSubresource.layerCount = src->m_subresourceRange.layerCount;
		blit.srcSubresource.baseArrayLayer = src->m_subresourceRange.baseArrayLayer;
		blit.srcSubresource.aspectMask = VulkanApi::ComputeAspectFlagsForFormat(src->m_format);

		vkCmdBlitImage(
			m_commandBuffer,
			*src->GetImage(),
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			*dst->GetImage(),
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			1,
			&blit,
			filtration);

		return true;
	}

	return false;
}

void VulkanCommandBuffer::ClearDepthStencil(VulkanImageViewPtr dst, float depth, uint32_t stencil)
{
	m_rhiDependecies.Insert(dst);

	const VkClearDepthStencilValue clearValue{ depth, stencil };

	VkImageSubresourceRange range = dst->m_subresourceRange;
	vkCmdClearDepthStencilImage(m_commandBuffer, *dst->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearValue, 1, &range);
	m_numRecordedCommands++;
	m_gpuCost += 5;
}

void VulkanCommandBuffer::ClearImage(VulkanImageViewPtr dst, const glm::vec4& clearColor)
{
	m_rhiDependecies.Insert(dst);

	const VkClearColorValue clearColorValue{ {clearColor.x, clearColor.y, clearColor.z, clearColor.w} };

	VkImageSubresourceRange range = dst->m_subresourceRange;
	vkCmdClearColorImage(m_commandBuffer, *dst->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clearColorValue, 1, &range);
	m_numRecordedCommands++;
	m_gpuCost += 5;
}

void VulkanCommandBuffer::ClearAttachments(VkRect2D renderArea, const glm::vec4& clearColor, float clearDepth)
{
	VkClearAttachment attachments[2]{};
	attachments[0].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	attachments[0].colorAttachment = 0;
	attachments[0].clearValue.color = { { clearColor.x, clearColor.y, clearColor.z, clearColor.w } };
	attachments[1].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
	attachments[1].clearValue.depthStencil = { clearDepth, 0u };

	VkClearRect rect{};
	rect.rect = renderArea;
	rect.baseArrayLayer = 0u;
	rect.layerCount = 1u;
	vkCmdClearAttachments(m_commandBuffer, 2u, attachments, 1u, &rect);
	m_numRecordedCommands++;
	m_gpuCost += 2;
}

void VulkanCommandBuffer::PushConstants(VulkanPipelineLayoutPtr pipelineLayout, size_t offset, size_t size, const void* ptr)
{
	VkPushConstantRange update;
	if (!pipelineLayout->GetPushConstantUpdate(offset, size, ptr, update))
	{
		return;
	}
	vkCmdPushConstants(m_commandBuffer, *pipelineLayout, update.stageFlags, update.offset, update.size, ptr);

	m_numRecordedCommands++;
	m_gpuCost += 1;
}

void VulkanCommandBuffer::BindPipeline(VulkanGraphicsPipelinePtr pipeline)
{
	if (!pipeline || !pipeline->IsCompiled())
	{
		m_bGraphicsPipelineBound = false;
		SAILOR_LOG_ERROR("VulkanCommandBuffer::BindPipeline: graphics pipeline is unavailable.");
		return;
	}

	m_rhiDependecies.Insert(pipeline);
	vkCmdBindPipeline(m_commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, *pipeline);
	m_bGraphicsPipelineBound = true;

	m_numRecordedCommands++;
	m_gpuCost += 1;
}

void VulkanCommandBuffer::BindPipeline(VulkanComputePipelinePtr pipeline)
{
	if (!pipeline || !pipeline->IsCompiled())
	{
		SAILOR_LOG_ERROR("VulkanCommandBuffer::BindPipeline: compute pipeline is unavailable.");
		return;
	}

	m_rhiDependecies.Insert(pipeline);
	vkCmdBindPipeline(m_commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);

	m_numRecordedCommands++;
	m_gpuCost += 1;
}

void VulkanCommandBuffer::Dispatch(uint32_t groupX, uint32_t groupY, uint32_t groupZ)
{
	vkCmdDispatch(m_commandBuffer, groupX, groupY, groupZ);

	m_numRecordedCommands++;
	m_gpuCost += 20;
}

void VulkanCommandBuffer::DrawIndexedIndirect(VulkanBufferMemoryPtr buffer, VkDeviceSize offset, uint32_t drawCount, uint32_t stride)
{
	if (!m_bGraphicsPipelineBound)
	{
		return;
	}

	m_rhiDependecies.Insert(buffer.m_buffer);
	vkCmdDrawIndexedIndirect(m_commandBuffer, *buffer.m_buffer, buffer.m_offset + offset, drawCount, stride);

	m_numRecordedCommands++;
	m_gpuCost += 20;
}

void VulkanCommandBuffer::DrawIndexed(uint32_t indexCount, uint32_t instanceCount, uint32_t firstIndex, uint32_t vertexOffset, uint32_t firstInstance)
{
	if (!m_bGraphicsPipelineBound)
	{
		return;
	}

	vkCmdDrawIndexed(m_commandBuffer, indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);

	m_numRecordedCommands++;
	m_gpuCost += 2;
}

void VulkanCommandBuffer::EndRenderPass()
{
	vkCmdEndRenderPass(m_commandBuffer);
}

void VulkanCommandBuffer::Reset()
{
	VK_CHECK(vkResetCommandBuffer(m_commandBuffer, VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT));
	ClearDependencies();

	m_bIsRecorded = false;
	m_bGraphicsPipelineBound = false;
	m_bHasViewport = false;
	m_currentAttachments.Clear(false);
	m_currentDepthAttachment = VK_FORMAT_UNDEFINED;
	m_currentMsaaSamples = VK_SAMPLE_COUNT_1_BIT;
	m_numRecordedCommands = 0;
	m_gpuCost = 0;
}

void VulkanCommandBuffer::AddDependency(RHI::RHIResourcePtr resource)
{
	m_rhiDependecies.Insert(resource);
}

void VulkanCommandBuffer::AddDependency(TManagedMemoryPtr<VulkanBufferMemoryPtr, VulkanBufferAllocator> allocation)
{
	m_managedMemoryPtrs.Insert(std::move(allocation));
}

void VulkanCommandBuffer::AddDependency(TMemoryPtr<VulkanBufferMemoryPtr> ptr, TWeakPtr<VulkanBufferAllocator> allocator)
{
	m_memoryPtrs.Insert(TPair(ptr, allocator));
}

void VulkanCommandBuffer::ClearDependencies()
{
	m_managedMemoryPtrs.Clear();
	m_rhiDependecies.Clear();
	m_imageBarriers.Clear();

	for (auto& managedPtr : m_memoryPtrs)
	{
		if (managedPtr.m_first && managedPtr.m_second)
		{
			managedPtr.m_second.Lock()->Free(managedPtr.m_first);
		}
	}

	m_memoryPtrs.Clear();
}

void VulkanCommandBuffer::Execute(VulkanCommandBufferPtr secondaryCommandBuffer)
{
	check(secondaryCommandBuffer->IsRecorded());

	vkCmdExecuteCommands(m_commandBuffer, 1, secondaryCommandBuffer->GetHandle());
	m_rhiDependecies.Insert(secondaryCommandBuffer);

	m_numRecordedCommands++;
	m_gpuCost += secondaryCommandBuffer->GetGPUCost();
}

void VulkanCommandBuffer::SetViewport(VulkanStateViewportPtr viewport)
{
	m_bHasViewport = true;
	m_cachedViewportSettings = viewport->GetViewport();

	vkCmdSetViewport(m_commandBuffer, 0, 1, &m_cachedViewportSettings);

	m_numRecordedCommands++;
	m_gpuCost += 1;
}

bool VulkanCommandBuffer::FitsViewport(const VkViewport& viewport) const
{
	return !m_bHasViewport || std::memcmp(&m_cachedViewportSettings, &viewport, sizeof(VkViewport)) == 0;
}

void VulkanCommandBuffer::SetScissor(VulkanStateViewportPtr viewport)
{
	vkCmdSetScissor(m_commandBuffer, 0, 1, &viewport->GetScissor());

	m_numRecordedCommands++;
	m_gpuCost += 1;
}

void VulkanCommandBuffer::Blit(VulkanImagePtr srcImage, VkImageLayout srcImageLayout, VulkanImagePtr dstImage, VkImageLayout dstImageLayout,
	uint32_t regionCount, const VkImageBlit* pRegions, VkFilter filter)
{
	vkCmdBlitImage(m_commandBuffer, *srcImage, srcImageLayout, *dstImage, dstImageLayout, regionCount, pRegions, filter);

	m_numRecordedCommands++;
	m_gpuCost += 20;
}

void VulkanCommandBuffer::GenerateMipMaps(RHI::RHITexturePtr texture)
{
	const auto image = texture->m_vulkan.m_image;
	const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, image->m_mipLevels, 0, image->m_arrayLayers };
	TransitionImage(texture, range, RHI::EImageLayout::TransferDstOptimal);
	GenerateMipMaps(image);
	auto& state = m_imageBarriers[*image];
	state.m_layout = RHI::EImageLayout::ShaderReadOnlyOptimal;
	state.m_subresourceLayouts.Clear(false);
}

void VulkanCommandBuffer::GenerateMipMaps(VulkanImagePtr image)
{
	constexpr VkImageLayout finalLayout =
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	constexpr VkAccessFlags finalAccess = VK_ACCESS_SHADER_READ_BIT;
	constexpr VkPipelineStageFlags finalStage =
		VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT |
		VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;

	if (!image->GetDevice()->IsMipsSupported(image->m_format))
	{
		SAILOR_LOG("Blit is not supported");
	}

	VkImageMemoryBarrier barrier{};
	barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	barrier.image = *image;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
	barrier.subresourceRange.baseArrayLayer = 0;
	barrier.subresourceRange.layerCount = image->m_arrayLayers;
	barrier.subresourceRange.levelCount = 1;

	int32_t mipWidth = image->m_extent.width;
	int32_t mipHeight = image->m_extent.height;
	int32_t mipDepth = image->m_extent.depth;

	for (uint32_t i = 1; i < image->m_mipLevels; i++)
	{
		barrier.subresourceRange.baseMipLevel = i - 1;
		barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

		vkCmdPipelineBarrier(m_commandBuffer,
			VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
			0, nullptr,
			0, nullptr,
			1, &barrier);

		VkImageBlit blit{};
		blit.srcOffsets[0] = { 0, 0, 0 };
		blit.srcOffsets[1] = { mipWidth, mipHeight, mipDepth };
		blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		blit.srcSubresource.mipLevel = i - 1;
		blit.srcSubresource.baseArrayLayer = 0;
		blit.srcSubresource.layerCount = image->m_arrayLayers;
		blit.dstOffsets[0] = { 0, 0, 0 };
		blit.dstOffsets[1] = { mipWidth > 1 ? mipWidth / 2 : 1,
							   mipHeight > 1 ? mipHeight / 2 : 1,
							   mipDepth > 1 ? mipDepth / 2 : 1 };
		blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
		blit.dstSubresource.mipLevel = i;
		blit.dstSubresource.baseArrayLayer = 0;
		blit.dstSubresource.layerCount = image->m_arrayLayers;

		Blit(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			1, &blit,
			VK_FILTER_LINEAR);

		barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		barrier.newLayout = finalLayout;
		barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
		barrier.dstAccessMask = finalAccess;

		vkCmdPipelineBarrier(m_commandBuffer,
			VK_PIPELINE_STAGE_TRANSFER_BIT, finalStage, 0,
			0, nullptr,
			0, nullptr,
			1, &barrier);

		if (mipWidth > 1)
		{
			mipWidth /= 2;
		}

		if (mipHeight > 1)
		{
			mipHeight /= 2;
		}

		if (mipDepth > 1)
		{
			mipDepth /= 2;
		}
	}

	barrier.subresourceRange.baseMipLevel = image->m_mipLevels - 1;
	barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	barrier.newLayout = finalLayout;
	barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = finalAccess;

	vkCmdPipelineBarrier(m_commandBuffer,
		VK_PIPELINE_STAGE_TRANSFER_BIT, finalStage, 0,
		0, nullptr,
		0, nullptr,
		1, &barrier);

	m_numRecordedCommands++;
	m_gpuCost += image->m_mipLevels * 20;
}

VkQueueFlags VulkanCommandBuffer::GetQueueFlags() const
{
	return m_device->GetQueueFamilies().GetFlags(m_commandPool->GetQueueFamilyIndex());
}

VkAccessFlags VulkanCommandBuffer::GetAccessFlags(VkImageLayout layout, VkQueueFlags queueFlags)
{
	const bool bGraphics = (queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
	// Fixed-function resolves use color attachment accesses even for depth/stencil images.
	const VkAccessFlags depthRead = bGraphics ?
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT : 0u;
	const VkAccessFlags depthWrite = bGraphics ?
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : 0u;
	const VkAccessFlags shaderRead = GetShaderPipelineStages(queueFlags) ? VK_ACCESS_SHADER_READ_BIT : 0u;

	switch (layout)
	{
	case VK_IMAGE_LAYOUT_UNDEFINED:
		return 0;
	case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
		return VK_ACCESS_TRANSFER_READ_BIT;
	case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
		return VK_ACCESS_TRANSFER_WRITE_BIT;
	case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
		return 0;
	case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
		return bGraphics ? VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT : 0u;
	case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
	case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:
	case VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL:
		return depthRead | depthWrite;
	case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
	case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL:
	case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL:
		return depthRead | shaderRead;
	case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
	case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL:
		return depthRead | depthWrite | shaderRead;
	case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
		return shaderRead;
	default:
		return 0;
	}
}

VkPipelineStageFlags VulkanCommandBuffer::GetPipelineStage(VkImageLayout layout, VkQueueFlags queueFlags)
{
	const bool bGraphics = (queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
	const VkPipelineStageFlags depthStages = bGraphics ?
		VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
		VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : 0u;
	const VkPipelineStageFlags shaderStages = GetShaderPipelineStages(queueFlags);

	// An unavailable operation contributes no accesses on this queue. Its layout
	// transition still needs a valid scope; cross-queue handoff remains explicit.
	switch (layout)
	{
	case VK_IMAGE_LAYOUT_UNDEFINED:
		return VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
	case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
		return VK_PIPELINE_STAGE_TRANSFER_BIT;
	case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
		return VK_PIPELINE_STAGE_TRANSFER_BIT;
	case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
		return VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
	case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
		return bGraphics ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
	case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL:
	case VK_IMAGE_LAYOUT_STENCIL_ATTACHMENT_OPTIMAL:
		return depthStages ? depthStages : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
	case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL:
	case VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL:
	case VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL:
	case VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL:
		return (depthStages | shaderStages) ? (depthStages | shaderStages) : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
		return shaderStages ? shaderStages : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	default:
		return VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
	}
}

void VulkanCommandBuffer::MemoryBarrier(VkAccessFlags srcAccess, VkAccessFlags dstAccess)
{
	const VkPipelineStageFlags shaderStages = GetShaderPipelineStages(GetQueueFlags());

	auto resolvePipelineStages = [shaderStages](VkAccessFlags access, bool bSource)
		{
			VkPipelineStageFlags stages = 0;

			if (access & VK_ACCESS_INDIRECT_COMMAND_READ_BIT)
			{
				stages |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
			}
			if (access & (VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT))
			{
				stages |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
			}
			if (access & (VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT))
			{
				stages |= shaderStages;
			}
			if (access & VK_ACCESS_INPUT_ATTACHMENT_READ_BIT)
			{
				stages |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
			}
			if (access & (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT))
			{
				stages |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
			}
			if (access & (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT))
			{
				stages |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
			}
			if (access & (VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT))
			{
				stages |= VK_PIPELINE_STAGE_TRANSFER_BIT;
			}
			if (access & (VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT))
			{
				stages |= VK_PIPELINE_STAGE_HOST_BIT;
			}
			if (access & (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT))
			{
				stages |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
			}

			if (stages == 0)
			{
				stages = bSource ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
			}

			return stages;
		};

	VkMemoryBarrier barrier{};
	barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	barrier.srcAccessMask = srcAccess;
	barrier.dstAccessMask = dstAccess;

	vkCmdPipelineBarrier(m_commandBuffer,
		resolvePipelineStages(srcAccess, true),
		resolvePipelineStages(dstAccess, false),
		0,
		1, &barrier,
		0, nullptr,
		0, nullptr);

	m_numRecordedCommands++;
	m_gpuCost += 1;
}

void VulkanCommandBuffer::ImageMemoryBarrier(RHI::RHITexturePtr image, RHI::EImageLayout newLayout, bool bComputeSampling)
{
	auto range = image->m_vulkan.m_imageView->m_subresourceRange;
	// Depth and stencil layouts remain coupled; separateDepthStencilLayouts is not enabled.
	range.aspectMask = VulkanApi::ComputeAspectFlagsForFormat(static_cast<VkFormat>(image->GetFormat()));
	TransitionImage(image, range, newLayout, bComputeSampling);
}

void VulkanCommandBuffer::TransitionImage(const RHI::RHITexturePtr& texture, const VkImageSubresourceRange& range,
	RHI::EImageLayout newLayout, bool bComputeSampling)
{
	const auto image = texture->m_vulkan.m_image;
	auto& state = m_imageBarriers[*image];
	if (!state.m_texture)
	{
		// Published images start in their default layout; command lists restore it before completion.
		state.m_texture = texture;
		state.m_layout = texture->GetDefaultLayout();
	}
	const uint32_t mips = image->m_mipLevels;
	const bool bWholeImage = range.baseMipLevel == 0 && range.levelCount == mips &&
		range.baseArrayLayer == 0 && range.layerCount == image->m_arrayLayers;
	auto& layouts = state.m_subresourceLayouts;
	if (layouts.IsEmpty())
	{
		if (bWholeImage || state.m_layout == newLayout)
		{
			ImageMemoryBarrier(image, range, state.m_layout, newLayout, bComputeSampling);
			state.m_layout = newLayout;
			return;
		}
		layouts.Resize(mips * image->m_arrayLayers);
		std::fill(layouts.begin(), layouts.end(), state.m_layout);
	}

	const uint32_t endMip = range.baseMipLevel + range.levelCount;
	const uint32_t endLayer = range.baseArrayLayer + range.layerCount;
	for (uint32_t layer = range.baseArrayLayer; layer < endLayer;)
	{
		// Identical rows share a barrier, including all six faces of a uniform cubemap.
		uint32_t layerCount = 1;
		const auto* row = layouts.GetData() + layer * mips + range.baseMipLevel;
		while (layer + layerCount < endLayer && std::equal(row, row + range.levelCount,
			layouts.GetData() + (layer + layerCount) * mips + range.baseMipLevel))
		{
			++layerCount;
		}
		for (uint32_t mip = range.baseMipLevel; mip < endMip;)
		{
			const auto oldLayout = layouts[layer * mips + mip];
			uint32_t mipCount = 1;
			while (mip + mipCount < endMip && layouts[layer * mips + mip + mipCount] == oldLayout)
			{
				++mipCount;
			}
			const VkImageSubresourceRange transition{ range.aspectMask, mip, mipCount, layer, layerCount };
			ImageMemoryBarrier(image, transition, oldLayout, newLayout, bComputeSampling);
			for (uint32_t rowIndex = layer; rowIndex < layer + layerCount; ++rowIndex)
			{
				std::fill_n(layouts.GetData() + rowIndex * mips + mip, mipCount, newLayout);
			}
			mip += mipCount;
		}
		layer += layerCount;
	}
	if (bWholeImage)
	{
		state.m_layout = newLayout;
		layouts.Clear(false);
	}
}

void VulkanCommandBuffer::RestoreImageBarriers()
{
	for (const auto& entry : m_imageBarriers)
	{
		const auto& texture = entry.Second()->m_texture;
		const auto image = texture->m_vulkan.m_image;
		const VkImageSubresourceRange range{ VulkanApi::ComputeAspectFlagsForFormat(image->m_format),
			0, image->m_mipLevels, 0, image->m_arrayLayers };
		TransitionImage(texture, range, texture->GetDefaultLayout());
	}
	m_imageBarriers.Clear();
}

void VulkanCommandBuffer::ImageMemoryBarrier(VulkanImagePtr image, const VkImageSubresourceRange& range,
	RHI::EImageLayout oldLayout, RHI::EImageLayout newLayout, bool bComputeSampling)
{
	const bool bComputeOld = oldLayout == RHI::EImageLayout::ComputeRead || oldLayout == RHI::EImageLayout::ComputeWrite;
	const bool bComputeNew = newLayout == RHI::EImageLayout::ComputeRead || newLayout == RHI::EImageLayout::ComputeWrite;
	const auto oldVkLayout = bComputeOld ? VK_IMAGE_LAYOUT_GENERAL : static_cast<VkImageLayout>(oldLayout);
	const auto newVkLayout = bComputeNew ? VK_IMAGE_LAYOUT_GENERAL : static_cast<VkImageLayout>(newLayout);
	const auto queueFlags = GetQueueFlags();
	const VkAccessFlags srcAccess = bComputeOld
		? (oldLayout == RHI::EImageLayout::ComputeWrite ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT)
		: GetAccessFlags(oldVkLayout, queueFlags);
	// Clears, copies and attachment writes still need a dependency in the same layout.
	constexpr VkAccessFlags writes = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
		VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
	if (!bComputeOld && !bComputeNew && !bComputeSampling && oldLayout == newLayout && !(srcAccess & writes))
	{
		return;
	}
	const VkAccessFlags dstAccess = bComputeSampling ? VK_ACCESS_SHADER_READ_BIT : bComputeNew
		? (newLayout == RHI::EImageLayout::ComputeWrite ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT)
		: GetAccessFlags(newVkLayout, queueFlags);
	const auto srcStage = bComputeOld ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : GetPipelineStage(oldVkLayout, queueFlags);
	const auto dstStage = bComputeNew || bComputeSampling ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : GetPipelineStage(newVkLayout, queueFlags);
	ImageMemoryBarrier(image, range, oldVkLayout, newVkLayout, srcAccess, dstAccess, srcStage, dstStage);
}

void VulkanCommandBuffer::ImageMemoryBarrier(VulkanImageViewPtr image,
	VkFormat format,
	VkImageLayout oldLayout,
	VkImageLayout newLayout,
	VkAccessFlags srcAccess,
	VkAccessFlags dstAccess,
	VkPipelineStageFlags srcStage,
	VkPipelineStageFlags dstStage,
	uint32_t srcQueueFamilyIndex,
	uint32_t dstQueueFamilyIndex)
{
	auto range = image->m_subresourceRange;
	range.aspectMask = VulkanApi::ComputeAspectFlagsForFormat(format);
	m_rhiDependecies.Insert(image);
	ImageMemoryBarrier(image->GetImage(), range, oldLayout, newLayout, srcAccess, dstAccess,
		srcStage, dstStage, srcQueueFamilyIndex, dstQueueFamilyIndex);
}

void VulkanCommandBuffer::ImageMemoryBarrier(VulkanImagePtr image, const VkImageSubresourceRange& range,
	VkImageLayout oldLayout, VkImageLayout newLayout, VkAccessFlags srcAccess, VkAccessFlags dstAccess,
	VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
	uint32_t srcQueueFamilyIndex, uint32_t dstQueueFamilyIndex)
{
	VkImageMemoryBarrier barrier{};
	barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	barrier.oldLayout = oldLayout;
	barrier.newLayout = newLayout;
	barrier.srcQueueFamilyIndex = srcQueueFamilyIndex;
	barrier.dstQueueFamilyIndex = dstQueueFamilyIndex;
	barrier.image = *image;
	barrier.subresourceRange = range;

	barrier.srcAccessMask = srcAccess;
	barrier.dstAccessMask = dstAccess;

	vkCmdPipelineBarrier(
		m_commandBuffer,
		srcStage, dstStage,
		0,
		0, nullptr,
		0, nullptr,
		1, &barrier
	);

	m_rhiDependecies.Insert(image);

	m_numRecordedCommands++;
	m_gpuCost += 1;
}

void VulkanCommandBuffer::ImageMemoryBarrier(VulkanImageViewPtr image, VkFormat format, VkImageLayout oldLayout, VkImageLayout newLayout)
{
	auto range = image->m_subresourceRange;
	range.aspectMask = VulkanApi::ComputeAspectFlagsForFormat(format);
	m_rhiDependecies.Insert(image);
	ImageMemoryBarrier(image->GetImage(), range,
		static_cast<RHI::EImageLayout>(oldLayout), static_cast<RHI::EImageLayout>(newLayout));
}

void VulkanCommandBuffer::ImageMemoryBarrier(VulkanImagePtr image, VkFormat format, VkImageLayout oldLayout, VkImageLayout newLayout)
{
	const VkImageSubresourceRange range{ VulkanApi::ComputeAspectFlagsForFormat(format),
		0, image->m_mipLevels, 0, image->m_arrayLayers };
	ImageMemoryBarrier(image, range,
		static_cast<RHI::EImageLayout>(oldLayout), static_cast<RHI::EImageLayout>(newLayout));
}
