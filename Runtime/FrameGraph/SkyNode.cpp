#include "SkyNode.h"
#include "RHI/SceneView.h"
#include "RHI/Renderer.h"
#include "Settings/GraphicsSettings.h"
#include "RHI/Shader.h"
#include "RHI/Surface.h"
#include "RHI/RenderTarget.h"
#include "RHI/Cubemap.h"
#include "RHI/Texture.h"
#include "RHI/VertexDescription.h"
#include "Engine/World.h"
#include "Engine/GameObject.h"
#include "Math/Math.h"
#include "Math/Noise.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "AssetRegistry/AssetRegistry.h"
#include "EnvironmentNode.h"
#include <glm/gtx/quaternion.hpp>
#include <cmath>
#include <cstring>

using namespace Sailor;
using namespace Sailor::RHI;
using namespace Sailor::Framegraph;

SkyNode::StarsMeshData SkyNode::ParseStarsMesh(const std::string& temperatures,
	const TVector<uint8_t>& starCatalogueData)
{
	glm::vec3 rgbTemperatures[s_numRgbTemperatures]{};
	const auto colors = YAML::Load(temperatures)["colors"];
	for (const auto& row : colors)
	{
		const uint32_t index = (row[0].as<uint32_t>() - s_minRgbTemperature) / s_rgbTemperatureStep;
		rgbTemperatures[index] = vec3(row[5].as<float>(), row[6].as<float>(), row[7].as<float>());
	}

	BrighStarCatalogue_Header header;
	std::memcpy(&header, starCatalogueData.GetData(), sizeof(header));
	// The count is negative in the bundled J2000 catalogue.
	const uint32_t starCount = std::abs(header.m_starCount);

	TVector<VertexP3C4> vertices(starCount);
	TVector<uint32_t> indices(starCount);
	for (uint32_t i = 0; i < starCount; ++i)
	{
		BrighStarCatalogue_Entry entry;
		std::memcpy(&entry, starCatalogueData.GetData() + sizeof(header) + i * sizeof(entry), sizeof(entry));
		vertices[i].m_position = Utils::ConvertToEuclidean((float)entry.m_SRA0, (float)entry.m_SDEC0, 1.0f);
		// Every five visual magnitudes correspond to a factor of 100 in flux.
		const float magnitude = entry.m_mag * 0.01f;
		const float relativeFlux = std::pow(10.0f, -0.4f * (magnitude - 2.0f));

		// BSC5 also contains blanks and nonnumeric spectral suffixes.
		vec3 color(1.0f);
		if (entry.m_IS[0] >= 'A' && entry.m_IS[0] <= 'Y' && entry.m_IS[1] >= '0' && entry.m_IS[1] <= '9')
		{
			const uint32_t temperature = glm::clamp(MorganKeenanToTemperature(entry.m_IS[0], entry.m_IS[1]),
				s_minRgbTemperature, s_maxRgbTemperature);
			color = rgbTemperatures[(temperature - s_minRgbTemperature) / s_rgbTemperatureStep];
		}
		vertices[i].m_color = vec4(pow(color.x, 1 / 2.2f), pow(color.y, 1 / 2.2f), pow(color.z, 1 / 2.2f), relativeFlux);
		indices[i] = i;
	}
	return { std::move(vertices), std::move(indices) };
}

Tasks::TaskPtr<RHI::RHIMeshPtr, SkyNode::StarsMeshData> SkyNode::CreateStarsMesh()
{
	auto task = Tasks::CreateTaskWithResult<StarsMeshData>("Parse Stars Mesh"_h,
		[]() -> StarsMeshData
		{
			auto assetRegistry = App::GetSubmodule<AssetRegistry>();
			std::string temperatures;
			TVector<uint8_t> starCatalogueData;
			if (!assetRegistry->ReadContentText("StarsColor.yaml", temperatures) ||
				!assetRegistry->ReadContentBinary("BSC5", starCatalogueData))
			{
				return {};
			}
			return ParseStarsMesh(temperatures, starCatalogueData);
		})->Then<RHI::RHIMeshPtr>([](const StarsMeshData& data) -> RHIMeshPtr
			{
				if (data.m_first.IsEmpty())
				{
					return {};
				}
				auto& driver = RHI::Renderer::GetDriver();
				RHI::RHIMeshPtr mesh = driver->CreateMesh();
				mesh->m_vertexDescription = driver->GetOrAddVertexDescription<RHI::VertexP3C4>();
				mesh->m_bounds = Math::AABB(vec3(0), vec3(1));
				driver->UpdateMesh(mesh, data.m_first.GetData(), sizeof(VertexP3C4) * data.m_first.Num(),
					data.m_second.GetData(), sizeof(uint32_t) * data.m_second.Num());
				return mesh;
			}, "Create Stars Mesh"_h, EThreadType::RHI);
	task->Run();
	return task;
}

void SkyNode::SetSkyParams(const SkyParameters& skyParams, int32_t solarMinute)
{
	// Compare against the last capture, so small steps accumulate and crossing
	// midnight does not trigger a refresh. Radiance changes always invalidate IBL.
	const bool capturing = m_environmentCaptureStep <= EnvCubemapFaceCount;
	const auto anchor = (m_bEnvironmentReady || capturing ? m_capturedEnvironmentParams : m_skyParams).GetEnvironmentKey();
	const auto next = skyParams.GetEnvironmentKey();
	solarMinute = solarMinute >= 0 ? solarMinute % 1440 : -1;
	if (m_capturedSolarMinute < 0 || solarMinute < 0)
	{
		m_capturedSolarMinute = solarMinute;
	}
	const int minutes = std::abs(solarMinute - m_capturedSolarMinute);
	const bool sunMoved = anchor.m_bUsesLightDirection && anchor.m_lightDirection != next.m_lightDirection &&
		glm::dot(anchor.m_lightDirection, next.m_lightDirection) <= glm::cos(glm::radians(5.0f)) + 1e-7f;
	if (!anchor.HasSameRadiance(next) || sunMoved || (std::min)(minutes, 1440 - minutes) >= 30)
	{
		MarkDirty();
	}
	m_solarMinute = solarMinute;
	m_skyParams = skyParams;
}

void SkyNode::ResetSkyParams()
{
	SetSkyParams(SkyParameters{});
}

SkyParameters SkyNode::GetSkyParams() const
{
	return m_skyParams;
}

bool SkyNode::GetEnvironmentSkyParams(SkyParameters& skyParams) const
{
	if (!m_bEnvironmentReady)
	{
		return false;
	}

	skyParams = m_readyEnvironmentParams;
	return true;
}

