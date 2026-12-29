#include "EnvironmentNode.h"
#include "RHI/SceneView.h"
#include "RHI/Renderer.h"
#include "RHI/Shader.h"
#include "RHI/Surface.h"
#include "RHI/RenderTarget.h"
#include "RHI/Texture.h"
#include "RHI/Cubemap.h"
#include "RHI/CommandList.h"
#include "Engine/World.h"
#include "Engine/GameObject.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "FrameGraph/SkyNode.h"
#include "FrameGraph/EnvironmentSource.h"
#include "AssetRegistry/AssetRegistry.h"
#include "Tasks/Tasks.h"
#include <algorithm>
#include <bit>

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::Framegraph;

void EnvironmentNode::SelectEnvironmentMap(const SkyParameters& sky, int32_t solarMinute)
{
	// Use the actual solar elevation to keep the horizon in step with direct lighting.
	StringHash parameter = "EnvironmentMap"_h;
	if (solarMinute >= 0)
	{
		const float elevation = -sky.m_lightDirection.y;
		if (elevation < 0.0f)
		{
			parameter = "EnvironmentMapNight"_h;
		}
		else if (elevation < 0.34202014f) // sin(20 degrees)
		{
			parameter = solarMinute < 720 ? "EnvironmentMapMorning"_h : "EnvironmentMapEvening"_h;
		}
	}
	std::string_view path;
	if (parameter != "EnvironmentMap"_h && (!TryGetString(parameter, path) || path.empty()))
	{
		parameter = "EnvironmentMap"_h;
	}
	if (m_mapParameter != parameter)
	{
		m_mapParameter = parameter;
		MarkDirty();
	}
}

bool EnvironmentNode::TryRestoreEnvironment(RHIFrameGraphPtr frameGraph,
	const SkyEnvironmentKey& key, RHICubemapPtr rawCubemap)
{
	for (uint32_t index = 0u; index < m_numCachedEnvironments; ++index)
	{
		if (m_environmentCache[index].m_key == key)
		{
			CachedEnvironment entry = std::move(m_environmentCache[index]);
			for (uint32_t next = index + 1u; next < m_numCachedEnvironments; ++next)
			{
				m_environmentCache[next - 1u] = std::move(m_environmentCache[next]);
			}
			m_environmentCache[m_numCachedEnvironments - 1u] = std::move(entry);
			const EnvironmentMaps& maps = m_environmentCache[m_numCachedEnvironments - 1u].m_maps;
			frameGraph->SetSampler("g_rawEnvCubemap"_h, rawCubemap);
			frameGraph->SetSampler("g_envCubemap"_h, maps.m_specular);
			frameGraph->SetSampler("g_irradianceCubemap"_h, maps.m_irradiance);
			frameGraph->SetSampler("g_sheenEnvCubemap"_h, maps.m_sheen);
			return true;
		}
	}
	return false;
}

void EnvironmentNode::CacheEnvironment(const SkyEnvironmentKey& key, EnvironmentMaps maps)
{
	if (m_numCachedEnvironments == m_environmentCache.size())
	{
		for (uint32_t index = 1u; index < m_numCachedEnvironments; ++index)
		{
			m_environmentCache[index - 1u] = std::move(m_environmentCache[index]);
		}
	}
	else
	{
		++m_numCachedEnvironments;
	}
	m_environmentCache[m_numCachedEnvironments - 1u] = { key, std::move(maps) };
}

