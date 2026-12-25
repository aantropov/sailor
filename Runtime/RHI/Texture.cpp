#include "Texture.h"
#include "Types.h"
#if defined(SAILOR_BUILD_WITH_VULKAN)
#include "GraphicsDriver/Vulkan/VulkanApi.h"
#include "GraphicsDriver/Vulkan/VulkanDevice.h"
#include "GraphicsDriver/Vulkan/VulkanImage.h"
#include "GraphicsDriver/Vulkan/VulkanImageView.h"

#include <algorithm>

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::GraphicsDriver::Vulkan;

glm::ivec2 RHITexture::GetExtent() const
{
	if (!m_vulkan.m_image || !m_vulkan.m_imageView)
	{
		return glm::ivec2(0, 0);
	}

	const uint32_t baseMipLevel = m_vulkan.m_imageView->m_subresourceRange.baseMipLevel;
	auto getMipDimension = [baseMipLevel](uint32_t baseDimension)
		{
			return baseMipLevel < 32u ? (std::max)(1u, baseDimension >> baseMipLevel) : 1u;
		};

	return glm::ivec2(
		getMipDimension(m_vulkan.m_image->m_extent.width),
		getMipDimension(m_vulkan.m_image->m_extent.height));
}

EFormat RHITexture::GetFormat() const
{
	return m_vulkan.m_image ? static_cast<EFormat>(m_vulkan.m_image->m_format) : EFormat::UNDEFINED;
}

EMsaaSamples RHITexture::GetMsaaSamples() const
{
	return m_vulkan.m_image ? static_cast<EMsaaSamples>(m_vulkan.m_image->m_samples) : EMsaaSamples::Samples_1;
}

size_t RHITexture::GetSize() const
{
	return m_vulkan.m_image ? m_vulkan.m_image->GetMemoryRequirements().size : 0;
}

uintptr_t RHITexture::GetNativeDeviceHandle() const
{
	auto image = m_vulkan.m_image;
	auto device = image ? image->GetDevice() : VulkanDevicePtr{};
	return device ? reinterpret_cast<uintptr_t>(static_cast<VkDevice>(*device)) : 0;
}

uintptr_t RHITexture::GetNativeImageHandle() const
{
	auto image = m_vulkan.m_image;
	return image ? reinterpret_cast<uintptr_t>(static_cast<VkImage>(*image)) : 0;
}

uintptr_t RHITexture::GetNativeImageViewHandle() const
{
	auto imageView = m_vulkan.m_imageView;
	return imageView ? reinterpret_cast<uintptr_t>(static_cast<VkImageView>(*imageView)) : 0;
}
#else
using namespace Sailor::RHI;

glm::ivec2 RHITexture::GetExtent() const { return {}; }
EFormat RHITexture::GetFormat() const { return EFormat::UNDEFINED; }
EMsaaSamples RHITexture::GetMsaaSamples() const { return EMsaaSamples::Samples_1; }
size_t RHITexture::GetSize() const { return 0; }
#endif