TVector<uint8_t> SkyNode::LoadCloudsNoise(
	const std::string& path, uint32_t resolution,
	TVector<uint8_t> (*generate)())
{
	TVector<uint8_t> noise;
	const size_t expectedSize = size_t(resolution) * resolution * resolution;
	if (!AssetRegistry::ReadBinaryFile(path, noise) || noise.Num() != expectedSize)
	{
		noise = generate();
		if (noise.Num() != expectedSize)
		{
			return {};
		}
		// The in-memory result remains usable even when the cache is read-only.
		AssetRegistry::WriteBinaryFile(path, noise);
	}
	return noise;
}

TVector<uint8_t> SkyNode::GenerateCloudsNoiseLow()
{
	TVector<uint8_t> res;
	res.Resize(CloudsNoiseLowResolution * CloudsNoiseLowResolution * CloudsNoiseLowResolution);

	// This runs on the dedicated Background queue. Never wait for Worker jobs:
	// frame preparation drains that queue and would stall behind cloud generation.
	for (uint32_t z = 0; z < CloudsNoiseLowResolution; z++)
	{
		if (App::IsShutdownRequested())
		{
			return {};
		}
		for (uint32_t y = 0; y < CloudsNoiseLowResolution; y++)
		{
			for (uint32_t x = 0; x < CloudsNoiseLowResolution; x++)
			{
				uint8_t& value = res[x + y * CloudsNoiseLowResolution + z * CloudsNoiseLowResolution * CloudsNoiseLowResolution];

				vec3 uv = vec3((float)x / CloudsNoiseLowResolution, (float)y / CloudsNoiseLowResolution, (float)z / CloudsNoiseLowResolution) + (0.5f / CloudsNoiseLowResolution);

				const float tiling = 5.0f;

				const float perlinNoiseLow = (Math::fBmTiledPerlin(uv * tiling, 4, (int32_t)tiling) + 1) * 0.5f;
				const float cellularNoiseLow = Math::fBmTiledWorley(uv * tiling, 4, (int32_t)tiling);
				const float cellularNoiseMid = Math::fBmTiledWorley(uv * tiling * 2.0f, 4, (int32_t)tiling * 2);
				const float cellularNoiseHigh = Math::fBmTiledWorley(uv * tiling * 3.0f, 4, (int32_t)tiling * 3);

				const float noise = Math::Remap(perlinNoiseLow, (cellularNoiseLow * 0.625f + cellularNoiseMid * 0.25f + cellularNoiseHigh * 0.125f) - 1.0f, 1.0f, 0.0f, 1.0f);

				value = uint8_t(noise * 255.0f);
			}
		}
	}

	return res;
}

TVector<uint8_t> SkyNode::GenerateCloudsNoiseHigh()
{
	TVector<uint8_t> res;
	res.Resize(CloudsNoiseHighResolution * CloudsNoiseHighResolution * CloudsNoiseHighResolution);

	for (uint32_t z = 0; z < CloudsNoiseHighResolution; z++)
	{
		if (App::IsShutdownRequested())
		{
			return {};
		}
		for (uint32_t y = 0; y < CloudsNoiseHighResolution; y++)
		{
			for (uint32_t x = 0; x < CloudsNoiseHighResolution; x++)
			{
				uint8_t& value = res[x + y * CloudsNoiseHighResolution + z * CloudsNoiseHighResolution * CloudsNoiseHighResolution];

				vec3 uv = vec3((float)x / CloudsNoiseHighResolution, (float)y / CloudsNoiseHighResolution, (float)z / CloudsNoiseHighResolution);

				const float tiling = 5.0f;

				float noise = 0.5f * (Math::fBmTiledPerlin(uv * tiling, 4, (int32_t)tiling) + 1) * 0.625f +
					(Math::fBmTiledWorley(uv * tiling * 2.0f, 4, (int32_t)tiling * 2)) * 0.25f +
					(Math::fBmTiledWorley(uv * tiling * 3.0f, 4, (int32_t)tiling * 3)) * 0.125f;

				value = uint8_t(noise * 255.0f);
			}
		}
	}

	return res;
}

void SkyNode::SetLocation(float latitudeDegrees, float longitudeDegrees)
{
	//float latitudeRad = glm::radians(latitudeDegrees);
	//float longitudeRad = glm::radians(longitudeDegrees);

	//const double jdn2022 = Utils::CalculateJulianDate(2022, 12, 29, 12, 0, 0);

	// Calculate rotation matrix based on time, latitude and longitude
	//double localMeanSiderealTime = 4.894961f + 230121.675315f * jdn2022 + longitudeRad;

	// Exploration of different rotations
	//glm::quat rotation = angleAxis(-(float)localMeanSiderealTime, Math::vec3_Backward) * angleAxis(latitudeRad - pi<float>() * 0.5f, Math::vec3_Up);

	glm::quat precessionRotationZ = angleAxis(0.01118f, Math::vec3_Backward);
	glm::quat precession = (precessionRotationZ * angleAxis(-0.00972f, Math::vec3_Right)) * precessionRotationZ;

	m_starsModelView = glm::toMat4(precession);
}

glm::mat4 SkyNode::CreateEnvironmentProjectionMatrix()
{
	glm::mat4 projection = Math::PerspectiveRH(glm::radians(90.0f), 1.0f, 0.1f, 1000.0f);
	// Vulkan cubemap faces run from -Z to +Z along their horizontal axis,
	// opposite to the fullscreen camera ray reconstructed by Sky.shader.
	projection[0][0] *= -1.0f;
	return projection;
}

TVector<glm::mat4x4> SkyNode::CreateEnvironmentViewMatrices()
{
	return {
		glm::rotate(glm::mat4(1), glm::radians(90.0f), Math::vec3_Up),
		glm::rotate(glm::mat4(1), glm::radians(-90.0f), Math::vec3_Up),
		glm::rotate(glm::rotate(glm::mat4(1), glm::radians(-90.0f), Math::vec3_Right), glm::radians(180.0f), Math::vec3_Up),
		glm::rotate(glm::rotate(glm::mat4(1), glm::radians(90.0f), Math::vec3_Right), glm::radians(180.0f), Math::vec3_Up),
		glm::rotate(glm::mat4(1), glm::radians(180.0f), Math::vec3_Up),
		glm::rotate(glm::mat4(1), glm::radians(0.0f), Math::vec3_Up),
	};
}

bool SkyNode::AreCloudsResourcesReady() const
{
	return m_pCloudsMapTexture && m_pCloudsMapTexture->IsReady() &&
		m_pCloudsNoiseLowTexture && m_pCloudsNoiseLowTexture->IsReady() &&
		m_pCloudsNoiseHighTexture && m_pCloudsNoiseHighTexture->IsReady();
}