void EnvironmentNode::Process(RHIFrameGraphPtr frameGraph, RHI::RHICommandListPtr transferCommandList, RHI::RHICommandListPtr commandList, const RHI::RHISceneViewSnapshot& sceneView)
{
	SAILOR_PROFILE_FUNCTION();
	auto& driver = App::GetSubmodule<RHI::Renderer>()->GetDriver();
	auto commands = App::GetSubmodule<RHI::Renderer>()->GetDriverCommands();

	commands->BeginDebugRegion(commandList, GetName(), DebugContext::Color_CmdCompute);

	if (sceneView.m_rhiLightsData && m_localParameters.m_minEnabled.w != 0.0f)
	{
		// This view already bound the published maps; filtering below prepares the next view.
		commands->MemoryBarrier(transferCommandList, static_cast<EAccessFlags>(EAccessBit::TransferWrite_Bit),
			static_cast<EAccessFlags>(EAccessBit::TransferWrite_Bit));
		commands->UpdateShaderBinding(transferCommandList,
			sceneView.m_rhiLightsData->GetShaderBindings()["localReflection"_h],
			&m_localParameters, sizeof(m_localParameters), 0u);
	}

	SetTag("Environment"_h);

	const bool cacheSky = frameGraph->GetCameraQualityProfile().m_bCacheSkyEnvironmentMaps;
	if (!cacheSky && m_environmentUsesSky && m_numCachedEnvironments)
	{
		// The frame graph retains the active bundle when a camera drops its history.
		m_environmentCache = {};
		m_numCachedEnvironments = 0u;
	}

	if (!m_pComputeBrdfShader)
	{
		if (auto shaderInfo = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr("Shaders/ComputeBrdfLut.shader"))
		{
			App::GetSubmodule<ShaderCompiler>()->LoadShader(shaderInfo->GetFileId(), m_pComputeBrdfShader);
		}

		m_computeBrdfBindings = driver->CreateShaderBindings();
	}

	if (!m_pComputeIrradianceShader)
	{
		if (auto shaderInfo = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr("Shaders/ComputeIrradianceMap.shader"))
		{
			App::GetSubmodule<ShaderCompiler>()->LoadShader(shaderInfo->GetFileId(), m_pComputeIrradianceShader);
		}

		m_computeIrradianceBindings = driver->CreateShaderBindings();
	}

	const bool filterSheen = IsOptionEnabled("SheenFilter"_h);
	if (!m_filter.Prepare(false, filterSheen) || !m_pComputeBrdfShader || !m_pComputeBrdfShader->IsReady() ||
		!m_pComputeIrradianceShader || !m_pComputeIrradianceShader->IsReady())
	{
		commands->EndDebugRegion(commandList);
		return;
	}

	const RHI::ETextureUsageFlags usage = RHI::ETextureUsageBit::ColorAttachment_Bit |
		RHI::ETextureUsageBit::TextureTransferSrc_Bit |
		RHI::ETextureUsageBit::TextureTransferDst_Bit |
		RHI::ETextureUsageBit::Storage_Bit |
		RHI::ETextureUsageBit::Sampled_Bit;

	if (!m_brdfSampler)
	{
		m_brdfSampler = RHI::Renderer::GetDriver()->CreateRenderTarget(ivec2(BrdfLutSize, BrdfLutSize), 1,
			RHI::EFormat::R16G16B16A16_SFLOAT, RHI::ETextureFiltration::Linear,
			RHI::ETextureClamping::Clamp, usage);
		if (!m_brdfSampler || !driver->AddStorageImageToShaderBindings(m_computeBrdfBindings, "dst"_h, m_brdfSampler, 0))
		{
			m_brdfSampler.Clear();
			commands->EndDebugRegion(commandList);
			return;
		}

		commands->ImageMemoryBarrier(commandList, m_brdfSampler, EImageLayout::ShaderReadOnlyOptimal);
		m_brdfSampler->ForceSetDefaultLayout(EImageLayout::ShaderReadOnlyOptimal);

		RHI::Renderer::GetDriver()->SetDebugName(m_brdfSampler, "g_brdfSampler"_h);

		commands->BeginDebugRegion(commandList, "Generate Cook-Torrance BRDF 2D LUT for split-sum approximation"_h, DebugContext::Color_CmdCompute);
		commands->ImageMemoryBarrier(commandList, m_brdfSampler, EImageLayout::ComputeWrite);
		const uint32_t groups = EnvironmentGroupCount(BrdfLutSize);
		const uint32_t before = commandList->GetNumRecordedCommands();
		commands->Dispatch(commandList, m_pComputeBrdfShader->GetComputeShaderRHI(), groups, groups, 1u, { m_computeBrdfBindings });
		const bool recorded = before != commandList->GetNumRecordedCommands();
		commands->ImageMemoryBarrier(commandList, m_brdfSampler, EImageLayout::ShaderReadOnlyOptimal);
		commands->EndDebugRegion(commandList);
		if (!recorded)
		{
			m_brdfSampler.Clear();
			commands->EndDebugRegion(commandList);
			return;
		}
		frameGraph->SetSampler("g_brdfSampler"_h, m_brdfSampler);
	}

	ProcessLocalReflection(frameGraph);

	if (m_bIsDirty)
	{
		std::string environmentMap;
		TryGetString(m_mapParameter, environmentMap);
		uint32_t mapSize = EnvMapSize;
		if (m_floatParams.ContainsKey("CubemapSize"_h))
		{
			const float size = GetFloat("CubemapSize"_h);
			if (size >= 16.0f && size <= float(EnvMapSize))
			{
				mapSize = std::bit_floor(static_cast<uint32_t>(size));
			}
		}
		const uint32_t mapLevels = std::bit_width(mapSize);
		TRefPtr<SkyNode> skyNode;
		SkyParameters skyParameters;
		if (environmentMap.empty())
		{
			if (auto node = frameGraph->GetGraphNode("Sky"_h))
			{
				skyNode = node.DynamicCast<SkyNode>();
			}
			if (skyNode && !skyNode->GetEnvironmentSkyParams(skyParameters))
			{
				commands->EndDebugRegion(commandList);
				return;
			}
		}
		EnvironmentSource source;
		std::string diagnostic;
		if (!CaptureEnvironmentSource(environmentMap, skyNode ? &skyParameters : nullptr, source, diagnostic))
		{
			commands->EndDebugRegion(commandList);
			return;
		}
		if (source.m_type == EEnvironmentSource::Texture)
		{
			if (!m_envMapTexture || m_envMapTexture->GetFileId() != source.m_texture.m_fileId || !m_envMapTexture->IsReady())
			{
				App::GetSubmodule<TextureImporter>()->LoadTexture(source.m_texture.m_fileId, m_envMapTexture);
				commands->EndDebugRegion(commandList);
				return;
			}
		}
		else if (m_envMapTexture || (source.m_type == EEnvironmentSource::Sky && m_staticRawCubemap))
		{
			m_envMapTexture.Clear();
			m_authoredSource.Clear();
			m_staticRawCubemap.Clear();
			m_environmentCache = {};
			m_numCachedEnvironments = 0u;
		}

		RHI::RHICubemapPtr rawEnvCubemap{};
		RHI::RHITexturePtr authoredSource;

		if (m_envMapTexture)
		{
			if (!m_envMapTexture->IsReady())
			{
				commands->EndDebugRegion(commandList);
				return;
			}

			// Reload preserves the Texture object but publishes a new RHI image.
			authoredSource = m_envMapTexture->GetRHI();
			if (authoredSource == m_authoredSource && TryRestoreEnvironment(frameGraph, {}, m_staticRawCubemap))
			{
				m_environmentUsesSky = false;
				m_bIsDirty = false;
				commands->EndDebugRegion(commandList);
				return;
			}

			rawEnvCubemap = RHI::Renderer::GetDriver()->CreateCubemap(ivec2(mapSize),
				mapLevels,
				RHI::EFormat::R16G16B16A16_SFLOAT,
				RHI::ETextureFiltration::Linear,
				RHI::ETextureClamping::Clamp,
				usage);

			if (!rawEnvCubemap)
			{
				commands->EndDebugRegion(commandList);
				return;
			}
			commands->ImageMemoryBarrier(commandList, rawEnvCubemap, EImageLayout::ShaderReadOnlyOptimal);
			rawEnvCubemap->ForceSetDefaultLayout(EImageLayout::ShaderReadOnlyOptimal);

			RHI::Renderer::GetDriver()->SetDebugName(rawEnvCubemap, "rawEnvCubemap"_h);

			commands->BeginDebugRegion(commandList, "Generate Raw Env Cubemap from Equirect"_h, DebugContext::Color_CmdCompute);
			{
				commands->ImageMemoryBarrier(commandList, rawEnvCubemap, EImageLayout::ComputeWrite);
				if (!commands->ConvertEquirect2Cubemap(commandList, authoredSource, rawEnvCubemap))
				{
					commands->EndDebugRegion(commandList);
					commands->EndDebugRegion(commandList);
					return;
				}
				commands->ImageMemoryBarrier(commandList, rawEnvCubemap, EImageLayout::TransferDstOptimal);

				commands->GenerateMipMaps(commandList, rawEnvCubemap);
			}
			commands->EndDebugRegion(commandList);
		}
		else if (source.m_type == EEnvironmentSource::Constant)
		{
			if (m_staticRawCubemap && TryRestoreEnvironment(frameGraph, {}, m_staticRawCubemap))
			{
				m_environmentUsesSky = false;
				m_bIsDirty = false;
				commands->EndDebugRegion(commandList);
				return;
			}
			rawEnvCubemap = driver->CreateCubemap(ivec2(mapSize), mapLevels,
				EFormat::R16G16B16A16_SFLOAT, ETextureFiltration::Linear, ETextureClamping::Clamp, usage);
			if (!rawEnvCubemap)
			{
				commands->EndDebugRegion(commandList);
				return;
			}
			commands->ImageMemoryBarrier(commandList, rawEnvCubemap, EImageLayout::TransferDstOptimal);
			commands->ClearImage(commandList, rawEnvCubemap, glm::vec4(source.m_constant, 1.0f));
			commands->ImageMemoryBarrier(commandList, rawEnvCubemap, EImageLayout::ShaderReadOnlyOptimal);
			rawEnvCubemap->ForceSetDefaultLayout(EImageLayout::ShaderReadOnlyOptimal);
		}
		else if (auto g_skyCubemap = frameGraph->GetSampler("g_skyCubemap"_h).DynamicCast<RHICubemap>())
		{
			rawEnvCubemap = g_skyCubemap;
		}
		else
		{
			commands->EndDebugRegion(commandList);
			return;
		}

		const bool bUsesSky = source.m_type == EEnvironmentSource::Sky;
		const auto skyHash = bUsesSky ? source.m_sky.GetEnvironmentKey() : SkyEnvironmentKey{};
		if (bUsesSky && cacheSky && TryRestoreEnvironment(frameGraph, skyHash, rawEnvCubemap))
		{
			m_environmentUsesSky = true;
			m_environmentSkyParams = source.m_sky;
			m_bIsDirty = false;
			commands->EndDebugRegion(commandList);
			return;
		}

		EnvironmentMaps maps;
		auto& envCubemap = maps.m_specular;
		auto& irradianceCubemap = maps.m_irradiance;
		auto& sheenEnvCubemap = maps.m_sheen;

		const auto create = [&](RHICubemapPtr& map, StringHash name, uint32_t size, uint32_t levels)
		{
			map = driver->CreateCubemap(ivec2(size), levels, EFormat::R16G16B16A16_SFLOAT,
				ETextureFiltration::Linear, ETextureClamping::Clamp, usage);
			if (!map)
			{
				return false;
			}
			driver->SetDebugName(map, name);
			return true;
		};
		if (!create(envCubemap, "g_envCubemap"_h, mapSize, mapLevels) ||
			!create(irradianceCubemap, "g_irradianceCubemap"_h, IrradianceMapSize, 1u) ||
			(filterSheen && !create(sheenEnvCubemap, "g_sheenEnvCubemap"_h, SheenEnvMapSize, SheenEnvMapLevels)))
		{
			commands->EndDebugRegion(commandList);
			return;
		}

		if (!driver->AddSamplerToShaderBindings(m_computeIrradianceBindings, "envMap"_h, envCubemap, 0) ||
			!driver->AddStorageImageToShaderBindings(m_computeIrradianceBindings, "irradianceMap"_h, irradianceCubemap, 1) ||
			!m_filter.Record(commandList, rawEnvCubemap, envCubemap, sheenEnvCubemap))
		{
			commands->EndDebugRegion(commandList);
			return;
		}
		if (!filterSheen)
		{
			sheenEnvCubemap = envCubemap;
		}
		sheenEnvCubemap->ForceSetDefaultLayout(EImageLayout::ShaderReadOnlyOptimal);

		commands->BeginDebugRegion(commandList, "Compute diffuse irradiance cubemap"_h, DebugContext::Color_CmdCompute);
		commands->ImageMemoryBarrier(commandList, irradianceCubemap, EImageLayout::ComputeWrite);
		m_computeIrradianceBindings->RecalculateCompatibility();
		const uint32_t groups = EnvironmentGroupCount(IrradianceMapSize);
		const uint32_t before = commandList->GetNumRecordedCommands();
		commands->Dispatch(commandList, m_pComputeIrradianceShader->GetComputeShaderRHI(),
			groups, groups, 6u, { m_computeIrradianceBindings });
		const bool recorded = before != commandList->GetNumRecordedCommands();
		commands->ImageMemoryBarrier(commandList, irradianceCubemap, EImageLayout::ShaderReadOnlyOptimal);
		irradianceCubemap->ForceSetDefaultLayout(EImageLayout::ShaderReadOnlyOptimal);
		commands->EndDebugRegion(commandList);
		if (!recorded)
		{
			commands->EndDebugRegion(commandList);
			return;
		}

		const bool firstEnvironment = !m_environmentUsesSky && !m_staticRawCubemap;
		frameGraph->SetSampler("g_rawEnvCubemap"_h, rawEnvCubemap);
		frameGraph->SetSampler("g_envCubemap"_h, envCubemap);
		frameGraph->SetSampler("g_irradianceCubemap"_h, irradianceCubemap);
		frameGraph->SetSampler("g_sheenEnvCubemap"_h, sheenEnvCubemap);
		// A fresh graph prepared this view before it had any environment maps.
		// Bind the first complete set before RenderScene, preserving the light grid.
		if (firstEnvironment && sceneView.m_submissionContext && sceneView.m_rhiLightsData)
		{
			auto bindings = sceneView.m_rhiLightsData;
			frameGraph->BindEnvironmentSamplers(bindings, sceneView);
			bindings->RecalculateCompatibility();
		}
		m_environmentUsesSky = bUsesSky;
		if (bUsesSky) m_environmentSkyParams = source.m_sky;
		if (source.m_type != EEnvironmentSource::Sky)
		{
			// Authored revisions replace the previous bundle; sky states retain their LRU.
			m_environmentCache = {};
			m_numCachedEnvironments = 0;
			m_authoredSource = std::move(authoredSource);
			m_staticRawCubemap = rawEnvCubemap;
		}
		if (!bUsesSky || cacheSky)
		{
			CacheEnvironment(skyHash, std::move(maps));
		}
		m_bIsDirty = false;
	}

	commands->EndDebugRegion(commandList);
}

