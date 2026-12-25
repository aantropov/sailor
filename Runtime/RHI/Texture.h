#pragma once
#include "Memory/RefPtr.hpp"

#if defined(SAILOR_BUILD_WITH_VULKAN)
#include "GraphicsDriver/Vulkan/VulkanBuffer.h"
using namespace GraphicsDriver::Vulkan;
#endif

#include "Types.h"
#if defined(SAILOR_WEBGPU)
#include <webgpu/webgpu_cpp.h>
namespace Sailor::GraphicsDriver::WebGPU { class WebGPUGraphicsDriver; }
#endif

namespace Sailor::RHI
{
	class RHITexture : public RHIResource, public IDelayedInitialization
	{
	public:
#if defined(SAILOR_BUILD_WITH_VULKAN)
		struct
		{
			VulkanImagePtr m_image{};
			VulkanImageViewPtr m_imageView{};
		} m_vulkan;

		bool HasImageView() const { return bool(m_vulkan.m_imageView); }
#elif defined(SAILOR_WEBGPU)
		struct
		{
			wgpu::Texture m_image;
			wgpu::TextureView m_view;
			wgpu::TextureView m_attachment;
			wgpu::TextureFormat m_format{};
			EFormat m_rhiFormat{};
			glm::ivec2 m_extent{};
			uint32_t m_mip = 0, m_layer = 0, m_levels = 1;
			EMsaaSamples m_samples = EMsaaSamples::Samples_1;
		} m_webgpu;

		bool HasImageView() const { return m_webgpu.m_view.Get() != nullptr; }
#else
		bool HasImageView() const { return false; }
#endif

		SAILOR_API RHITexture(ETextureFiltration filtration, ETextureClamping clamping, bool bShouldGenerateMips, EImageLayout defaultLayout = EImageLayout::ShaderReadOnlyOptimal, ESamplerReductionMode reduction = ESamplerReductionMode::Average) :
			m_reduction(reduction),
			m_filtration(filtration),
			m_clamping(clamping),
			m_defaultLayout(defaultLayout),
			m_bHasMipMaps(bShouldGenerateMips)
		{}

		SAILOR_API ESamplerReductionMode GetSamplerReduction() const { return m_reduction; }
		SAILOR_API ETextureFiltration GetFiltration() const { return m_filtration; }
		SAILOR_API ETextureClamping GetClamping() const { return m_clamping; }
		SAILOR_API bool HasMipMaps() const { return m_bHasMipMaps; }
		SAILOR_API EFormat GetFormat() const;
		SAILOR_API EMsaaSamples GetMsaaSamples() const;
		SAILOR_API glm::ivec2 GetExtent() const;
		SAILOR_API EImageLayout GetDefaultLayout() const { return m_defaultLayout; }
#if defined(SAILOR_BUILD_WITH_VULKAN)
		SAILOR_API uintptr_t GetNativeDeviceHandle() const;
		SAILOR_API uintptr_t GetNativeImageHandle() const;
		SAILOR_API uintptr_t GetNativeImageViewHandle() const;
#endif

		// The render resource must already be in the specified layout.
		SAILOR_API void ForceSetDefaultLayout(EImageLayout newLayout) { m_defaultLayout = newLayout; }
		SAILOR_API size_t GetSize() const;

	protected:

		ESamplerReductionMode m_reduction = RHI::ESamplerReductionMode::Average;
		ETextureFiltration m_filtration = RHI::ETextureFiltration::Linear;
		ETextureClamping m_clamping = RHI::ETextureClamping::Repeat;
		EImageLayout m_defaultLayout = EImageLayout::ColorAttachmentOptimal;
		bool m_bHasMipMaps = false;
	};
};
