#include "BloomNode.h"
#include "RHI/SceneView.h"
#include "RHI/Renderer.h"
#include "RHI/Shader.h"
#include "RHI/Surface.h"
#include "RHI/RenderTarget.h"
#include "RHI/Texture.h"
#include "Engine/World.h"
#include "Engine/GameObject.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "AssetRegistry/AssetRegistry.h"

#include <algorithm>

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::Framegraph;

void BloomNode::Process(RHIFrameGraphPtr frameGraph, RHI::RHICommandListPtr transferCommandList, RHI::RHICommandListPtr commandList, const RHI::RHISceneViewSnapshot& sceneView)
{
	SAILOR_PROFILE_FUNCTION();

	auto& driver = App::GetSubmodule<RHI::Renderer>()->GetDriver();
	auto commands = App::GetSubmodule<RHI::Renderer>()->GetDriverCommands();

	RHI::RHIRenderTargetPtr bloomRenderTarget = GetResolvedAttachment("bloom"_h, frameGraph.GetRawPtr()).DynamicCast<RHIRenderTarget>();
	RHI::RHITexturePtr averageLuminance = GetResolvedAttachment("averageLuminanceSampler"_h, frameGraph.GetRawPtr());

	if (!m_pComputeDownscaleShader)
	{
		if (auto shaderInfo = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr("Shaders/ComputeBloomDownscale.shader"))
		{
			App::GetSubmodule<ShaderCompiler>()->LoadShader(shaderInfo->GetFileId(), m_pComputeDownscaleShader);
		}
	}

	if (!m_pComputeUpscaleShader)
	{
		if (auto shaderInfo = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr("Shaders/ComputeBloomUpscale.shader"))
		{
			App::GetSubmodule<ShaderCompiler>()->LoadShader(shaderInfo->GetFileId(), m_pComputeUpscaleShader);
		}
	}

	if (!m_pComputeUpscaleShader || !m_pComputeDownscaleShader ||
		!m_pComputeUpscaleShader->IsReady() || !m_pComputeDownscaleShader->IsReady() ||
		!bloomRenderTarget || bloomRenderTarget->GetMipLevels() < 2 ||
		!averageLuminance)
	{
		return;
	}

	const auto lensDirtTexture = frameGraph->GetSampler("g_lensDirtSampler"_h);
	if (m_bloomTarget != bloomRenderTarget || m_averageLuminance != averageLuminance || m_lensDirt != lensDirtTexture)
	{
		m_computeDownscaleBindings.Clear();
		m_computeUpscaleBindings.Clear();
		m_bloomTarget = bloomRenderTarget;
		m_averageLuminance = averageLuminance;
		m_lensDirt = lensDirtTexture;
	}

	commands->BeginDebugRegion(commandList, GetName(), DebugContext::Color_CmdCompute);

	const size_t numMipBindings = bloomRenderTarget->GetMipLevels() - 1;
	const uint32_t lastSourceMip = IsOptionEnabled("Composite"_h) ? 1u : 2u;

	if (m_computeUpscaleBindings.Num() == 0)
	{
		m_computeUpscaleBindings.Resize(bloomRenderTarget->GetMipLevels());
#if defined(SAILOR_WEBGPU)
		// Portable WGSL cannot read and write the same rgba16float storage subresource.
		m_upscaleSource = driver->CreateRenderTarget(bloomRenderTarget->GetExtent(), numMipBindings,
			bloomRenderTarget->GetFormat(), ETextureFiltration::Nearest, ETextureClamping::Clamp,
			Storage_Bit | TextureTransferDst_Bit);
#endif

		for (uint32_t i = (uint32_t)bloomRenderTarget->GetMipLevels() - 1; i >= lastSourceMip; --i)
		{
			auto readMipLevel = bloomRenderTarget->GetMipLayer(i);
			auto writeMipLevel = bloomRenderTarget->GetMipLayer(i - 1);

			m_computeUpscaleBindings[i] = driver->CreateShaderBindings();
			driver->AddSamplerToShaderBindings(m_computeUpscaleBindings[i], "u_dirt_texture"_h, lensDirtTexture, 2);
			driver->AddSamplerToShaderBindings(m_computeUpscaleBindings[i], "u_average_luminance"_h, averageLuminance, 3);

			driver->AddStorageImageToShaderBindings(m_computeUpscaleBindings[i], "u_input_texture"_h, readMipLevel, 0);
			driver->AddStorageImageToShaderBindings(m_computeUpscaleBindings[i], "u_output_image"_h, writeMipLevel, 1);
#if defined(SAILOR_WEBGPU)
			driver->AddStorageImageToShaderBindings(m_computeUpscaleBindings[i], "u_current_image"_h, m_upscaleSource->GetMipLayer(i - 1), 4);
#endif
		}
	}

	if (m_computeDownscaleBindings.Num() == 0)
	{
		m_computeDownscaleBindings.Resize(numMipBindings);

		for (uint32_t i = 0; i < bloomRenderTarget->GetMipLevels() - 1; ++i)
		{
			auto readMipLevel = bloomRenderTarget->GetMipLayer(i);
			auto writeMipLevel = bloomRenderTarget->GetMipLayer(i + 1);

			m_computeDownscaleBindings[i] = driver->CreateShaderBindings();
			driver->AddStorageImageToShaderBindings(m_computeDownscaleBindings[i], "u_input_texture"_h, readMipLevel, 0);
			driver->AddStorageImageToShaderBindings(m_computeDownscaleBindings[i], "u_output_image"_h, writeMipLevel, 1);
			driver->AddSamplerToShaderBindings(m_computeDownscaleBindings[i], "u_average_luminance"_h, averageLuminance, 2);
		}
	}

	const glm::vec4 threshold = GetVec4("threshold"_h);
	const glm::vec4 knee = GetVec4("knee"_h);
	const float softKnee = (std::max)(knee.x, 0.0001f);

	PushConstantsDownscale downscaleParams{};
	downscaleParams.m_threshold = glm::vec4(
		threshold.x,
		threshold.x - softKnee,
		2.0f * softKnee,
		0.25f / softKnee);

	commands->ImageMemoryBarrier(commandList, bloomRenderTarget, EImageLayout::General);
	commands->ImageMemoryBarrier(commandList, averageLuminance, EImageLayout::ShaderReadOnlyOptimal);

	// Bloom Downscale
	for (uint32_t i = 0; i < bloomRenderTarget->GetMipLevels() - 1; ++i)
	{
		downscaleParams.m_bIsThresholdEnabled = i == 0;

		auto readMipLevel = bloomRenderTarget->GetMipLayer(i);
		auto writeMipLevel = bloomRenderTarget->GetMipLayer(i + 1);

		const glm::uvec2 mipSize = glm::uvec2(writeMipLevel->GetExtent().x, writeMipLevel->GetExtent().y);

		commands->ImageMemoryBarrier(commandList, readMipLevel, EImageLayout::ComputeRead);
		commands->ImageMemoryBarrier(commandList, writeMipLevel,EImageLayout::ComputeWrite);

		commands->Dispatch(commandList, m_pComputeDownscaleShader->GetComputeShaderRHI(),
			(uint32_t)glm::ceil(float(mipSize.x) / 8),
			(uint32_t)glm::ceil(float(mipSize.y) / 8),
			1u,
			{ m_computeDownscaleBindings[i] },
			&downscaleParams, sizeof(PushConstantsDownscale));
	}

	PushConstantsUpscale upscaleParams{};
	if (lastSourceMip == 1u)
	{
		upscaleParams.m_bloomIntensity = GetVec4("bloomIntensity"_h).x;
		upscaleParams.m_dirtIntensity = GetVec4("dirtIntensity"_h).x;
	}
	upscaleParams.m_scatter = (std::clamp)(
		GetVec4("scatter"_h).x,
		0.0f,
		1.0f);

	// Bloom Upscale
	for (uint32_t i = (uint32_t)bloomRenderTarget->GetMipLevels() - 1; i >= lastSourceMip; --i)
	{
		auto readMipLevel = bloomRenderTarget->GetMipLayer(i);
		auto writeMipLevel = bloomRenderTarget->GetMipLayer(i - 1);

		const glm::uvec2 mipSize = glm::uvec2(writeMipLevel->GetExtent().x, writeMipLevel->GetExtent().y);

		upscaleParams.m_mipLevel = i;
#if defined(SAILOR_WEBGPU)
		const glm::ivec4 area(0, 0, mipSize.x, mipSize.y);
		commands->BlitImage(commandList, writeMipLevel, m_upscaleSource->GetMipLayer(i - 1), area, area);
#endif

		commands->ImageMemoryBarrier(commandList, readMipLevel, EImageLayout::ComputeRead);
		commands->ImageMemoryBarrier(commandList, writeMipLevel, EImageLayout::ComputeWrite);

		commands->Dispatch(commandList, m_pComputeUpscaleShader->GetComputeShaderRHI(),
			(uint32_t)(glm::ceil(float(mipSize.x) / 8)),
			(uint32_t)(glm::ceil(float(mipSize.y) / 8)),
			1u,
			{ m_computeUpscaleBindings[i] },
			&upscaleParams, sizeof(PushConstantsUpscale));
	}

	commands->EndDebugRegion(commandList);
}

void BloomNode::Clear()
{
	m_pComputeDownscaleShader.Clear();
	m_pComputeUpscaleShader.Clear();
	m_computeDownscaleBindings.Clear();
	m_computeUpscaleBindings.Clear();
#if defined(SAILOR_WEBGPU)
	m_upscaleSource.Clear();
#endif
	m_bloomTarget.Clear();
	m_averageLuminance.Clear();
	m_lensDirt.Clear();
}
