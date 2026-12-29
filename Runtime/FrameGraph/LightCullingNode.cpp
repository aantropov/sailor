#include "LightCullingNode.h"
#include "RHI/SceneView.h"
#include "RHI/CommandList.h"
#include "RHI/Renderer.h"
#include "RHI/Shader.h"
#include "RHI/Texture.h"
#include "RHI/RenderTarget.h"
#include "RHI/Surface.h"
#include "FrameGraph/RHIFrameGraph.h"
#include "AssetRegistry/AssetRegistry.h"

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::Framegraph;

void LightCullingNode::Process(RHIFrameGraphPtr frameGraph, RHI::RHICommandListPtr transferCommandList, RHI::RHICommandListPtr commandList, const RHI::RHISceneViewSnapshot& sceneView)
{
	SAILOR_PROFILE_FUNCTION();

	if (!sceneView.m_rhiLightsData)
	{
		return;
	}

	const bool useDepth = IsOptionEnabled("UseDepth"_h);
	if (!m_pComputeShader)
	{
		auto computeShaderInfo = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr("Shaders/ComputeLightCulling.shader");
		TVector<std::string> defines;
		if (!useDepth)
		{
			defines.Add("FRUSTUM_ONLY");
		}
		App::GetSubmodule<ShaderCompiler>()->LoadShader(computeShaderInfo->GetFileId(), m_pComputeShader, defines);
	}
	if (!m_pComputeShader || !m_pComputeShader->IsReady())
	{
		return;
	}

	RHITexturePtr linearDepthAttachment;
	if (useDepth)
	{
		linearDepthAttachment = GetResolvedAttachment("linearDepth"_h, frameGraph.GetRawPtr());
		if (!linearDepthAttachment)
		{
			const auto surface = frameGraph->GetSurface("LinearDepth"_h);
			linearDepthAttachment = surface ? surface->GetResolved() : frameGraph->GetRenderTarget("LinearDepth"_h);
		}
		if (!linearDepthAttachment)
		{
			return;
		}
	}

	auto resources = sceneView.m_submissionContext->GetOrAddFrameGraphResources<SubmissionResources>(
		this, sceneView.m_cameraIndex, 0u);
	auto& driver = Renderer::GetDriver();
	const glm::ivec2 extent = useDepth ? glm::ivec2(linearDepthAttachment->GetExtent()) : frameGraph->GetSceneRenderExtent();
	const size_t numTiles = static_cast<size_t>((extent.x - 1) / TileSize + 1) *
		((extent.y - 1) / TileSize + 1);
	if (resources->m_tileCapacity < numTiles)
	{
		resources->m_bindings = driver->CreateShaderBindings();
		driver->AddSsboToShaderBindings(resources->m_bindings, "culledLights"_h,
			sizeof(uint32_t) * numTiles * LightsPerTile, 1u, 0u, true);
		driver->AddSsboToShaderBindings(resources->m_bindings, "lightsGrid"_h,
			sizeof(uint32_t) * numTiles * 2u, 1u, 1u, true);
		resources->m_tileCapacity = numTiles;
		resources->m_publishedIndices.Clear();
		resources->m_uniformTileCount = 0u;
	}
	auto& bindings = resources->m_bindings;
	auto lightsBindings = sceneView.m_rhiLightsData;
	if (!resources->m_publishedIndices ||
		lightsBindings->GetOrAddShaderBinding("culledLights"_h) != resources->m_publishedIndices)
	{
		// Rebind after tile growth, a new lighting set, or another culling node.
		resources->m_publishedIndices = driver->AddShaderBinding(lightsBindings,
			bindings->GetOrAddShaderBinding("culledLights"_h), "culledLights"_h, 1u);
		driver->AddShaderBinding(lightsBindings,
			bindings->GetOrAddShaderBinding("lightsGrid"_h), "lightsGrid"_h, 2u);
	}
	if (useDepth && bindings->GetOrAddShaderBinding("linearDepth"_h)->GetTextureBinding() != linearDepthAttachment)
	{
		driver->AddSamplerToShaderBindings(bindings, "linearDepth"_h, linearDepthAttachment, 2u);
	}

	auto commands = App::GetSubmodule<RHI::Renderer>()->GetDriverCommands();
	std::array<uint32_t, LightsPerTile> uniformLightIndices{};
	uint32_t uniformLightCount = 0u;
	bool bUniformLights = sceneView.m_totalNumLights == 0u ||
		(sceneView.m_cpuLightsData && sceneView.m_cpuLightsData->Num() >= sceneView.m_totalNumLights);
	for (uint32_t index = 0u; bUniformLights && index < sceneView.m_totalNumLights; ++index)
	{
		const auto type = (*sceneView.m_cpuLightsData)[index].m_type;
		if (type == RHILightShaderData::InvalidType)
		{
			continue;
		}
		if (type != static_cast<uint32_t>(ELightType::Directional) || uniformLightCount == LightsPerTile)
		{
			bUniformLights = false;
			break;
		}
		uniformLightIndices[uniformLightCount++] = index;
	}
	if (bUniformLights)
	{
		if (resources->m_uniformTileCount < numTiles ||
			resources->m_uniformLightCount != uniformLightCount ||
			resources->m_uniformLightIndices != uniformLightIndices)
		{
			// Every tile can reference the same immutable list. Upload only when its
			// membership changes or the completed flight's output storage grows.
			TVector<glm::uvec2> grid;
			grid.Resize(numTiles);
			for (auto& tile : grid)
			{
				tile = glm::uvec2(0u, uniformLightCount);
			}
			commands->UpdateShaderBinding(transferCommandList,
				bindings->GetOrAddShaderBinding("lightsGrid"_h),
				grid.GetData(), grid.Num() * sizeof(glm::uvec2));
			if (uniformLightCount > 0u)
			{
				commands->UpdateShaderBinding(transferCommandList,
					bindings->GetOrAddShaderBinding("culledLights"_h),
					uniformLightIndices.data(), uniformLightCount * sizeof(uint32_t));
			}
			commands->MemoryBarrier(transferCommandList,
				static_cast<EAccessFlags>(EAccessBit::TransferWrite_Bit),
				static_cast<EAccessFlags>(EAccessBit::ShaderRead_Bit));
			resources->m_uniformLightIndices = uniformLightIndices;
			resources->m_uniformLightCount = uniformLightCount;
			resources->m_uniformTileCount = numTiles;
		}
		resources->m_bComplete = true;
		return;
	}
	// Local or overflowing lights overwrite the shared-list layout on the GPU.
	resources->m_uniformTileCount = 0u;
	commands->BeginDebugRegion(commandList, GetName(), DebugContext::Color_CmdCompute);

	if (RHIShaderPtr computeShader = m_pComputeShader->GetComputeShaderRHI())
	{
		PushConstants pushConstants{};

		pushConstants.m_invViewProjection = sceneView.m_camera->GetInvViewProjection();
		pushConstants.m_lightsNum = sceneView.m_totalNumLights;
		pushConstants.m_viewportSize = extent;
		pushConstants.m_numTiles = (extent - 1) / static_cast<int32_t>(TileSize) + 1;
		if (useDepth)
		{
			commands->ImageMemoryBarrierForComputeSampling(commandList, linearDepthAttachment);
		}
		const uint32_t beforeDispatch = commandList->GetNumRecordedCommands();
		commands->Dispatch(commandList, computeShader,
			pushConstants.m_numTiles.x, pushConstants.m_numTiles.y, 1,
			{ lightsBindings, bindings, sceneView.m_frameBindings },
			&pushConstants, sizeof(PushConstants));
		resources->m_bComplete = commandList->GetNumRecordedCommands() > beforeDispatch;

		commands->MemoryBarrier(commandList,
			static_cast<EAccessFlags>(EAccessBit::ShaderWrite_Bit),
			static_cast<EAccessFlags>(EAccessBit::ShaderRead_Bit));
	}

	commands->EndDebugRegion(commandList);
}

void LightCullingNode::Clear()
{
	m_pComputeShader.Clear();
}