void EnvironmentNode::Clear()
{
	InvalidateLocalReflection(UINT64_MAX);
}

bool EnvironmentNode::SetLocalReflection(LocalReflectionCubemap capture)
{
	if (!capture.IsValid() || capture.m_generation <= m_localReflectionGeneration.load())
	{
		return false;
	}
	capture.m_parameters.m_minEnabled.w = 1.0f;
	Tasks::CreateTask("Update local reflection"_h,
		[node = TRefPtr<EnvironmentNode>(this), source = TSharedPtr<const LocalReflectionCubemap>::Make(std::move(capture))]() mutable
		{
			if (source->m_generation <= node->m_localReflectionGeneration.load() ||
				(node->m_localReflection && source->m_generation <= node->m_localReflection->m_generation))
			{
				return;
			}
			node->m_localReflection = std::move(source);
			node->m_bLocalReflectionDirty = true;
		}, EThreadType::Render)->Run();
	return true;
}

void EnvironmentNode::ResetLocalReflection(uint64_t maximumGeneration)
{
	Tasks::CreateTask("Reset local reflection"_h, [node = TRefPtr<EnvironmentNode>(this), maximumGeneration]() mutable
		{
			node->InvalidateLocalReflection(maximumGeneration);
		}, EThreadType::Render)->Run();
}

