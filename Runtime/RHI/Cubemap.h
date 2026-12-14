#pragma once
#include "Memory/RefPtr.hpp"

#if defined(SAILOR_BUILD_WITH_VULKAN)
#include "GraphicsDriver/Vulkan/VulkanGraphicsDriver.h"
using namespace GraphicsDriver::Vulkan;
#endif

#include "Texture.h"
#include "Types.h"

namespace Sailor::RHI
{
	// The BRDF LUT and environment filters use the same square workgroup in GLSL.
	inline constexpr uint32_t EnvironmentGroupSize = 16u;
	constexpr uint32_t EnvironmentGroupCount(uint32_t extent)
	{
		return (extent + EnvironmentGroupSize - 1u) / EnvironmentGroupSize;
	}

	class RHICubemap : public RHITexture
	{
	public:

		SAILOR_API RHICubemap(ETextureFiltration filtration, ETextureClamping clamping, bool bShouldGenerateMips, EImageLayout defaultLayout = EImageLayout::ShaderReadOnlyOptimal, ESamplerReductionMode reduction = ESamplerReductionMode::Average) :
			RHITexture(filtration, clamping, bShouldGenerateMips, defaultLayout, reduction)
		{}

		SAILOR_API RHITexturePtr GetFace(uint32_t face, uint32_t mipLevel = 0) const;
		SAILOR_API RHICubemapPtr GetMipLevel(uint32_t mipLevel) const;
		uint32_t GetMipLevels() const { return 1u + static_cast<uint32_t>(m_mipLevels.Num()); }

	protected:

		TVector<RHITexturePtr> m_faces;
		// The base level belongs to this resource; only additional mip views live here.
		TVector<RHICubemapPtr> m_mipLevels;

#if defined(SAILOR_BUILD_WITH_VULKAN)
		friend class Sailor::GraphicsDriver::Vulkan::VulkanGraphicsDriver;
#elif defined(SAILOR_WEBGPU)
		friend class Sailor::GraphicsDriver::WebGPU::WebGPUGraphicsDriver;
#endif
	};
};
