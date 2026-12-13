#include "Platform/Web/Package.h"
#include "AssetRegistry/FrameGraph/FrameGraphParser.h"
#include "AssetRegistry/Shader/ShaderCompiler.h"
#include "Platform/Web/Assets.h"
#include "AssetRegistry/Texture/TextureStreamingInternal.h"
#include "Components/SkyComponent.h"
#include "ECS/AnimationECS.h"
#include "ECS/CameraECS.h"
#include "ECS/LightingECS.h"
#include "ECS/ReflectionsECS.h"
#include "Engine/Frame.h"
#include "Engine/World.h"
#include "FrameGraph/FrameGraphNode.h"
#include "FrameGraph/SkyNode.h"
#include "GraphicsDriver/WebGPU/WebGPUGraphicsDriver.h"
#include "RHI/RenderSubmission.h"
#include "RHI/RenderTarget.h"
#include "RHI/Renderer.h"
#include <emscripten.h>

using namespace Sailor;
using namespace Sailor::Web;
using namespace Sailor::RHI;
using namespace Sailor::Framegraph;
using namespace Sailor::GraphicsDriver::WebGPU;

namespace
{
	class OverlayCommands final : public InlineCommands
	{
	public:
		const Overlay::Frame* data = nullptr;
		RHIMaterialPtr material;
		RHIBufferPtr vertices, indices;

		void Encode(const RHICommandListPtr& cmd) override
		{
			auto& driver = Renderer::GetDriver();
			auto* commands = Renderer::GetDriverCommands();
			if (!material)
			{
				const auto shader = ShaderCompiler::Source::Get().GetProgram("ui"_h);
				material = driver->CreateMaterial(driver->GetOrAddVertexDescription<VertexP2UV2C1>(),
					EPrimitiveTopology::TriangleList,
					RenderState(false, false, 0, false, ECullMode::None, EBlendMode::AlphaBlendingPreserveAlpha), shader);
				auto font = driver->CreateTexture(data->atlas, data->width * data->height * 4,
					{ data->width, data->height, 1 }, 1, ETextureType::Texture2D, EFormat::R8G8B8A8_UNORM);
				auto bindings = material->GetBindings();
				driver->AddSamplerToShaderBindings(bindings, "sTexture"_h, font, 0);
			}
			const auto upload = [&](RHIBufferPtr& buffer, const void* source, size_t size, EBufferUsageFlags usage)
			{
				if (!buffer || buffer->GetSize() < size)
				{
					buffer = driver->CreateBuffer(size + 16384u, usage);
				}
				commands->UpdateBuffer(cmd, buffer, source, size);
			};
			upload(vertices, data->vertices, data->vertexBytes, VertexBuffer_Bit);
			upload(indices, data->indices, data->indexBytes, IndexBuffer_Bit);
			commands->BindVertexBuffer(cmd, vertices, 0);
			commands->BindIndexBuffer(cmd, indices, 0, true);
			commands->BindMaterial(cmd, material);
			commands->BindShaderBindings(cmd, material, { material->GetBindings() });
			const auto display = ImGui::GetIO().DisplaySize;
			const glm::vec4 transform(2.0f / display.x, 2.0f / display.y, -1, -1);
			commands->PushConstants(cmd, material, sizeof(transform), &transform);
			const auto size = App::GetMainWindow()->GetRenderArea();
			for (uint32_t i = 0; i < data->drawCount; ++i)
			{
				const auto& draw = data->draws[i];
				commands->SetViewport(cmd, 0, 0, size.x, size.y, { draw.x, draw.y }, { draw.width, draw.height }, 0, 1);
				commands->DrawIndexed(cmd, draw.count, 1, draw.first, draw.vertex, 0);
			}
		}
	};
	TRefPtr<OverlayCommands> overlay;

	struct CameraGraph
	{
		RHIFrameGraphPtr graph;
		std::string key;
		glm::ivec2 size{};
	};
	Package package;
	YAML::Node definitions;
	Settings::EGraphicsQuality quality;
	TVector<CameraGraph> cameras;
	RHISceneViewPtr view;
	uint64_t generation = 0;

	WebGPUGraphicsDriver& Driver()
	{
		return *static_cast<WebGPUGraphicsDriver*>(Renderer::GetDriver().GetRawPtr());
	}

	FrameGraphAsset Parse(const YAML::Node& node, const Settings::GraphicsExtent& output)
	{
		FrameGraphAsset asset;
		asset.Deserialize(node, output, App::GetActiveGraphicsSettings().GetResolutionFactor(output));
		asset.m_nodes.RemoveAll([](const auto& pass)
		{
			return pass.m_name == "GlobalIlluminationResolve" || pass.m_name == "EditorReadback" ||
				pass.m_name == "CopyTextureToRam" || pass.m_name == "CPUPathTracerNode";
		});
		return asset;
	}

