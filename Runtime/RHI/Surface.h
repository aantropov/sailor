#pragma once
#include "Memory/RefPtr.hpp"
#include "RenderTarget.h"
#if defined(SAILOR_BUILD_WITH_VULKAN)
#include "GraphicsDriver/Vulkan/VulkanBuffer.h"
using namespace GraphicsDriver::Vulkan;
#endif
#include "Types.h"

namespace Sailor::RHI
{
	class RHISurface : public RHIResource, public IDelayedInitialization
	{
	public:
		SAILOR_API RHISurface(RHIRenderTargetPtr target, RHIRenderTargetPtr resolved, bool needsResolve) :
			m_target(target),
			m_resolved(resolved),
			m_bNeedsResolve(needsResolve)
		{}

		SAILOR_API RHIRenderTargetPtr GetTarget() const { return m_target; }
		SAILOR_API RHIRenderTargetPtr GetResolved() const { return m_resolved; }
		SAILOR_API bool NeedsResolve() const { return m_bNeedsResolve; }
		SAILOR_API bool IsReady() const override
		{
			return IDelayedInitialization::IsReady() && m_target->IsReady() && m_resolved->IsReady();
		}

	private:

		RHIRenderTargetPtr m_target{};
		RHIRenderTargetPtr m_resolved{};
		bool m_bNeedsResolve = false;

		friend class IGraphicsDriver;
	};
};
