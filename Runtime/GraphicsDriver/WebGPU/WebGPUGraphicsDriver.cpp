#include "WebGPUResources.h"
#include "Platform/Window.h"
#include <emscripten.h>
#include <stdexcept>
#include <utility>

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::GraphicsDriver::WebGPU;

WebGPUGraphicsDriver::WebGPUGraphicsDriver() = default;
WebGPUGraphicsDriver::~WebGPUGraphicsDriver() = default;

void WebGPUGraphicsDriver::Initialize(Platform::Window* pViewport, EMsaaSamples msaaSamples, bool bIsDebug)
{
	m_device = wgpu::Device::Acquire(emscripten_webgpu_get_device());
	m_queue = m_device.GetQueue();
	m_bIndirectFirstInstance = m_device.HasFeature(wgpu::FeatureName::IndirectFirstInstance);
	m_pipelines = TUniquePtr<PipelineCache>::Make(m_device);
	m_samples = msaaSamples;

	wgpu::EmscriptenSurfaceSourceCanvasHTMLSelector canvas;
	canvas.selector = "#sailor";
	wgpu::SurfaceDescriptor desc;
	desc.nextInChain = &canvas;
	m_surface = wgpu::CreateInstance().CreateSurface(&desc);
	Resize(pViewport->GetRenderArea());

	const uint32_t white = 0xffffffffu;
	m_defaultTexture = CreateImage_Immediate(&white, sizeof(white), { 1, 1, 1 }, 1, ETextureType::Texture2D,
		EFormat::R8G8B8A8_UNORM, ETextureFiltration::Linear, ETextureClamping::Clamp, Sampled_Bit);
	SetDebugName(m_defaultTexture, "White"_h);
}

void WebGPUGraphicsDriver::Resize(glm::ivec2 extent)
{
	if (extent == m_extent)
	{
		return;
	}
	m_extent = extent;
	m_msaa.Clear();
	m_backBuffer.Clear();
	m_depth = CreateRenderTarget(extent, 1, EFormat::D32_SFLOAT, ETextureFiltration::Nearest,
		ETextureClamping::Clamp, DepthStencilAttachment_Bit, ESamplerReductionMode::Average);
	SetDebugName(m_depth, "Canvas depth"_h);
	const bool bgra = EM_ASM_INT({ return navigator.gpu.getPreferredCanvasFormat() === "bgra8unorm"; });
	m_displayFormat = bgra ? wgpu::TextureFormat::BGRA8UnormSrgb : wgpu::TextureFormat::RGBA8UnormSrgb;
	wgpu::SurfaceConfiguration config;
	config.device = m_device;
	config.format = bgra ? wgpu::TextureFormat::BGRA8Unorm : wgpu::TextureFormat::RGBA8Unorm;
	config.width = extent.x;
	config.height = extent.y;
	config.alphaMode = wgpu::CompositeAlphaMode::Opaque;
	config.usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc | wgpu::TextureUsage::CopyDst;
	config.viewFormatCount = 1;
	config.viewFormats = &m_displayFormat;
	m_surface.Configure(&config);
}

bool WebGPUGraphicsDriver::CanSubmit() const
{
	const auto& pending = m_flights[m_nextFlight];
	return !pending || pending->GetStatus() != EFenceStatus::Pending;
}

bool WebGPUGraphicsDriver::BeginRenderSubmission(uint32_t& outFlightSlot, bool& outHasSwapchainImage, bool bDeferPresentation)
{
	if (!CanSubmit() || (m_flights[m_nextFlight] && m_flights[m_nextFlight]->HasFailed()))
	{
		return false;
	}
	outFlightSlot = m_nextFlight;
	outHasSwapchainImage = !bDeferPresentation && AcquireNextImage();
	return bDeferPresentation || outHasSwapchainImage;
}