	void PrepareGraph(uint32_t index, const CameraData& camera, glm::ivec2 size)
	{
		auto& cached = cameras[index];
		const auto id = camera.GetRendererConfig();
		std::string key = id ? id.ToString() : "default";
		std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return char(std::tolower(c)); });
		const Settings::GraphicsExtent output{ uint32_t(size.x), uint32_t(size.y) };
		const auto& profile = App::GetActiveGraphicsSettings();
		const auto extent = profile.GetRenderExtent(output);
		view->m_cameraRenderExtents[index] = glm::ivec2(extent.m_width, extent.m_height);
		if (cached.graph && cached.size == size && cached.key == key)
		{
			return;
		}
		if (!definitions[key])
		{
			throw std::runtime_error("Camera renderer is missing from the package: " + key);
		}
		auto asset = Parse(definitions[key], output);
		auto graph = RHIFrameGraphPtr::Make();
		graph->SetCameraOutputExtent(output);
		graph->SetCameraQuality(quality, profile);
		package.BuildGraph(*graph, asset, key);
		cached = { graph, key, size };
		++generation;
	}

	void DrawCamera(const Frame& frame, uint32_t index, RHIRenderTargetPtr output, const RHIFencePtr& completion = {})
	{
		auto& graph = cameras[index].graph;
		auto& driver = Driver();
		graph->SetRenderTarget("BackBuffer"_h, output);
		if (auto node = graph->GetGraphNode("Sky"_h).DynamicCast<SkyNode>())
		{
			auto sky = frame.world.GetECS<LightingECS>()->GetSky();
			node->SetSkyParams(sky ? sky->GetSkyParameters() : SkyParameters{}, sky ? sky->GetSolarMinute() : -1);
		}
		for (auto& task : graph->Prepare(view, index))
		{
			task->Run();
		}
		TVector<RHICommandListPtr> transfers, graphics;
		RHISemaphorePtr wait;
		if (!graph->Process(view, transfers, graphics, {}, wait, false, index))
		{
			throw std::runtime_error("Frame graph execution failed.");
		}
		for (const auto& transfer : transfers)
		{
			if (!Renderer::GetDriver()->SubmitCommandList(transfer))
			{
				throw std::runtime_error("WebGPU rejected a transfer.");
			}
		}
		const auto result = completion && graph->HasPresentationIntent() ?
			driver.PresentFrame(frame.time, graphics, {}, completion) : driver.SubmitFrameWithoutPresent(graphics, {}, completion);
		if (!result.m_bSubmitted)
		{
			throw std::runtime_error("WebGPU rejected the frame.");
		}
	}
}

void Web::SetRenderers(const YAML::Node& renderers, Settings::EGraphicsQuality preset)
{
	quality = preset;
	definitions = renderers;
	auto* factory = App::GetSubmodule<FrameGraphBuilder>();
	for (const auto& entry : definitions)
	{
		const auto parsed = Parse(entry.second, { 1280, 720 });
		for (const auto& pass : parsed.m_nodes)
		{
			if (!factory->CreateNode(StringHash::Runtime(pass.m_name)))
			{
				throw std::runtime_error("Unsupported WebGPU frame graph node " + pass.m_name);
			}
		}
	}
}

void Web::Initialize(World& world, const uint8_t* data, size_t length, const uint8_t* geometry, size_t bytes,
	const uint8_t* clouds, size_t cloudBytes)
{
	const auto samples = App::GetActiveGraphicsSettings().m_msaaSamples > 1 ? EMsaaSamples::Samples_4 : EMsaaSamples::Samples_1;
	App::AddSubmodule(TSubmodule<Renderer>::Make(App::GetMainWindowPlatform(), samples, false));
	const auto config = Json::parse(data, data + length);
	ShaderCompiler::Source::Get().LoadPackage(config.at("programs"), world.GetAllocator());
	AssetRegistry::Source::Get().InitializeTextures();
	package.Load(config.at("manifest"), geometry, bytes, clouds, cloudBytes);
	view = RHISceneViewPtr::Make();
}

extern "C" EMSCRIPTEN_KEEPALIVE bool SailorCanRender()
{
	return Driver().CanSubmit();
}

void TextureImporter::CollectGarbage()
{
	CollectPendingUnloads();
	m_textureSamplersCurrentIndex = package.GetSamplerCount();
	if (m_streaming && m_streaming->m_bSampled)
	{
		package.Stream(*m_streaming);
		m_streaming->m_bSampled = false;
	}
	m_textureAssetBytes.store(package.GetTextureBytes(), std::memory_order_relaxed);
}