void SkyNode::Process(RHIFrameGraphPtr frameGraph, RHI::RHICommandListPtr transferCommandList, RHI::RHICommandListPtr commandList, const RHI::RHISceneViewSnapshot& sceneView)
{
	ResetDrawCallStats();

	auto& driver = App::GetSubmodule<RHI::Renderer>()->GetDriver();
	auto commands = App::GetSubmodule<RHI::Renderer>()->GetDriverCommands();
	const auto& graphicsProfile = frameGraph->GetCameraQualityProfile();
	commands->BeginDebugRegion(commandList, GetName(), DebugContext::Color_CmdPostProcess);

	if (!m_pSkyShader)
	{
		if (auto shaderInfo = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr("Shaders/Sky.shader"))
		{
			TVector<std::string> cloudsDefines;
			cloudsDefines.Add("CLOUDS");
			if (graphicsProfile.m_bCloudsDithering)
			{
				cloudsDefines.Add("DITHER");
			}

			App::GetSubmodule<ShaderCompiler>()->LoadShader(shaderInfo->GetFileId(), m_pSkyShader, { "FILL" });
			App::GetSubmodule<ShaderCompiler>()->LoadShader(shaderInfo->GetFileId(), m_pSkyEnvShader, { });
			App::GetSubmodule<ShaderCompiler>()->LoadShader(shaderInfo->GetFileId(), m_pSunShader, { "SUN" });
			App::GetSubmodule<ShaderCompiler>()->LoadShader(shaderInfo->GetFileId(), m_pComposeShader, { "COMPOSE" });
			App::GetSubmodule<ShaderCompiler>()->LoadShader(
				shaderInfo->GetFileId(),
				m_pCloudsShader,
				cloudsDefines);
		}
	}

	if (!m_pSunShaftsShader)
	{
		if (auto shaderInfo = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr("Shaders/SunShafts.shader"))
		{
			App::GetSubmodule<ShaderCompiler>()->LoadShader(shaderInfo->GetFileId(), m_pSunShaftsShader, {});
		}
	}

	if (!m_pBlitShader)
	{
		auto* registry = App::GetSubmodule<AssetRegistry>();
		auto shaderInfo = registry->GetAssetInfoPtr("Shaders/CloudsResolve.shader");
		if (!shaderInfo)
		{
			shaderInfo = registry->GetAssetInfoPtr("Shaders/Blit.shader");
		}
		if (shaderInfo)
		{
			App::GetSubmodule<ShaderCompiler>()->LoadShader(shaderInfo->GetFileId(), m_pBlitShader, {});
		}
	}

	if (!m_pCloudsMapTexture)
	{
		if (!m_clouds)
		{
			if (auto info = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr("Textures/CloudsMap.png"))
			{
				App::GetSubmodule<TextureImporter>()->LoadTexture(info->GetFileId(), m_clouds);
			}
		}

		m_pCloudsMapTexture = m_clouds ? m_clouds->GetRHI() : nullptr;
	}

	auto prepareNoise = [&](auto& task, RHITexturePtr& texture,
		uint32_t resolution, StringHash name, TVector<uint8_t> (*generate)())
	{
		if (texture)
		{
			return;
		}
		if (!task)
		{
			const std::string path = AssetRegistry::GetCacheFolder() + name.ToString() + ".bin";
			// Capture values only: a pending task may outlive this frame-graph node.
			task = Tasks::CreateTaskWithResult<TVector<uint8_t>>(name,
				[path, resolution, generate]()
				{
					return LoadCloudsNoise(path, resolution, generate);
				}, EThreadType::Background);
			task->Run();
		}
		if (!task->IsFinished())
		{
			return;
		}

		const auto& noise = task->GetResult();
		if (noise.IsEmpty())
		{
			return;
		}
		texture = driver->CreateTexture(noise.GetData(), noise.Num() * sizeof(uint8_t),
			glm::ivec3(resolution),
			(uint32_t)glm::max(1.0f, glm::log2((float)resolution)),
			ETextureType::Texture3D,
			ETextureFormat::R8_UNORM,
			ETextureFiltration::Linear,
			ETextureClamping::Repeat,
			ETextureUsageBit::TextureTransferSrc_Bit | ETextureUsageBit::TextureTransferDst_Bit | ETextureUsageBit::Sampled_Bit);
		if (!texture)
		{
			return;
		}
		driver->SetDebugName(texture, name);
		task.Clear();
	};

	prepareNoise(m_createNoiseHigh, m_pCloudsNoiseHighTexture,
		CloudsNoiseHighResolution, "PerlinWorleyCloudsNoiseHigh"_h, &GenerateCloudsNoiseHigh);
	prepareNoise(m_createNoiseLow, m_pCloudsNoiseLowTexture,
		CloudsNoiseLowResolution, "PerlinWorleyCloudsNoiseLow"_h, &GenerateCloudsNoiseLow);

	if (!m_pCloudsNoiseFallbackTexture)
	{
		// Shared sky layouts still need valid 3D descriptors while clouds load.
		const uint8_t emptyNoise = 0;
		m_pCloudsNoiseFallbackTexture = driver->CreateTexture(&emptyNoise, sizeof(emptyNoise),
			glm::ivec3(1), 1,
			ETextureType::Texture3D,
			ETextureFormat::R8_UNORM,
			ETextureFiltration::Linear,
			ETextureClamping::Repeat,
			ETextureUsageBit::TextureTransferSrc_Bit | ETextureUsageBit::TextureTransferDst_Bit | ETextureUsageBit::Sampled_Bit);
		if (!m_pCloudsNoiseFallbackTexture)
		{
			commands->EndDebugRegion(commandList);
			return;
		}
		driver->SetDebugName(m_pCloudsNoiseFallbackTexture, "PendingCloudsNoise"_h);
	}
	const bool bCloudsReady = AreCloudsResourcesReady();
	const auto cloudsMap = m_pCloudsMapTexture ? m_pCloudsMapTexture : driver->GetDefaultTexture();
	const auto noiseLow = bCloudsReady ? m_pCloudsNoiseLowTexture : m_pCloudsNoiseFallbackTexture;
	const auto noiseHigh = bCloudsReady ? m_pCloudsNoiseHighTexture : m_pCloudsNoiseFallbackTexture;

	if (!m_pStarsShader)
	{
		if (auto shaderInfo = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr("Shaders/Stars.shader"))
		{
			App::GetSubmodule<ShaderCompiler>()->LoadShader(shaderInfo->GetFileId(), m_pStarsShader);
		}
	}

	const Settings::GraphicsExtent desiredSkyExtent =
		Settings::ResolveSkyExtent(graphicsProfile);
	if (m_pSkyTexture &&
		m_pSkyTexture->GetExtent() != glm::ivec2(
			static_cast<int32_t>(desiredSkyExtent.m_width),
			static_cast<int32_t>(desiredSkyExtent.m_height)))
	{
		m_pSkyTexture.Clear();
		m_pShaderBindings.Clear();
		m_pSkyMaterial.Clear();
		m_pComposeMaterial.Clear();
		m_pCloudsMaterial.Clear();
		m_pSunShaftsMaterial.Clear();
	}

	if (!m_pSkyTexture)
	{
		m_pSkyTexture = driver->CreateRenderTarget(
			commandList,
			glm::ivec2(
				static_cast<int32_t>(desiredSkyExtent.m_width),
				static_cast<int32_t>(desiredSkyExtent.m_height)),
			1,
			ETextureFormat::R16G16B16A16_SFLOAT,
			ETextureFiltration::Linear,
			ETextureClamping::Repeat,
			ETextureUsageBit::TextureTransferSrc_Bit | ETextureUsageBit::Sampled_Bit | ETextureUsageBit::ColorAttachment_Bit);

		driver->SetDebugName(m_pSkyTexture, "Sky"_h);
	}

	if (!m_pSunTexture)
	{
		m_pSunTexture = driver->CreateRenderTarget(
			commandList,
			glm::ivec2(SunResolution, SunResolution),
			1,
			ETextureFormat::R16G16B16A16_SFLOAT,
			ETextureFiltration::Linear,
			ETextureClamping::Clamp,
			ETextureUsageBit::Sampled_Bit | ETextureUsageBit::ColorAttachment_Bit);

		driver->SetDebugName(m_pSunTexture, "Sun"_h);
	}

	float cloudsPlatformMultiplier = 1.0f;
#if defined(__APPLE__)
	cloudsPlatformMultiplier = 0.5f;
#endif
	const glm::ivec2 sceneExtent = frameGraph->GetSceneRenderExtent();
	const Settings::GraphicsExtent cloudsExtent =
		Settings::ResolveCloudsExtent(
			static_cast<uint32_t>((std::max)(sceneExtent.x, 1)),
			static_cast<uint32_t>((std::max)(sceneExtent.y, 1)),
			graphicsProfile,
			cloudsPlatformMultiplier);
	const glm::ivec2 desiredCloudsExtent(
		static_cast<int32_t>(cloudsExtent.m_width),
		static_cast<int32_t>(cloudsExtent.m_height));

	if (m_pCloudsTexture && m_pCloudsTexture->GetExtent() != desiredCloudsExtent)
	{
		m_pCloudsTexture.Clear();
		m_pShaderBindings.Clear();
		m_pSkyMaterial.Clear();
		m_pComposeMaterial.Clear();
		m_pCloudsMaterial.Clear();
		m_pSunShaftsMaterial.Clear();
		m_pBlitCloudsBindings.Clear();
		m_pBlitCloudsMaterial.Clear();
	}

	if (!m_pCloudsTexture)
	{
		m_pCloudsTexture = driver->CreateRenderTarget(
			commandList,
			desiredCloudsExtent,
			1,
			ETextureFormat::R16G16B16A16_SFLOAT,
			ETextureFiltration::Linear,
			ETextureClamping::Clamp,
			ETextureUsageBit::Sampled_Bit | ETextureUsageBit::ColorAttachment_Bit | ETextureUsageBit::TextureTransferDst_Bit);

		driver->SetDebugName(m_pCloudsTexture, "Clouds"_h);
	}

	if (!m_bStarsRequested)
	{
		m_loadMeshTask = CreateStarsMesh();
		m_bStarsRequested = true;
	}
	if (m_loadMeshTask && m_loadMeshTask->IsFinished())
	{
		m_starsMesh = m_loadMeshTask->GetResult();
		m_loadMeshTask.Clear();
	}
	if (m_starsMesh && m_starsMesh->HasInitializationFailed())
	{
		m_starsMesh.Clear();
		m_bStarsRequested = false;
	}

	if (!m_pBlitShader || !m_pBlitShader->IsReady() ||
		!m_pSkyShader || !m_pSkyShader->IsReady() ||
		!m_pSkyEnvShader || !m_pSkyEnvShader->IsReady() ||
		!m_pSunShader || !m_pSunShader->IsReady() ||
		!m_pSunShaftsShader || !m_pSunShaftsShader->IsReady() ||
		!m_pComposeShader || !m_pComposeShader->IsReady())
	{
		commands->EndDebugRegion(commandList);
		return;
	}

	if (!m_pSkyMaterial)
	{
		m_pCloudsMaterial.Clear();
		m_pShaderBindings = driver->CreateShaderBindings();

		// Firstly we must assign the correct layout
		driver->FillShadersLayout(m_pShaderBindings, { m_pSkyShader->GetVertexShaderRHI(), m_pSkyShader->GetFragmentShaderRHI() }, 1);

		// That should be enough to handle all the uniforms 
		const size_t uniformsSize = std::max(sizeof(SkyParameters), m_vectorParams.Num() * sizeof(glm::vec4));
		RHIShaderBindingPtr data = driver->AddBufferToShaderBindings(m_pShaderBindings, "data"_h, uniformsSize, 0, RHI::EShaderBindingType::UniformBuffer);
		driver->AddSamplerToShaderBindings(m_pShaderBindings, "skySampler"_h, m_pSkyTexture, 1);
		driver->AddSamplerToShaderBindings(m_pShaderBindings, "sunSampler"_h, m_pSunTexture, 2);
		driver->AddSamplerToShaderBindings(m_pShaderBindings, "cloudsMapSampler"_h, cloudsMap, 3);
		driver->AddSamplerToShaderBindings(m_pShaderBindings, "cloudsNoiseLowSampler"_h, noiseLow, 4);
		driver->AddSamplerToShaderBindings(m_pShaderBindings, "cloudsNoiseHighSampler"_h, noiseHigh, 5);
		driver->AddSamplerToShaderBindings(m_pShaderBindings, "cloudsSampler"_h, m_pCloudsTexture, 6);

		auto ditherPattern = frameGraph->GetSampler("g_ditherPatternSampler"_h);
		driver->AddSamplerToShaderBindings(m_pShaderBindings, "g_ditherPatternSampler"_h, ditherPattern, 7);

		auto noise = frameGraph->GetSampler("g_noiseSampler"_h);
		driver->AddSamplerToShaderBindings(m_pShaderBindings, "g_noiseSampler"_h, noise, 8);

		RHI::RHIVertexDescriptionPtr vertexDescription = driver->GetOrAddVertexDescription<RHI::VertexP3N3UV2C4>();
		RenderState renderState{ false, false, 0.0f, false, ECullMode::Front, EBlendMode::None, EFillMode::Fill, 0, false };
		m_pSkyMaterial = driver->CreateMaterial(vertexDescription, EPrimitiveTopology::TriangleList, renderState, m_pSkyShader, m_pShaderBindings);
		m_pSkyEnvMaterial = driver->CreateMaterial(vertexDescription, EPrimitiveTopology::TriangleList, renderState, m_pSkyEnvShader, m_pShaderBindings);
		m_pSunMaterial = driver->CreateMaterial(vertexDescription, EPrimitiveTopology::TriangleList, renderState, m_pSunShader, m_pShaderBindings);
		m_pComposeMaterial = driver->CreateMaterial(vertexDescription, EPrimitiveTopology::TriangleList, renderState, m_pComposeShader, m_pShaderBindings);

		RenderState renderStateMultiply{ false, false, 0, false, ECullMode::Back, EBlendMode::Multiply, EFillMode::Fill, 0, false };
		m_pSunShaftsMaterial = driver->CreateMaterial(vertexDescription, EPrimitiveTopology::TriangleList, renderStateMultiply, m_pSunShaftsShader, m_pShaderBindings);
	}
	if (bCloudsReady && m_pCloudsShader && m_pCloudsShader->IsReady() && !m_pCloudsMaterial)
	{
		auto vertexDescription = driver->GetOrAddVertexDescription<RHI::VertexP3N3UV2C4>();
		RenderState renderState{ false, false, 0.0f, false, ECullMode::Front, EBlendMode::None, EFillMode::Fill, 0, false };
		m_pCloudsMaterial = driver->CreateMaterial(vertexDescription, EPrimitiveTopology::TriangleList, renderState, m_pCloudsShader, m_pShaderBindings);
	}
	// UpdateShaderBinding preserves the existing descriptor set when unchanged.
	driver->UpdateShaderBinding(m_pShaderBindings, "cloudsMapSampler"_h, cloudsMap, 0);
	driver->UpdateShaderBinding(m_pShaderBindings, "cloudsNoiseLowSampler"_h, noiseLow, 0);
	driver->UpdateShaderBinding(m_pShaderBindings, "cloudsNoiseHighSampler"_h, noiseHigh, 0);

	// TODO: Should we update each frame?
	if (auto bindings = GetShaderBindings())
	{
		if (bindings->HasBinding("data"_h))
		{
			if (auto binding = bindings->GetOrAddShaderBinding("data"_h))
			{
				commands->UpdateShaderBinding(transferCommandList, binding, &m_skyParams, sizeof(SkyParameters));
			}
		}
	}

	if (!m_pBlitCloudsMaterial)
	{
		m_pBlitCloudsBindings = driver->CreateShaderBindings();

		// Firstly we must assign the correct layout
		driver->FillShadersLayout(m_pBlitCloudsBindings, { m_pBlitShader->GetVertexShaderRHI(), m_pBlitShader->GetFragmentShaderRHI() }, 1);

		// That should be enough to handle all the uniforms 
		//const size_t uniformsSize = std::max(sizeof(SkyParams), m_vectorParams.Num() * sizeof(glm::vec4));
		driver->AddSamplerToShaderBindings(m_pBlitCloudsBindings, "colorSampler"_h, m_pCloudsTexture, 0);

		RHI::RHIVertexDescriptionPtr vertexDescription = driver->GetOrAddVertexDescription<RHI::VertexP3N3UV2C4>();
		RenderState renderState{ false, false, 0, false, ECullMode::Back, EBlendMode::AlphaBlendingPreserveAlpha, EFillMode::Fill, 0, false };
		m_pBlitCloudsMaterial = driver->CreateMaterial(vertexDescription, EPrimitiveTopology::TriangleList, renderState, m_pBlitShader, m_pBlitCloudsBindings);
	}

	if (!m_pEnvCubemapBindings[0])
	{
		const glm::mat4 prjMatrix = CreateEnvironmentProjectionMatrix();
		const TVector<glm::mat4x4> viewMatrices = CreateEnvironmentViewMatrices();

		for (uint32_t face = 0; face < 6; face++)
		{
			m_pEnvCubemapBindings[face] = driver->CreateShaderBindings();
			Sailor::RHI::Renderer::GetDriver()->AddBufferToShaderBindings(m_pEnvCubemapBindings[face], "frameData"_h, sizeof(RHI::UboFrameData), 0, RHI::EShaderBindingType::UniformBuffer);

			RHI::UboFrameData frameData{};
			frameData.m_cameraPosition = sceneView.m_cameraTransform.m_position;
			frameData.m_projection = prjMatrix;
			frameData.m_invProjection = glm::inverse(prjMatrix);

			frameData.m_view = viewMatrices[face];
			frameData.m_viewportSize = glm::ivec2(128, 128);

			RHI::Renderer::GetDriverCommands()->UpdateShaderBinding(transferCommandList,
				m_pEnvCubemapBindings[face]->GetOrAddShaderBinding("frameData"_h),
				&frameData,
				sizeof(frameData));
		}
	}

	if (!m_pStarsMaterial && m_starsMesh && m_pStarsShader && m_pStarsShader->IsReady())
	{
		RHI::RHIVertexDescriptionPtr vertexDescription = driver->GetOrAddVertexDescription<RHI::VertexP3C4>();
		RenderState renderState{ false, false, 0, false, ECullMode::Back, EBlendMode::Additive, EFillMode::Point, 0, false };
		m_pStarsMaterial = driver->CreateMaterial(vertexDescription, EPrimitiveTopology::PointList, renderState, m_pStarsShader);
	}

	RHI::RHITexturePtr target = GetResolvedAttachment("color"_h, frameGraph.GetRawPtr());

	auto mesh = frameGraph->GetFullscreenNdcQuad();

	const uint32_t firstIndex = (uint32_t)mesh->m_indexBuffer->GetOffset() / sizeof(uint32_t);
	const uint32_t vertexOffset = (uint32_t)mesh->m_vertexBuffer->GetOffset() / (uint32_t)mesh->m_vertexDescription->GetVertexStride();

	commands->BindVertexBuffer(commandList, mesh->m_vertexBuffer, 0);
	commands->BindIndexBuffer(commandList, mesh->m_indexBuffer, 0);

	commands->BeginDebugRegion(commandList, "Sky"_h, DebugContext::Color_CmdPostProcess);
	{
		commands->ImageMemoryBarrier(commandList, m_pSkyTexture, EImageLayout::ColorAttachmentOptimal);

		commands->BeginRenderPass(commandList,
			TVector<RHI::RHITexturePtr>{m_pSkyTexture},
			nullptr,
			glm::vec4(0, 0, m_pSkyTexture->GetExtent().x, m_pSkyTexture->GetExtent().y),
			glm::ivec2(0, 0),
			false,
			glm::vec4(0.0f),
			0.0f,
			false);

		commands->BindMaterial(commandList, m_pSkyMaterial);
		if (commands->BindShaderBindings(commandList, m_pSkyMaterial, { sceneView.m_frameBindings, m_pShaderBindings }))
		{
			commands->SetViewport(commandList,
				0, 0,
				(float)m_pSkyTexture->GetExtent().x, (float)m_pSkyTexture->GetExtent().y,
				glm::vec2(0, 0),
				glm::vec2(m_pSkyTexture->GetExtent().x, m_pSkyTexture->GetExtent().y),
				0, 1.0f);

			commands->DrawIndexed(commandList, 6, 1, firstIndex, vertexOffset, 0);
			RecordDrawCallStats(1);
		}
		commands->EndRenderPass(commandList);
	}
	commands->EndDebugRegion(commandList);

	const bool bDrawClouds = bCloudsReady && m_pCloudsMaterial &&
		m_skyParams.m_cloudsDensity > CloudsVisibilityEpsilon &&
		m_skyParams.m_cloudsCoverage > CloudsVisibilityEpsilon;
	if (bDrawClouds)
	{
		commands->BeginDebugRegion(commandList, "Clouds"_h, DebugContext::Color_CmdPostProcess);
		{
			commands->BindVertexBuffer(commandList, mesh->m_vertexBuffer, 0);
			commands->BindIndexBuffer(commandList, mesh->m_indexBuffer, 0);

			commands->ImageMemoryBarrier(commandList, m_pSkyTexture, EImageLayout::ShaderReadOnlyOptimal);
			commands->ImageMemoryBarrier(commandList, m_pCloudsTexture, EImageLayout::ColorAttachmentOptimal);

			commands->SetViewport(commandList,
				0, 0,
				(float)m_pCloudsTexture->GetExtent().x, (float)m_pCloudsTexture->GetExtent().y,
				glm::vec2(0, 0),
				glm::vec2(m_pCloudsTexture->GetExtent().x, m_pCloudsTexture->GetExtent().y),
				0, 1.0f);

			commands->BeginRenderPass(commandList,
				TVector<RHI::RHITexturePtr>{m_pCloudsTexture},
				nullptr,
				glm::vec4(0, 0, m_pCloudsTexture->GetExtent().x, m_pCloudsTexture->GetExtent().y),
				glm::ivec2(0, 0),
				false,
				glm::vec4(0.0f),
				0.0f,
				false);

			commands->BindMaterial(commandList, m_pCloudsMaterial);
			if (commands->BindShaderBindings(commandList, m_pCloudsMaterial, { sceneView.m_frameBindings, m_pShaderBindings }))
			{
				commands->PushConstants(commandList, m_pCloudsMaterial, sizeof(uint32_t), &m_ditherPatternIndex);
				commands->DrawIndexed(commandList, 6, 1, firstIndex, vertexOffset, 0);
				RecordDrawCallStats(1);
			}
			commands->EndRenderPass(commandList);

			commands->ImageMemoryBarrier(commandList, m_pSkyTexture, m_pSkyTexture->GetDefaultLayout());
			commands->ImageMemoryBarrier(commandList, m_pCloudsTexture, m_pCloudsTexture->GetDefaultLayout());
		}
		commands->EndDebugRegion(commandList);
	}
	else
	{
		commands->ImageMemoryBarrier(commandList, m_pCloudsTexture, EImageLayout::TransferDstOptimal);
		commands->ClearImage(commandList, m_pCloudsTexture, glm::vec4(0, 0, 0, 0));
		commands->ImageMemoryBarrier(commandList, m_pCloudsTexture, m_pCloudsTexture->GetDefaultLayout());
	}

	commands->BeginDebugRegion(commandList, "Sun"_h, DebugContext::Color_CmdPostProcess);
	{
		commands->ImageMemoryBarrier(commandList, m_pSunTexture, EImageLayout::ColorAttachmentOptimal);
		commands->ImageMemoryBarrier(commandList, m_pCloudsTexture, EImageLayout::ShaderReadOnlyOptimal);

		commands->SetViewport(commandList,
			0, 0,
			(float)m_pSunTexture->GetExtent().x, (float)m_pSunTexture->GetExtent().y,
			glm::vec2(0, 0),
			glm::vec2(m_pSunTexture->GetExtent().x, m_pSunTexture->GetExtent().y),
			0, 1.0f);

		commands->BeginRenderPass(commandList,
			TVector<RHI::RHITexturePtr>{m_pSunTexture},
			nullptr,
			glm::vec4(0, 0, m_pSunTexture->GetExtent().x, m_pSunTexture->GetExtent().y),
			glm::ivec2(0, 0),
			false,
			glm::vec4(0.0f),
			0.0f,
			false);

		commands->BindMaterial(commandList, m_pSunMaterial);
		if (commands->BindShaderBindings(commandList, m_pSunMaterial, { sceneView.m_frameBindings, m_pShaderBindings }))
		{
			commands->DrawIndexed(commandList, 6, 1, firstIndex, vertexOffset, 0);
			RecordDrawCallStats(1);
		}
		commands->EndRenderPass(commandList);

		commands->ImageMemoryBarrier(commandList, m_pCloudsTexture, m_pCloudsTexture->GetDefaultLayout());
		commands->ImageMemoryBarrier(commandList, m_pSunTexture, m_pSunTexture->GetDefaultLayout());
	}
	commands->EndDebugRegion(commandList);

	commands->BeginDebugRegion(commandList, "Compose"_h, DebugContext::Color_CmdPostProcess);
	{
		commands->BindVertexBuffer(commandList, mesh->m_vertexBuffer, 0);
		commands->BindIndexBuffer(commandList, mesh->m_indexBuffer, 0);

		commands->ImageMemoryBarrier(commandList, target, EImageLayout::ColorAttachmentOptimal);
		commands->ImageMemoryBarrier(commandList, m_pSkyTexture, EImageLayout::ShaderReadOnlyOptimal);
		commands->ImageMemoryBarrier(commandList, m_pSunTexture, EImageLayout::ShaderReadOnlyOptimal);
		commands->ImageMemoryBarrier(commandList, m_pCloudsTexture, EImageLayout::ShaderReadOnlyOptimal);

		commands->SetViewport(commandList,
			0, 0,
			(float)target->GetExtent().x, (float)target->GetExtent().y,
			glm::vec2(0, 0),
			glm::vec2(target->GetExtent().x, target->GetExtent().y),
			0, 1.0f);

		commands->BeginRenderPass(commandList,
			TVector<RHI::RHITexturePtr>{target},
			nullptr,
			glm::vec4(0, 0, target->GetExtent().x, target->GetExtent().y),
			glm::ivec2(0, 0),
			false,
			glm::vec4(0.0f),
			0.0f,
			false);

		commands->BindMaterial(commandList, m_pComposeMaterial);
		if (commands->BindShaderBindings(commandList, m_pComposeMaterial, { sceneView.m_frameBindings, m_pShaderBindings }))
		{
			commands->DrawIndexed(commandList, 6, 1, firstIndex, vertexOffset, 0);
			RecordDrawCallStats(1);
		}
		// Stars, clouds and shafts blend into the same color attachment.
	}
	commands->EndDebugRegion(commandList);

	// http://www.geomidpoint.com/example.html
	// Longitude in radians (east positive)
	// Latitude in radians (north positive)
	//
	// New York lat	40° 42' 51.6708" N	40.7143528	0.710599509
	// New York lon    74° 0' 21.5022" W	-74.0059731	-1.291647896
	// Rome lat 41.8919300 degrees
	// Rome lon 12.5113300 degrees
	SetLocation(41.8919300f, 12.5113300f);

	commands->BeginDebugRegion(commandList, "Stars & Clouds"_h, DebugContext::Color_CmdGraphics);
	{
		PushConstants pushConstants{};
		pushConstants.m_starsModelView = m_starsModelView;

		commands->SetViewport(commandList,
			0, (float)target->GetExtent().y,
			(float)target->GetExtent().x, -(float)target->GetExtent().y,
			glm::vec2(0, 0),
			glm::vec2(target->GetExtent().x, target->GetExtent().y),
			0, 1.0f);

		if (m_starsMesh && m_starsMesh->IsReady() && m_pStarsMaterial)
		{
			commands->BindVertexBuffer(commandList, m_starsMesh->m_vertexBuffer, m_starsMesh->m_vertexBuffer->GetOffset());
			commands->BindIndexBuffer(commandList, m_starsMesh->m_indexBuffer, m_starsMesh->m_indexBuffer->GetOffset());
			commands->BindMaterial(commandList, m_pStarsMaterial);
			if (commands->BindShaderBindings(commandList, m_pStarsMaterial, { sceneView.m_frameBindings, m_pShaderBindings }))
			{
				commands->PushConstants(commandList, m_pStarsMaterial, sizeof(PushConstants), &pushConstants);
				commands->DrawIndexed(commandList, (uint32_t)m_starsMesh->m_indexBuffer->GetSize() / sizeof(uint32_t), 1u, 0u, 0u, 0u);
				RecordDrawCallStats(1);
			}
		}

		if (bDrawClouds)
		{
			commands->BeginDebugRegion(commandList, "Blit Clouds"_h, DebugContext::Color_CmdPostProcess);
			commands->BindVertexBuffer(commandList, mesh->m_vertexBuffer, 0);
			commands->BindIndexBuffer(commandList, mesh->m_indexBuffer, 0);

			commands->BindMaterial(commandList, m_pBlitCloudsMaterial);
			if (commands->BindShaderBindings(commandList, m_pBlitCloudsMaterial, { sceneView.m_frameBindings, m_pBlitCloudsBindings }))
			{
				commands->DrawIndexed(commandList, 6, 1, firstIndex, vertexOffset, 0);
				RecordDrawCallStats(1);
			}
			commands->EndDebugRegion(commandList);
		}

		if (m_skyParams.m_sunShaftsIntensity > 0.0f)
		{
			commands->BeginDebugRegion(commandList, "Sun Shafts"_h, DebugContext::Color_CmdPostProcess);
			commands->BindVertexBuffer(commandList, mesh->m_vertexBuffer, 0);
			commands->BindIndexBuffer(commandList, mesh->m_indexBuffer, 0);
			commands->BindMaterial(commandList, m_pSunShaftsMaterial);
			if (commands->BindShaderBindings(commandList, m_pSunShaftsMaterial, { sceneView.m_frameBindings, m_pShaderBindings }))
			{
				commands->DrawIndexed(commandList, 6, 1, firstIndex, vertexOffset, 0);
				RecordDrawCallStats(1);
			}
			commands->EndDebugRegion(commandList);
		}

		commands->EndRenderPass(commandList);

		commands->ImageMemoryBarrier(commandList, m_pSkyTexture, m_pSkyTexture->GetDefaultLayout());
		commands->ImageMemoryBarrier(commandList, m_pSunTexture, m_pSunTexture->GetDefaultLayout());
		commands->ImageMemoryBarrier(commandList, m_pCloudsTexture, m_pCloudsTexture->GetDefaultLayout());
		commands->ImageMemoryBarrier(commandList, target, target->GetDefaultLayout());
	}
	commands->EndDebugRegion(commandList);

	// A large sun elevation jump makes the published sky lighting visibly stale.
	// Finish that capture immediately and keep ordinary updates spread across frames.
	constexpr float ImmediateCaptureElevationDelta = 0.25f;
	const bool bImmediateCapture = m_bEnvironmentReady &&
		glm::abs(m_skyParams.m_lightDirection.y - m_readyEnvironmentParams.m_lightDirection.y) >
			ImmediateCaptureElevationDelta;
	const bool bRestartStaleCapture = bImmediateCapture &&
		!(m_skyParams.GetEnvironmentKey() == m_capturedEnvironmentParams.GetEnvironmentKey());
	if (m_bIsDirty && (m_environmentCaptureStep > EnvCubemapFaceCount || bRestartStaleCapture))
	{
		m_capturedEnvironmentParams = m_skyParams;
		m_capturedSolarMinute = m_solarMinute;
		m_environmentCaptureStep = 0;
		m_bIsDirty = false;
		m_pEnvironmentCapture.Clear();
		m_pEnvironmentBindings = driver->CreateShaderBindings();
		// Debug bytecode retains the names required by binding reflection.
		driver->FillShadersLayout(m_pEnvironmentBindings,
			{ m_pSkyEnvShader->GetVertexShaderRHI(), m_pSkyEnvShader->GetFragmentShaderRHI() }, 1);
		auto skyBinding = driver->AddBufferToShaderBindings(m_pEnvironmentBindings, "data"_h, sizeof(SkyParameters), 0,
			RHI::EShaderBindingType::UniformBuffer);
		commands->UpdateShaderBinding(transferCommandList, skyBinding,
			&m_capturedEnvironmentParams, sizeof(SkyParameters));
	}
	if (m_environmentCaptureStep <= EnvCubemapFaceCount)
	{
		auto& cubemap = m_pEnvironmentCapture;

		if (!cubemap)
		{
			cubemap = RHI::Renderer::GetDriver()->CreateCubemap(glm::ivec2(EnvCubemapSize, EnvCubemapSize), 8, RHI::EFormat::R16G16B16A16_SFLOAT);
			if (!cubemap) return;
			RHI::Renderer::GetDriver()->SetDebugName(cubemap, "g_skyCubemap"_h);

			commands->ImageMemoryBarrier(commandList, cubemap, EImageLayout::ShaderReadOnlyOptimal);
			cubemap->ForceSetDefaultLayout(EImageLayout::ShaderReadOnlyOptimal);
		}

		if (cubemap)
		{
			commands->BeginDebugRegion(commandList, "Generate Environment Map"_h, DebugContext::Color_CmdGraphics);
			// Stars replace both geometry bindings. Environment faces use the
			// fullscreen quad even when no cloud overlay restored those bindings.
			commands->BindVertexBuffer(commandList, mesh->m_vertexBuffer, 0);
			commands->BindIndexBuffer(commandList, mesh->m_indexBuffer, 0);

			const uint32_t facesThisFrame = bImmediateCapture ? EnvCubemapFaceCount : 1u;
			const uint32_t endFace = glm::min(m_environmentCaptureStep + facesThisFrame, EnvCubemapFaceCount);
			const bool bReadyToPublish = m_environmentCaptureStep == EnvCubemapFaceCount;
			for (; m_environmentCaptureStep < endFace; ++m_environmentCaptureStep)
			{
				const uint32_t face = m_environmentCaptureStep;
				RHITexturePtr targetFace = cubemap->GetFace(face, 0);

				commands->ImageMemoryBarrier(commandList, targetFace, EImageLayout::ColorAttachmentOptimal);

				// Initialize new cube faces before filtering them into the lighting maps.
				commands->BeginRenderPass(commandList,
					TVector<RHI::RHITexturePtr>{targetFace},
					nullptr,
					glm::vec4(0, 0, targetFace->GetExtent().x, targetFace->GetExtent().y),
					glm::ivec2(0, 0),
					true,
					glm::vec4(0.0f),
					0.0f,
					false);

				commands->BindMaterial(commandList, m_pSkyEnvMaterial);
				const bool bBound = commands->BindShaderBindings(commandList, m_pSkyEnvMaterial,
					{ m_pEnvCubemapBindings[face], m_pEnvironmentBindings });
				if (bBound)
				{
					commands->SetViewport(commandList,
						0, 0,
						(float)targetFace->GetExtent().x, (float)targetFace->GetExtent().y,
						glm::vec2(0, 0),
						glm::vec2(targetFace->GetExtent().x, targetFace->GetExtent().y),
						0, 1.0f);

					commands->DrawIndexed(commandList, 6, 1, firstIndex, vertexOffset, 0);
					RecordDrawCallStats(1);
				}
				commands->EndRenderPass(commandList);
				if (!bBound)
				{
					break;
				}
			}
			if (bReadyToPublish || (bImmediateCapture && m_environmentCaptureStep == EnvCubemapFaceCount))
			{
				commands->ImageMemoryBarrier(commandList, cubemap, EImageLayout::TransferDstOptimal);
				commands->GenerateMipMaps(commandList, cubemap);
				frameGraph->SetSampler("g_skyCubemap"_h, cubemap);
				m_readyEnvironmentParams = m_capturedEnvironmentParams;
				m_bEnvironmentReady = true;

				if (auto node = frameGraph->GetGraphNode("Environment"_h).DynamicCast<EnvironmentNode>())
				{
					node->MarkDirty();
				}
				++m_environmentCaptureStep;
			}

			commands->EndDebugRegion(commandList);
		}
	}

	commands->EndDebugRegion(commandList);

	m_ditherPatternIndex++;
}