bool WebGPUGraphicsDriver::AcquireNextImage()
{
	wgpu::SurfaceTexture surface;
	m_surface.GetCurrentTexture(&surface);
	if (!surface.texture)
	{
		return false;
	}
	m_backBuffer = RHIRenderTargetPtr::Make(ETextureFiltration::Linear, ETextureClamping::Clamp, false);
	auto& state = m_backBuffer->m_webgpu;
	state.m_image = std::move(surface.texture);
	state.m_format = m_displayFormat;
	state.m_rhiFormat = m_displayFormat == wgpu::TextureFormat::BGRA8UnormSrgb ? EFormat::B8G8R8A8_SRGB : EFormat::R8G8B8A8_SRGB;
	state.m_extent = m_extent;
	MakeView(*m_backBuffer, *m_backBuffer, 0, 1);
	return true;
}

FrameSubmissionResult WebGPUGraphicsDriver::PresentFrame(const Sailor::FrameState& state, const TVector<RHICommandListPtr>& primaryCommandBuffers, const TVector<RHISemaphorePtr>& waitSemaphores, RHIFencePtr completion)
{
	auto result = SubmitFrameWithoutPresent(primaryCommandBuffers, waitSemaphores, completion);
	if (result.m_bSubmitted && m_backBuffer)
	{
		// The browser presents the current canvas texture when control returns to the event loop.
		m_backBuffer.Clear();
		++m_presented;
		result.m_bPresented = true;
	}
	return result;
}

FrameSubmissionResult WebGPUGraphicsDriver::SubmitFrameWithoutPresent(const TVector<RHICommandListPtr>& primaryCommandBuffers, const TVector<RHISemaphorePtr>& waitSemaphores, RHIFencePtr completion)
{
	for (const auto& cmd : primaryCommandBuffers)
	{
		if (!SubmitCommandList(cmd, {}, {}, {}))
		{
			if (completion)
			{
				completion->MarkSubmissionFailed();
			}
			return {};
		}
	}
	if (completion)
	{
		// The final submission covers earlier transfers and offscreen views on this queue.
		SignalAfterSubmit(completion);
		m_flights[m_nextFlight] = std::move(completion);
		m_nextFlight = (m_nextFlight + 1) % FlightCount;
	}
	return { true, false };
}

void WebGPUGraphicsDriver::SetDebugName(RHIResourcePtr resource, const std::string& name)
{
	if (auto texture = resource.DynamicCast<RHITexture>())
	{
		texture->m_webgpu.m_image.SetLabel(std::string_view(name));
		texture->m_webgpu.m_view.SetLabel(std::string_view(name));
	}
	else if (auto buffer = resource.DynamicCast<RHIBuffer>())
	{
		buffer->m_buffer.SetLabel(std::string_view(name));
	}
	else if (auto cmd = resource.DynamicCast<Commands>())
	{
		cmd->regions.Clear();
		cmd->regions.Add(StringHash::Runtime(name));
	}
}

void WebGPUGraphicsDriver::SetDebugName(RHIResourcePtr resource, StringHash name)
{
	SetDebugName(resource, name.ToString());
}

void WebGPUGraphicsDriver::WaitIdle()
{
	// Waiting synchronously on the browser thread would starve WebGPU callbacks.
	CollectGarbage_RenderThread();
}

RHISemaphorePtr WebGPUGraphicsDriver::CreateWaitSemaphore()
{
	// Transfer and graphics lists submit to the same ordered queue.
	return RHISemaphorePtr::Make();
}

RHICommandListPtr WebGPUGraphicsDriver::CreateCommandList(bool bIsSecondary, ECommandListQueue queue)
{
	return TRefPtr<Commands>::Make(queue);
}