void EnvironmentNode::InvalidateLocalReflection(uint64_t maximumGeneration)
{
	if (m_localReflection && m_localReflection->m_generation <= maximumGeneration)
	{
		m_localReflection.Clear();
	}
	if (m_localFiltering.m_source && m_localFiltering.m_source->m_generation <= maximumGeneration)
	{
		m_localFiltering = {};
	}
	if (m_localReflectionGeneration.load() <= maximumGeneration)
	{
		m_localParameters = {};
		m_bLocalReflectionDirty = true;
		m_bLocalReflectionResetPending = true;
		m_localReflectionReady.store(false);
		m_localReflectionGeneration.store(0u);
	}
}

void EnvironmentNode::CompleteLocalReflection(RHIFrameGraphPtr frameGraph)
{
	if (!m_localFiltering.m_completion)
	{
		return;
	}
	const EFenceStatus status = m_localFiltering.m_completion->GetStatus();
	if (status == EFenceStatus::Pending)
	{
		return;
	}
	if (status == EFenceStatus::Finished && m_localFiltering.m_source == m_localReflection)
	{
		frameGraph->SetSampler("g_localEnvCubemap"_h, m_localFiltering.m_specular);
		frameGraph->SetSampler("g_localSheenEnvCubemap"_h, m_localFiltering.m_sheen);
		m_localParameters = m_localReflection->m_parameters;
		m_localReflectionGeneration.store(m_localReflection->m_generation);
		m_localReflectionReady.store(true);
		m_localReflection.Clear();
		m_bLocalReflectionDirty = false;
	}
	m_localFiltering = {};
}