void SkyNode::Clear()
{
	m_pEnvironmentBindings.Clear();
	m_pEnvironmentCapture.Clear();
	m_environmentCaptureStep = EnvCubemapFaceCount + 1u;
	m_bIsDirty = true;
	m_bEnvironmentReady = false;
	m_pSkyTexture.Clear();
	m_pSunTexture.Clear();
	m_pSkyShader.Clear();
	m_pSkyEnvShader.Clear();
	m_pSkyMaterial.Clear();
	m_pSkyEnvMaterial.Clear();
	m_pShaderBindings.Clear();
}

uint32_t SkyNode::MorganKeenanToTemperature(char spectralType, char subType)
{
	// Morgan-Keenan classification
	// https://starparty.com/topics/astronomy/stars/the-morgan-keenan-system/

	// Letters are for star categories.
	// Numbers (0..9) are for further subdivision: 0 hottest, 9 colder.
	static constexpr uint32_t s_maxStarTypes = 'z' - 'a';

	// Temperature ranges (in Kelvin) of the different MK spectral types.
	static constexpr glm::vec2 s_starTemperatureRanges[s_maxStarTypes] =
	{
		// A0-A9            B                   C                 D                 E           F               G
		{ 7300, 10000 }, { 10000, 30000 }, { 2400, 3200 }, { 100000, 1000000 }, { 0, 0 }, { 6000, 7300 }, { 5300, 6000 }, { 0, 0 }, { 0, 0 },
		//  J          K                    L           M                           O           P           Q        R          S               T
		{ 0, 0 }, { 3800, 5300 }, { 1300, 2100 }, { 2500, 3800 }, { 0, 0 }, { 30000, 40000 }, { 0, 0 }, { 0, 0 }, { 0, 0 }, { 2400, 3500 }, { 600, 1300 },
		// U         V          W              X            Y
		{ 0, 0 }, { 0, 0 }, { 25000, 40000 }, { 0, 0 }, { 0, 600 }
	};

	const glm::vec2& temperatureRange = s_starTemperatureRanges[spectralType - 'A'];
	const uint32_t rangeStep = (uint32_t)((temperatureRange.y - temperatureRange.x) / 9);

	const uint32_t subIndex = '9' - subType;
	return (uint32_t)(temperatureRange.x + subIndex * rangeStep);
}