RHIBufferPtr WebGPUGraphicsDriver::CreateBuffer(size_t size, EBufferUsageFlags usage, EMemoryPropertyFlags properties)
{
	auto result = RHIBufferPtr::Make(usage, properties);
	wgpu::BufferDescriptor desc;
	desc.size = (std::max)(size_t(4), (size + 3) & ~size_t(3));
	desc.usage = wgpu::BufferUsage::CopyDst | wgpu::BufferUsage::CopySrc;
	if (usage & VertexBuffer_Bit)
	{
		desc.usage |= wgpu::BufferUsage::Vertex;
	}
	if (usage & IndexBuffer_Bit)
	{
		desc.usage |= wgpu::BufferUsage::Index;
	}
	if (usage & UniformBuffer_Bit)
	{
		desc.usage |= wgpu::BufferUsage::Uniform;
	}
	if (usage & StorageBuffer_Bit)
	{
		desc.usage |= wgpu::BufferUsage::Storage;
	}
	if (usage & IndirectBuffer_Bit)
	{
		desc.usage |= wgpu::BufferUsage::Indirect;
	}
	result->m_size = size;
	result->m_buffer = m_device.CreateBuffer(&desc);
	if (properties & HostVisible)
	{
		result->m_hostData.Resize(desc.size);
	}
	return result;
}

RHIBufferPtr WebGPUGraphicsDriver::CreateBuffer(RHICommandListPtr& cmdBuffer, const void* pData, size_t size, EBufferUsageFlags usage, EMemoryPropertyFlags properties)
{
	auto buffer = CreateBuffer(size, usage, properties);
	if (pData)
	{
		UpdateBuffer(cmdBuffer, buffer, pData, size, 0);
	}
	return buffer;
}

RHIBufferPtr WebGPUGraphicsDriver::CreateIndirectBuffer(size_t size)
{
	const auto memory = SupportsIndirectFirstInstance() ? DeviceLocal : HostVisible;
	return CreateBuffer(size, IndirectBuffer_Bit | StorageBuffer_Bit, memory);
}

void WebGPUGraphicsDriver::SignalAfterSubmit(const RHIFencePtr& fence)
{
	m_queue.OnSubmittedWorkDone(wgpu::CallbackMode::AllowSpontaneous,
		[fence](wgpu::QueueWorkDoneStatus status, wgpu::StringView)
		{
			if (auto done = fence; status == wgpu::QueueWorkDoneStatus::Success)
			{
				done->MarkSubmissionFinished();
			}
			else
			{
				done->MarkSubmissionFailed();
			}
		});
}

bool WebGPUGraphicsDriver::SubmitCommandList(RHICommandListPtr commandList, RHIFencePtr fence, RHISemaphorePtr signalSemaphore, RHISemaphorePtr waitSemaphore)
{
	auto& commands = List(commandList);
	if (commands.recorded)
	{
		m_queue.Submit(1, &commands.recorded);
		commands.recorded = nullptr;
		++m_submissions;
	}
	else if (!std::exchange(commands.queueOnly, false))
	{
		if (fence)
		{
			fence->MarkSubmissionFailed();
		}
		return false;
	}
	if (fence)
	{
		// This also covers ordered WriteBuffer calls on an upload-only list.
		SignalAfterSubmit(fence);
	}
	return true;
}

RHIBufferPtr WebGPUGraphicsDriver::CreateBuffer_Immediate(const void* pData, size_t size, EBufferUsageFlags usage)
{
	RHICommandListPtr immediate;
	return CreateBuffer(immediate, pData, size, usage, DeviceLocal);
}

bool WebGPUGraphicsDriver::CopyBuffer_Immediate(RHIBufferPtr src, RHIBufferPtr dst, size_t size, size_t srcOffset, size_t dstOffset)
{
	if (!src || !dst || srcOffset + size > src->GetSize() || dstOffset + size > dst->GetSize())
	{
		return false;
	}
	auto encoder = m_device.CreateCommandEncoder();
	encoder.CopyBufferToBuffer(src->m_buffer, srcOffset, dst->m_buffer, dstOffset, size);
	auto commands = encoder.Finish();
	m_queue.Submit(1, &commands);
	return true;
}

void WebGPUGraphicsDriver::CollectGarbage_RenderThread()
{
	TrackResources_ThreadSafe();
	m_pipelines->Collect();
}

void WebGPUGraphicsDriver::BeginDebugRegion(RHICommandListPtr cmdList, const std::string& title, const glm::vec4& color)
{
	BeginDebugRegion(cmdList, StringHash::Runtime(title), color);
}