void EnvironmentNode::ProcessLocalReflection(RHIFrameGraphPtr frameGraph)
{
	if (m_bLocalReflectionResetPending)
	{
		frameGraph->SetSampler("g_localEnvCubemap"_h, {});
		frameGraph->SetSampler("g_localSheenEnvCubemap"_h, {});
		m_bLocalReflectionResetPending = false;
	}
	CompleteLocalReflection(frameGraph);
	if (!m_bLocalReflectionDirty || m_localFiltering.m_completion)
	{
		return;
	}
	if (!m_localReflection)
	{
		frameGraph->SetSampler("g_localEnvCubemap"_h, {});
		frameGraph->SetSampler("g_localSheenEnvCubemap"_h, {});
		m_bLocalReflectionDirty = false;
		return;
	}
	auto& driver = RHI::Renderer::GetDriver();
	auto commands = App::GetSubmodule<RHI::Renderer>()->GetDriverCommands();
	constexpr uint32_t size = 128u, levels = 8u;
	const ETextureUsageFlags usage = ETextureUsageBit::TextureTransferSrc_Bit |
		ETextureUsageBit::TextureTransferDst_Bit | ETextureUsageBit::Storage_Bit | ETextureUsageBit::Sampled_Bit;
	const auto createCube = [&]()
	{
		return driver->CreateCubemap(glm::ivec2(size), levels, EFormat::R16G16B16A16_SFLOAT,
			ETextureFiltration::Linear, ETextureClamping::Clamp, usage);
	};
	auto specular = createCube();
	if (!specular)
	{
		return;
	}
	auto sheen = createCube();
	if (!sheen)
	{
		return;
	}
	const auto raw = m_localReflection->m_cubemap;
	auto commandList = driver->CreateCommandList(false, ECommandListQueue::Graphics);
	if (!commandList)
	{
		return;
	}
	driver->SetDebugName(commandList, "Local reflection filtering"_h);
	commands->BeginCommandList(commandList, true);
	commands->BeginDebugRegion(commandList, "Local scene reflection"_h, DebugContext::Color_CmdCompute);
	const bool bFiltered = m_filter.Record(commandList, raw, specular, sheen);
	commands->ImageMemoryBarrier(commandList, raw, raw->GetDefaultLayout());
	commands->EndDebugRegion(commandList);
	commands->EndCommandList(commandList);
	if (!bFiltered)
	{
		return;
	}
	auto completion = RHIFencePtr::Make();
	if (driver->SubmitCommandList(commandList, completion))
	{
		// Recording or accepting a submission is not completion. Keep the current
		// maps and box parameters until this independent filter fence has finished.
		m_localFiltering = { m_localReflection, std::move(specular), std::move(sheen), std::move(completion) };
	}
}