void Web::Render(const Frame& frame)
{
	auto& driver = Driver();
	const auto size = App::GetMainWindow()->GetRenderArea();
	driver.Resize(size);
	package.Publish(frame);
	auto* meshes = frame.world.GetECS<StaticMeshRendererECS>();
	view->m_world = &frame.world;
	view->m_bGlobalIlluminationEnabled = false;
	view->m_currentTime = frame.world.GetTime();
	view->m_deltaTime = frame.time.GetDeltaTime();
	frame.world.GetECS<CameraECS>()->CopyCameraData(view);
	cameras.Resize(view->m_cameras.Num());
	view->m_cameraRenderExtents.Resize(view->m_cameras.Num());
	uint32_t main = UINT32_MAX;
	for (uint32_t i = 0; i < view->m_cameras.Num(); ++i)
	{
		const auto& camera = view->m_cameras[i];
		const auto target = camera.GetRenderTarget();
		if (!target && main == UINT32_MAX)
		{
			main = i;
		}
		PrepareGraph(i, camera, target ? glm::ivec2(target->GetWidth(), target->GetHeight()) : size);
	}
	if (main == UINT32_MAX)
	{
		throw std::runtime_error("No display camera.");
	}
	uint32_t flight;
	bool acquired;
	if (!driver.BeginRenderSubmission(flight, acquired, true))
	{
		throw std::runtime_error("Cannot acquire a WebGPU flight slot.");
	}
	auto* renderer = App::GetSubmodule<Renderer>();
	auto context = renderer->BeginSubmission(frame.world.GetCurrentFrame(), flight,
		RHIMaterial::GetGlobalPublishedVersionRevision(), generation);
	meshes->CopySceneView(view);
	renderer->PrepareSceneView(view, context);
	frame.world.GetECS<AnimationECS>()->FillAnimationData(view);
	const auto probes = frame.world.GetECS<ReflectionsECS>()->GetRenderState();
	auto& source = cameras[main].graph;
	probes->Poll(source);
	view->m_reflections = probes->GetSnapshot();
	const uint32_t firstCapture = view->m_cameras.Num();
	auto captures = probes->Capture(view);
	view->m_firstShadowCamera = captures.IsEmpty() ? (main + 1) % firstCapture : firstCapture;
	frame.world.GetECS<LightingECS>()->FillLightingData(view, 0);
	view->PrepareSnapshots();
	for (size_t i = captures.Num(); i > 0; --i)
	{
		captures[i - 1]->ExtractSnapshots(view);
	}
	App::GetSubmodule<TextureImporter>()->UpdateStreamingDemand(*view);
	RHISemaphorePtr chain;
	for (auto& capture : captures)
	{
		for (auto& task : capture->Prepare(source, context))
		{
			task->Run();
		}
		if (!capture->Submit(chain))
		{
			throw std::runtime_error("Reflection probe capture failed.");
		}
	}
	if (frame.ui && cameras[main].graph->GetGraphNode("RenderImGui"_h))
	{
		if (!overlay)
		{
			overlay = TRefPtr<OverlayCommands>::Make();
		}
		overlay->data = frame.ui;
		view->m_snapshots[main].m_drawImGui = Tasks::TaskPtr<RHICommandListPtr>::Make(RHICommandListPtr(overlay));
	}
	for (uint32_t pass = 1; pass < view->m_cameras.Num(); ++pass)
	{
		const uint32_t i = (main + pass) % view->m_cameras.Num();
		if (const auto target = view->m_cameras[i].GetResolvedRenderTarget().DynamicCast<RHIRenderTarget>())
		{
			DrawCamera(frame, i, target);
		}
	}
	if (!driver.AcquireNextImage())
	{
		throw std::runtime_error("No WebGPU canvas texture.");
	}
	DrawCamera(frame, main, driver.GetBackBuffer(), context->GetOrCreateFrameCompletion());
	view->CompleteSubmissionResources(true);
	view->Clear();
	driver.CollectGarbage_RenderThread();
}

extern "C" EMSCRIPTEN_KEEPALIVE int SailorRequestMesh(uint32_t id)
{
	try
	{
		return package.Request(id) ? 1 : 0;
	}
	catch (const std::exception& error)
	{
		SAILOR_LOG_ERROR("Mesh request failed. %s", error.what());
		return -1;
	}
}

extern "C" EMSCRIPTEN_KEEPALIVE bool SailorMeshReady(uint32_t id, const uint8_t* bytes, size_t size)
{
	try
	{
		package.MeshReady(id, bytes, size);
		return true;
	}
	catch (const std::exception& error)
	{
		SAILOR_LOG_ERROR("Mesh upload failed. %s", error.what());
		return false;
	}
}

extern "C" EMSCRIPTEN_KEEPALIVE bool SailorImageReady(uint32_t id, uint32_t width, uint32_t height)
{
	try
	{
		package.ImageReady(id, width, height);
		return true;
	}
	catch (const std::exception& error)
	{
		SAILOR_LOG_ERROR("Image upload failed. %s", error.what());
		return false;
	}
}
