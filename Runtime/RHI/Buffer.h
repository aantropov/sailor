#pragma once
#include "Memory/RefPtr.hpp"
#include "Types.h"
#if defined(SAILOR_BUILD_WITH_VULKAN)
#include "GraphicsDriver/Vulkan/VulkanBufferMemory.h"
#elif defined(SAILOR_WEBGPU)
#include <webgpu/webgpu_cpp.h>
#endif

namespace Sailor::RHI
{
	class RHIBuffer : public RHIResource
	{
	public:

		RHIBuffer(EBufferUsageFlags usage, EMemoryPropertyFlags memoryProperty) : m_usage(usage), m_memoryProperty(memoryProperty) {}
		SAILOR_API virtual ~RHIBuffer();

#if defined(SAILOR_BUILD_WITH_VULKAN)
		using VulkanBufferAllocator = TBlockAllocator<Sailor::Memory::GlobalVulkanBufferAllocator, VulkanBufferMemoryPtr>;

		struct
		{
			TManagedMemoryPtr<Memory::VulkanBufferMemoryPtr, VulkanBufferAllocator> m_buffer;
		} m_vulkan;
#elif defined(SAILOR_WEBGPU)
		wgpu::Buffer m_buffer;
		TVector<uint8_t> m_hostData;
		size_t m_size = 0;
#endif

		SAILOR_API EBufferUsageFlags GetUsage() const { return m_usage; }
		SAILOR_API EMemoryPropertyFlags GetMemoryProperty() const { return m_memoryProperty; }

		SAILOR_API uint32_t GetOffset() const;
		SAILOR_API size_t GetSize() const;
		SAILOR_API void* GetPointer();
		SAILOR_API const void* GetPointer() const;
		SAILOR_API size_t GetCompatibilityHashCode() const;

	protected:

		EBufferUsageFlags m_usage;
		EMemoryPropertyFlags m_memoryProperty;
	};
};