void WebGPUGraphicsDriver::BeginDebugRegion(RHICommandListPtr cmdList, StringHash title, const glm::vec4& color)
{
	auto& commands = List(cmdList);
	commands.regions.Add(title);
	if (commands.pass)
	{
		commands.pass.InsertDebugMarker(std::string_view(title.ToString()));
	}
	else if (commands.encoder)
	{
		commands.encoder.InsertDebugMarker(std::string_view(title.ToString()));
	}
}

void WebGPUGraphicsDriver::EndDebugRegion(RHICommandListPtr cmdList)
{
	auto& commands = List(cmdList);
	// Native debug scopes may cross a render pass boundary. WebGPU markers stay on their encoder.
	commands.regions.RemoveLast();
}

void WebGPUGraphicsDriver::BeginSecondaryCommandList(RHICommandListPtr cmd, bool bOneTimeSubmit, bool bSupportMultisampling, EFormat colorAttachment)
{
	auto& list = List(cmd);
	list.samples = bSupportMultisampling ? uint32_t(m_samples) : 1;
	list.colors = { Format(colorAttachment) };
	list.depth = wgpu::TextureFormat::Depth32Float;
	wgpu::RenderBundleEncoderDescriptor desc;
	desc.colorFormats = list.colors.GetData();
	desc.colorFormatCount = list.colors.Num();
	desc.sampleCount = list.samples;
	desc.depthStencilFormat = list.depth;
	list.activePipeline = nullptr;
	list.secondary = m_device.CreateRenderBundleEncoder(&desc);
}

void WebGPUGraphicsDriver::BeginCommandList(RHICommandListPtr cmd, bool bOneTimeSubmit)
{
	auto& list = List(cmd);
	list.m_recordedCommands = 0;
	list.queueOnly = false;
}

void WebGPUGraphicsDriver::EndCommandList(RHICommandListPtr cmd)
{
	auto& list = List(cmd);
	if (list.secondary)
	{
		list.bundle = list.secondary.Finish();
		list.secondary = nullptr;
	}
	else if (list.encoder)
	{
		list.recorded = list.encoder.Finish();
		list.encoder = nullptr;
	}
	else
	{
		list.queueOnly = true;
	}
}

void WebGPUGraphicsDriver::UpdateBuffer(RHICommandListPtr cmd, RHIBufferPtr buffer, const void* data, size_t size, size_t offset)
{
	if (!data || !size)
	{
		return;
	}
	if (!buffer || offset > buffer->GetSize() || size > buffer->GetSize() - offset || offset % 4)
	{
		throw std::runtime_error("WebGPU buffer upload is out of range or misaligned.");
	}
	if (!buffer->m_hostData.IsEmpty())
	{
		std::memcpy(buffer->m_hostData.GetData() + offset, data, size);
	}
	const size_t aligned = size & ~size_t(3);
	if (aligned)
	{
		m_queue.WriteBuffer(buffer->m_buffer, offset, data, aligned);
	}
	if (size > aligned)
	{
		uint32_t tail = 0;
		std::memcpy(&tail, static_cast<const uint8_t*>(data) + aligned, size - aligned);
		m_queue.WriteBuffer(buffer->m_buffer, offset + aligned, &tail, 4);
	}
}

void WebGPUGraphicsDriver::ExecuteSecondaryCommandList(RHICommandListPtr cmd, RHICommandListPtr cmdSecondary)
{
	if (auto inlineList = cmdSecondary.DynamicCast<InlineCommands>())
	{
		inlineList->Encode(cmd);
		return;
	}
	auto& bundle = List(cmdSecondary).bundle;
	auto& list = List(cmd);
	list.pass.ExecuteBundles(1, &bundle);
	// Executing a bundle discards all render-pass state, including geometry.
	list.activePipeline = nullptr;
	list.pipeline.Clear();
	list.meshDirty = list.dirty = true;
}
