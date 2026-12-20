#include "GlobalIllumination/GIProbesBaker.h"
#include "GlobalIllumination/GIProbesBinary.h"
#include "GlobalIllumination/GIProbesComposition.h"
#include "GlobalIllumination/GIProbesSampling.h"
#include "GlobalIllumination/GIProbesTracing.h"
#include "GlobalIllumination/RuntimeGIProbesService.h"
#include "AssetRegistry/Material/MaterialImporter.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "Components/LandscapeComponent.h"
#include "Components/LightComponent.h"
#include "Components/MeshRendererComponent.h"
#include "Components/SkyComponent.h"
#include "Components/Tests/GlobalIlluminationLandscapeTestScene.h"
#include "Core/YamlUtils.h"
#include "ECS/LandscapeECS.h"
#include "ECS/LightingECS.h"
#include "ECS/GlobalIlluminationECS.h"
#include "ECS/StaticMeshRendererECS.h"
#include "ECS/TransformECS.h"
#include "GlobalIllumination/GISettings.h"
#include "Engine/GameObject.h"
#include "Engine/World.h"
#include "Editor/GlobalIlluminationBakeController.h"
#include "Memory/ObjectAllocator.hpp"
#include "RHI/GlobalIllumination.h"
#include "Raytracing/LightingModel.h"
#include "Raytracing/PathTracer.h"
#include "Raytracing/GIProbesPathTracer.h"
#include "Submodules/Editor.h"
#include "Support/TempDirectory.h"
#include "Support/FrameGraphContract.h"
#include "Workspace/WorkspacePathEncoding.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

#include <glm/gtc/packing.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <yaml-cpp/yaml.h>

using namespace Sailor;

namespace Sailor
{
	class GlobalIlluminationBakeControllerTestAccess
	{
	public:
		static GlobalIlluminationBakeController& GetController(Editor& editor)
		{
			return *editor.m_giProbesBakeController;
		}

		static TSharedPtr<GlobalIlluminationBakeController::SharedState> GetState(
			GlobalIlluminationBakeController& controller)
		{
			return controller.m_state;
		}

		static void SetTask(GlobalIlluminationBakeController& controller, const Tasks::ITaskPtr& task)
		{
			controller.m_task = task;
		}
	};

	class GlobalIlluminationECSTestAccess
	{
	public:
		static GIProbesSceneCaptureRequest CaptureRequest(const GlobalIlluminationECS& system)
		{
			GIProbesSceneCaptureRequest request;
			request.m_settings = ResolveRuntimeGIProbesBakeSettings(system.m_worldSettings.m_runtimeProbes,
				system.ResolveRuntimeQualitySettings(), 0u);
			request.m_sourceIdentity = system.GetWorld()->GetName();
			return request;
		}

		static void StageCompletedScene(GlobalIlluminationECS& system,
			GIProbesPreparedScene scene, GIProbesSceneMaterialWatch watch)
		{
			GlobalIlluminationECS::RuntimeScenePreparationResult result;
			result.m_requestId = ++system.m_runtimeScenePreparationRequestId;
			result.m_scene = GIProbesPreparedScenePtr::Make(std::move(scene));
			system.m_runtimeSceneMaterialWatch = std::move(watch);
			system.m_runtimeScenePreparationTask =
				Tasks::TaskPtr<GlobalIlluminationECS::RuntimeScenePreparationResult>::Make(std::move(result));
			system.m_bRuntimeSceneRebuildRequested = false;
		}

		static bool ConsumeAndRequestsRebuild(GlobalIlluminationECS& system)
		{
			system.ConsumeRuntimeScenePreparation(glm::vec3(0.0f));
			return system.m_bRuntimeSceneRebuildRequested && !system.m_runtimePreparedScene &&
				!system.m_runtimeScenePreparationTask && system.m_runtimeSceneMaterialWatch.m_materials.IsEmpty();
		}
	};
}

namespace
{
	class GlobalIlluminationMobilityTestWorld final : public World
	{
	public:
		GlobalIlluminationMobilityTestWorld() :
			World("GlobalIlluminationMobilityContractTests", 0, CreateEcs())
		{}

	private:
		static TVector<ECS::TBaseSystemPtr> CreateEcs()
		{
			TVector<ECS::TBaseSystemPtr> systems;
			systems.Add(TUniquePtr<TransformECS>::Make());
			systems.Add(TUniquePtr<StaticMeshRendererECS>::Make());
			systems.Add(TUniquePtr<LightingECS>::Make());
			systems.Add(TUniquePtr<LandscapeECS>::Make());
			return systems;
		}
	};

	const char* g_currentTestName = "startup";

	[[noreturn]] void ReportTermination() noexcept
	{
		std::cerr << "GlobalIlluminationContractTests terminated while running: " <<
			g_currentTestName << std::endl;
		std::_Exit(2);
	}

	void Require(bool condition, std::string_view message)
	{
		if (!condition)
		{
			throw std::runtime_error(std::string(message));
		}
	}

	std::string ReadContractText(const std::filesystem::path& path)
	{
		std::ifstream input(path, std::ios::binary);
		Require(input.is_open(),
			"GI framegraph contract should be readable: " + path.generic_string());
		return std::string(
			std::istreambuf_iterator<char>(input),
			std::istreambuf_iterator<char>());
	}

	using Tests::GetSequenceMapping;

	void TestGlobalIlluminationFrameGraphProbeCellContract()
	{
#if defined(SAILOR_TEST_SOURCE_DIR)
		const std::filesystem::path contentRoot =
			std::filesystem::path(SAILOR_TEST_SOURCE_DIR) / "Content";
		const char* rendererPaths[] =
		{
			"DefaultRenderer.renderer",
			"EditorCamera.renderer"
		};
		const char* probeCellTarget =
			"GlobalIlluminationProbeCellIndices";

		for (const char* rendererPath : rendererPaths)
		{
			const YAML::Node renderer = YAML::Load(
				ReadContractText(contentRoot / rendererPath));
			const YAML::Node renderTargets = renderer["renderTargets"];
			const YAML::Node frame = renderer["frame"];
			Require(renderTargets && renderTargets.IsSequence() &&
				frame && frame.IsSequence(),
				std::string(rendererPath) +
					" should expose render-target and frame sequences");

			YAML::Node target;
			for (const YAML::Node& candidate : renderTargets)
			{
				if (candidate["name"] &&
					candidate["name"].as<std::string>() == probeCellTarget)
				{
					target = candidate;
					break;
				}
			}
			Require(target &&
				target["format"].as<std::string>() ==
					"R32G32B32A32_SFLOAT" &&
				target["width"].as<std::string>() == "RenderWidth/2" &&
				target["height"].as<std::string>() == "RenderHeight/2" &&
				target["bIsCompatibleWithComputeShaders"].as<bool>(),
				std::string(rendererPath) +
					" must define the quarter-area four-subpixel probe-cell index target");
			YAML::Node depthBuffer;
			for (const YAML::Node& candidate : renderTargets)
			{
				if (candidate["name"] &&
					candidate["name"].as<std::string>() == "DepthBuffer")
				{
					depthBuffer = candidate;
					break;
				}
			}
			Require(depthBuffer &&
				depthBuffer["format"].as<std::string>() ==
					"D32_SFLOAT_S8_UINT" &&
				depthBuffer["width"].as<std::string>() == "RenderWidth" &&
				depthBuffer["height"].as<std::string>() == "RenderHeight",
				std::string(rendererPath) +
					" GI resolve must retain full-resolution scene depth");

			uint32_t resolvePasses = 0u;
			uint32_t mainConsumers = 0u;
			size_t resolvePassIndex = frame.size();
			size_t firstMainConsumerIndex = frame.size();
			for (size_t passIndex = 0u; passIndex < frame.size(); ++passIndex)
			{
				const YAML::Node pass = frame[passIndex];
				const std::string name = pass["name"] ?
					pass["name"].as<std::string>() : std::string{};
				const YAML::Node attachments = pass["renderTargets"];
				if (name == "GlobalIlluminationResolve")
				{
					++resolvePasses;
					resolvePassIndex = passIndex;
					Require(
						GetSequenceMapping(attachments, "depthSampler") == "DepthBuffer" &&
						GetSequenceMapping(attachments, "probeCellIndices") ==
							probeCellTarget,
						std::string(rendererPath) +
							" GI resolve must write the packed subpixel probe-cell indices");
					continue;
				}

				const std::string tag =
					GetSequenceMapping(pass["string"], "Tag");
				if (name != "RenderScene")
				{
					continue;
				}
				if (tag == "Opaque" || tag == "Masked" || tag == "OpaqueAndMasked")
				{
					mainConsumers += tag == "OpaqueAndMasked" ? 2u : 1u;
					firstMainConsumerIndex =
						(std::min)(firstMainConsumerIndex, passIndex);
					Require(
						GetSequenceMapping(
							attachments,
							"globalIlluminationProbeCellIndicesSampler") ==
								probeCellTarget &&
						GetSequenceMapping(
							attachments,
							"globalIlluminationDepthSampler").empty(),
						std::string(rendererPath) + " " + tag +
							" must consume the authoritative probe-cell set without a full-resolution depth binding");
				}
				else
				{
					Require(
						GetSequenceMapping(
							attachments,
							"globalIlluminationProbeCellIndicesSampler").empty(),
						std::string(rendererPath) + " " + tag +
							" must not consume the main-pass probe-cell targets");
				}
			}

			Require(resolvePasses == 1u && mainConsumers == 2u &&
				resolvePassIndex < firstMainConsumerIndex,
				std::string(rendererPath) +
					" must resolve GI once before opaque and masked consumers");
		}
#endif
	}

	void TestPhysicalHdrFrameGraphContract()
	{
#if defined(SAILOR_TEST_SOURCE_DIR)
		const std::filesystem::path contentRoot =
			std::filesystem::path(SAILOR_TEST_SOURCE_DIR) / "Content";
		const char* rendererPaths[] =
		{
			"DefaultRenderer.renderer",
			"EditorCamera.renderer"
		};
		for (const char* rendererPath : rendererPaths)
		{
			const YAML::Node renderer = YAML::Load(
				ReadContractText(contentRoot / rendererPath));
			const YAML::Node renderTargets = renderer["renderTargets"];
			const YAML::Node frame = renderer["frame"];

			YAML::Node averageLuminance;
			for (const YAML::Node& target : renderTargets)
			{
				if (target["name"] &&
					target["name"].as<std::string>() == "AverageLuminance")
				{
					averageLuminance = target;
					break;
				}
			}
			Require(
				averageLuminance &&
					averageLuminance["format"].as<std::string>() == "R32_SFLOAT" &&
					averageLuminance["width"].as<std::string>() == "1" &&
					averageLuminance["height"].as<std::string>() == "1" &&
					averageLuminance["bIsCompatibleWithComputeShaders"].as<bool>(),
				std::string(rendererPath) +
					" must keep adapted luminance in a sampled R32 compute target");

			size_t eyeAdaptationIndex = frame.size();
			size_t bloomIndex = frame.size();
			size_t tonemappingIndex = frame.size();
			uint32_t eyeAdaptationCount = 0u;
			uint32_t bloomCount = 0u;
			uint32_t tonemappingCount = 0u;
			for (size_t passIndex = 0u; passIndex < frame.size(); ++passIndex)
			{
				const YAML::Node pass = frame[passIndex];
				const std::string name = pass["name"] ?
					pass["name"].as<std::string>() : std::string{};
				const std::string tag = pass["tag"] ?
					pass["tag"].as<std::string>() : std::string{};
				const YAML::Node attachments = pass["renderTargets"];
				if (name == "EyeAdaptation")
				{
					++eyeAdaptationCount;
					eyeAdaptationIndex = passIndex;
					Require(
						GetSequenceMapping(attachments, "hdrColor") == "Main" &&
							GetSequenceMapping(attachments, "averageLuminance") ==
								"AverageLuminance",
						std::string(rendererPath) +
							" must meter the unmodified HDR scene into AverageLuminance");
				}
				else if (name == "Bloom")
				{
					++bloomCount;
					bloomIndex = passIndex;
					Require(
						GetSequenceMapping(attachments, "bloom") == "Main" &&
							GetSequenceMapping(
								attachments,
								"averageLuminanceSampler") == "AverageLuminance",
						std::string(rendererPath) +
							" bloom must threshold in the metered scene space");
				}
				else if (name == "PostProcess" && tag == "Tonemapping")
				{
					++tonemappingCount;
					tonemappingIndex = passIndex;
					Require(
						GetSequenceMapping(pass["string"], "shader") ==
							"Shaders/Tonemapping.shader" &&
							GetSequenceMapping(attachments, "color") == "Secondary" &&
							GetSequenceMapping(attachments, "colorSampler") == "Main" &&
							GetSequenceMapping(
								attachments,
								"averageLuminanceSampler") == "AverageLuminance",
						std::string(rendererPath) +
							" tonemapping must consume the bloomed HDR scene and its meter");
				}
			}

			Require(
				eyeAdaptationCount == 1u &&
					bloomCount == 1u &&
					tonemappingCount == 1u &&
					eyeAdaptationIndex < bloomIndex &&
					bloomIndex < tonemappingIndex,
				std::string(rendererPath) +
					" must execute HDR metering, bloom, and tonemapping in that order");
		}
#endif
	}

	bool IsNear(float lhs, float rhs, float tolerance = 0.0001f)
	{
		return std::abs(lhs - rhs) <= tolerance;
	}

	void TestPhysicalDielectricTransport()
	{
		Require(IsNear(
				Raytracing::LightingModel::FresnelDielectric(
					1.0f,
					1.0f,
					1.5f),
				0.04f,
				0.00001f),
			"air-to-glass normal-incidence Fresnel reflectance must be 4 percent");
		Require(IsNear(
				Raytracing::LightingModel::FresnelDielectric(
					0.0f,
					1.0f,
					1.0f),
				0.0f),
			"an interface between matching IORs must not create a false reflection");
		Require(IsNear(
				Raytracing::LightingModel::FresnelDielectric(
					0.5f,
					1.5f,
					1.0f),
				1.0f),
				"glass-to-air transport above the critical angle must be total internal reflection");
		Require(IsNear(
				Raytracing::LightingModel::FresnelDielectric(
					1.0f,
					1.0f,
					1000000.0f),
				1.0f),
			"the glTF infinite-IOR compatibility value must reflect all incident energy");

		Raytracing::LightingModel::SampledData glass;
		glass.m_baseColor = glm::vec4(1.0f);
		glass.m_orm = glm::vec3(1.0f, 0.1f, 0.0f);
		glass.m_ior = 1.5f;
		glass.m_thicknessFactor = 1.0f;
		glass.m_transmission = 1.0f;
		const glm::vec3 normal(0.0f, 1.0f, 0.0f);
		const glm::vec3 normalView = normal;

		const auto sampleInterface = [&glass, &normal](
			const glm::vec3& viewDirection,
			float fromIor,
			float toIor,
			glm::vec2 randomSample)
		{
			struct Result
			{
				glm::vec3 m_term{};
				glm::vec3 m_direction{};
				float m_pdf = 0.0f;
				bool m_bTransmission = false;
				bool m_bSampled = false;
			};
			Result result;
			result.m_bSampled = Raytracing::LightingModel::Sample(
				glass,
				normal,
				viewDirection,
				fromIor,
				toIor,
				result.m_term,
				result.m_pdf,
				result.m_bTransmission,
				result.m_direction,
				randomSample,
				glm::vec2(0.999f, 0.5f));
			return result;
		};

		const auto entering = sampleInterface(
			normalView,
			1.0f,
			1.5f,
			glm::vec2(0.0f));
		const auto exiting = sampleInterface(
			normalView,
			1.5f,
			1.0f,
			glm::vec2(0.0f));
		Require(
			entering.m_bSampled && entering.m_bTransmission &&
			exiting.m_bSampled && exiting.m_bTransmission &&
			entering.m_pdf > 0.0f && exiting.m_pdf > 0.0f &&
			glm::dot(entering.m_direction, normal) < -0.999f &&
			glm::dot(exiting.m_direction, normal) < -0.999f,
			"a normal-incidence thick dielectric path must refract through both interfaces");
		Require(
			IsNear(entering.m_term.r, 1.0f / 2.25f, 0.001f) &&
				IsNear(exiting.m_term.r, 2.25f, 0.005f) &&
				IsNear(
					entering.m_term.r * exiting.m_term.r,
					1.0f,
					0.005f),
			"radiance-mode refraction must apply reciprocal eta-squared factors instead of unit throughput");

		glass.m_ior = 1.0f;
		const auto matchedIor = sampleInterface(
			normalView,
			1.0f,
			1.0f,
			glm::vec2(0.0f));
		Require(
			matchedIor.m_bSampled && matchedIor.m_bTransmission &&
			glm::length(matchedIor.m_direction + normalView) <= 0.0001f &&
			glm::length(matchedIor.m_term - glm::vec3(1.0f)) <= 0.0001f,
			"matching IORs must pass radiance straight through without a singular microfacet PDF");

		glass.m_ior = 1.5f;
		glass.m_orm.y = 0.6f;
		const glm::vec3 obliqueView = glm::normalize(
			glm::vec3(0.6f, 0.8f, 0.0f));
		bool bFoundFiniteTirReflection = false;
		for (uint32_t y = 1u; y < 32u && !bFoundFiniteTirReflection; ++y)
		{
			for (uint32_t x = 0u; x < 32u; ++x)
			{
				const auto tir = sampleInterface(
					obliqueView,
					1.5f,
					1.0f,
					glm::vec2(
						(static_cast<float>(x) + 0.5f) / 32.0f,
						(static_cast<float>(y) + 0.5f) / 32.0f));
				bFoundFiniteTirReflection =
					tir.m_bSampled && !tir.m_bTransmission &&
					tir.m_pdf > 0.0f && std::isfinite(tir.m_pdf) &&
					std::isfinite(tir.m_term.x) &&
					std::isfinite(tir.m_term.y) &&
					std::isfinite(tir.m_term.z) &&
					glm::dot(tir.m_direction, normal) > 0.0f;
				if (bFoundFiniteTirReflection)
				{
					break;
				}
			}
		}
		Require(bFoundFiniteTirReflection,
			"a transmission sample that reaches total internal reflection must become a finite reflected path");
	}

	void TestLayeredGltfTransport()
	{
		const glm::vec3 normal(0.0f, 1.0f, 0.0f);
		const glm::vec3 viewDirection = normal;
		const glm::vec3 lightDirection = normal;

		Raytracing::LightingModel::SampledData metallicRoughness;
		metallicRoughness.m_baseColor =
			glm::vec4(0.72f, 0.41f, 0.18f, 1.0f);
		metallicRoughness.m_orm = glm::vec3(1.0f, 0.47f, 0.0f);
		metallicRoughness.m_ior = 1.5f;
		const glm::vec3 mixedView = glm::normalize(
			glm::vec3(0.6f, 0.8f, 0.0f));
		const glm::vec3 mixedLight = glm::normalize(
			glm::vec3(-0.2f, 0.98f, 0.0f));
		const glm::vec3 dielectricResponse =
			Raytracing::LightingModel::CalculateBRDFCosineWeighted(
				mixedView,
				normal,
				mixedLight,
				metallicRoughness,
				1.0f,
				1.5f);
		metallicRoughness.m_orm.z = 1.0f;
		const glm::vec3 metalResponse =
			Raytracing::LightingModel::CalculateBRDFCosineWeighted(
				mixedView,
				normal,
				mixedLight,
				metallicRoughness,
				1.0f,
				1.5f);
		metallicRoughness.m_orm.z = 0.5f;
		const glm::vec3 mixedResponse =
			Raytracing::LightingModel::CalculateBRDFCosineWeighted(
				mixedView,
				normal,
				mixedLight,
				metallicRoughness,
				1.0f,
				1.5f);
		Require(
			glm::length(mixedResponse -
				glm::mix(dielectricResponse, metalResponse, 0.5f)) <=
				0.00001f,
			"intermediate metalness must linearly mix the complete dielectric and metallic BRDF endpoints");

		const float grazingSheenVisibility =
			Raytracing::LightingModel::VisibilitySheen(
				0.05f,
				0.05f,
				0.5f);
		Require(
			IsNear(grazingSheenVisibility, 2.3525f, 0.001f),
			"Charlie visibility must retain its finite grazing response instead of clipping the sheen BRDF");

		Raytracing::LightingModel::SampledData clearcoat;
		clearcoat.m_baseColor = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
		clearcoat.m_orm = glm::vec3(1.0f, 0.45f, 0.0f);
		clearcoat.m_ior = 1.0f;
		clearcoat.m_clearcoatNormal = normal;
		clearcoat.m_clearcoatFactor = 1.0f;
		clearcoat.m_clearcoatRoughness = 0.35f;
		clearcoat.m_emissive = glm::vec3(10.0f, 5.0f, 2.0f);

		const glm::vec3 coatedResponse =
			Raytracing::LightingModel::CalculateBRDFCosineWeighted(
				viewDirection,
				normal,
				lightDirection,
				clearcoat,
				1.0f,
				1.0f);
		const glm::vec3 coatedEmission =
			Raytracing::LightingModel::CalculateEmittedRadiance(
				clearcoat,
				normal,
				viewDirection);
		Require(
			coatedResponse.r > 0.0f &&
			IsNear(coatedResponse.r, coatedResponse.g, 0.00001f) &&
			IsNear(coatedResponse.g, coatedResponse.b, 0.00001f),
			"a clearcoat layer over a non-reflecting base must produce a neutral microfacet reflection");
		Require(
			glm::length(coatedEmission -
				glm::vec3(9.6f, 4.8f, 1.92f)) <= 0.0001f,
			"normal-incidence clearcoat must transmit 96 percent of base emission through its Fresnel layer");

		const glm::vec3 obliqueView = glm::normalize(
			glm::vec3(0.8f, 0.6f, 0.0f));
		const glm::vec3 obliqueHalfVector = glm::normalize(
			obliqueView + lightDirection);
		const float obliqueViewCosine = glm::dot(normal, obliqueView);
		const float obliqueLightCosine = glm::dot(normal, lightDirection);
		const float obliqueViewHalfCosine = glm::abs(glm::dot(
			obliqueView,
			obliqueHalfVector));
		const float expectedClearcoatWeight =
			Raytracing::LightingModel::FresnelSchlick(
				obliqueViewHalfCosine,
				glm::vec3(0.04f)).x;
		const float expectedClearcoatResponse = expectedClearcoatWeight *
			Raytracing::LightingModel::DistributionGGX(
				normal,
				obliqueHalfVector,
				clearcoat.m_clearcoatRoughness) *
			Raytracing::LightingModel::GeometrySmithGGXCorrelated(
				obliqueLightCosine,
				obliqueViewCosine,
				clearcoat.m_clearcoatRoughness) /
			(4.0f * obliqueLightCosine * obliqueViewCosine) *
			obliqueLightCosine;
		const glm::vec3 obliqueClearcoatResponse =
			Raytracing::LightingModel::CalculateBRDFCosineWeighted(
				obliqueView,
				normal,
				lightDirection,
				clearcoat,
				1.0f,
				1.0f);
		Require(
			IsNear(
				obliqueClearcoatResponse.r,
				expectedClearcoatResponse,
				0.00001f),
			"direct clearcoat attenuation must use the per-light view-half Fresnel term");

		Raytracing::LightingModel::SampledData sheen;
		sheen.m_baseColor = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
		sheen.m_orm = glm::vec3(1.0f, 0.7f, 0.0f);
		sheen.m_ior = 1.0f;
		sheen.m_sheenColor = glm::vec3(0.8f, 0.1f, 0.0f);
		sheen.m_sheenRoughness = 0.65f;
		const glm::vec3 grazingView = glm::normalize(
			glm::vec3(0.95f, 0.31225f, 0.0f));
		const glm::vec3 grazingLight = grazingView;
		const glm::vec3 sheenResponse =
			Raytracing::LightingModel::CalculateBRDFCosineWeighted(
				grazingView,
				normal,
				grazingLight,
				sheen,
				1.0f,
				1.0f);
		Require(
			sheenResponse.r > sheenResponse.g * 4.0f &&
			sheenResponse.g > 0.0f &&
			IsNear(sheenResponse.b, 0.0f, 0.000001f),
			"Charlie sheen must preserve its authored color in the grazing reflection lobe");

		Raytracing::LightingModel::SampledData layered;
		layered.m_baseColor = glm::vec4(0.45f, 0.32f, 0.18f, 1.0f);
		layered.m_orm = glm::vec3(1.0f, 0.55f, 0.0f);
		layered.m_ior = 1.5f;
		layered.m_sheenColor = glm::vec3(0.3f, 0.12f, 0.04f);
		layered.m_sheenRoughness = 0.7f;
		layered.m_clearcoatNormal = normal;
		layered.m_clearcoatFactor = 0.65f;
		layered.m_clearcoatRoughness = 0.4f;
		uint32_t finiteSamples = 0u;
		glm::vec3 accumulatedThroughput(0.0f);
		for (uint32_t sampleIndex = 0u; sampleIndex < 2048u;
			++sampleIndex)
		{
			const glm::vec2 randomSample(
				(static_cast<float>(sampleIndex % 64u) + 0.5f) / 64.0f,
				(static_cast<float>(sampleIndex / 64u) + 0.5f) / 32.0f);
			const glm::vec2 selectionSample(
				(static_cast<float>(sampleIndex) + 0.5f) / 2048.0f,
				0.5f);
			glm::vec3 term{};
			glm::vec3 direction{};
			float pdf = 0.0f;
			bool bTransmission = false;
			if (!Raytracing::LightingModel::Sample(
					layered,
					normal,
					viewDirection,
					1.0f,
					1.5f,
					term,
					pdf,
					bTransmission,
					direction,
					randomSample,
					selectionSample))
			{
				continue;
			}
			const float evaluatedPdf =
				Raytracing::LightingModel::ReflectionPdf(
					layered,
					normal,
					viewDirection,
					direction);
			Require(
				!bTransmission && pdf > 0.0f &&
				std::isfinite(pdf) &&
				IsNear(pdf, evaluatedPdf, 0.00001f) &&
				std::isfinite(term.x) &&
				std::isfinite(term.y) &&
				std::isfinite(term.z) &&
				glm::all(glm::greaterThanEqual(
					term,
					glm::vec3(0.0f))),
				"layered clearcoat and sheen samples must report the finite mixture PDF used by their throughput");
			accumulatedThroughput += term;
			++finiteSamples;
		}
		Require(
			finiteSamples > 1500u &&
			std::isfinite(accumulatedThroughput.x) &&
			std::isfinite(accumulatedThroughput.y) &&
			std::isfinite(accumulatedThroughput.z) &&
			glm::dot(accumulatedThroughput, glm::vec3(1.0f)) > 0.0f,
			"the layered glTF BSDF must sample all reflective energy without collapsing into rejected or invalid paths");
	}

	template<typename TTest>
	void RunTest(const char* name, TTest&& test)
	{
		g_currentTestName = name;
		std::cout << "[ RUN      ] " << name << std::endl;
		test();
		std::cout << "[       OK ] " << name << std::endl;
	}

	GIProbesData MakeVolume(float coefficient, uint64_t lightingHash)
	{
		GIProbesData data;
		data.m_volumeMin = glm::vec3(0.0f);
		data.m_volumeMax = glm::vec3(1.0f);
		data.m_transportHash = 0x12345678ull;
		data.m_lightingHash = lightingHash;
		data.m_sourceWorldHash = 0xaabbccddull;
		data.m_stateName = "Test State";
		data.m_bakerVersion = "GlobalIlluminationContractTests";
		data.m_diagnostics.m_averageValidity = 1.0f;

		GIProbeBrick brick;
		brick.m_min = data.m_volumeMin;
		brick.m_max = data.m_volumeMax;
		brick.m_probeCounts = glm::uvec3(2u);
		brick.m_probeCount = 8u;
		data.m_bricks.Add(brick);

		for (uint32_t z = 0u; z < 2u; ++z)
		{
			for (uint32_t y = 0u; y < 2u; ++y)
			{
				for (uint32_t x = 0u; x < 2u; ++x)
				{
					GIProbe probe;
					probe.m_position = glm::vec3(x, y, z);
					probe.m_irradiance[0] = glm::vec3(coefficient);
					for (glm::vec2& visibility : probe.m_visibility)
					{
						visibility = glm::vec2(100.0f, 10000.0f);
					}
					for (uint32_t directionIndex = 0u;
						directionIndex < GIProbeVisibilityDirectionCount;
						++directionIndex)
					{
						probe.m_environmentVisibility[directionIndex] =
							0.1f * static_cast<float>(directionIndex + 1u);
					}
					data.m_probes.Add(std::move(probe));
				}
			}
		}
		data.m_layoutHash = ComputeGIProbesLayoutHash(data);
		data.m_representationHash = ComputeGIProbesRepresentationHash(
			data.m_formatVersion,
			data.m_shOrder,
			data.m_compression);
		return data;
	}

	GIProbesData MakeVisualVolume(
		const char* stateName,
		const glm::vec3& irradiance,
		uint64_t lightingHash)
	{
		GIProbesData data = MakeVolume(0.0f, lightingHash);
		data.m_stateName = stateName;
		data.m_bakerVersion = "Sailor visual-test fixture generator";
		data.m_sourceWorldHash = 0x155155155ull;
		data.m_volumeMin = glm::vec3(-90.0f, -15.0f, -90.0f);
		data.m_volumeMax = glm::vec3(90.0f, 90.0f, 90.0f);
		data.m_bakeSettings.m_raysPerProbe = 64u;
		data.m_bakeSettings.m_bounceCount = 2u;
		data.m_bakeSettings.m_randomSeed = 155u;
		data.m_bakeSettings.m_maxSubdivisionLevel = 0u;
		data.m_bakeSettings.m_minProbeSpacing = 90.0f;
		data.m_bakeSettings.m_maxRayDistance = 500.0f;
		data.m_bricks[0].m_min = data.m_volumeMin;
		data.m_bricks[0].m_max = data.m_volumeMax;
		constexpr float ShConstant = 0.2820947918f;
		for (uint32_t z = 0u; z < 2u; ++z)
		{
			for (uint32_t y = 0u; y < 2u; ++y)
			{
				for (uint32_t x = 0u; x < 2u; ++x)
				{
					const uint32_t index = x + 2u * (y + 2u * z);
					auto& probe = data.m_probes[index];
					probe.m_position = glm::mix(
						data.m_volumeMin,
						data.m_volumeMax,
						glm::vec3(x, y, z));
					probe.m_irradiance = {};
					probe.m_irradiance[0] = irradiance / ShConstant;
					for (glm::vec2& visibility : probe.m_visibility)
					{
						visibility = glm::vec2(500.0f, 250000.0f);
					}
				}
			}
		}
		data.m_layoutHash = ComputeGIProbesLayoutHash(data);
		return data;
	}

	MaterialPtr MakeDiffuseFixtureMaterial(
		const Memory::ObjectAllocatorPtr& allocator,
		const glm::vec3& color)
	{
		MaterialPtr material = MaterialPtr::Make(allocator, FileId::Invalid);
		material->SetUniform(
			"material.baseColorFactor"_h,
			glm::vec4(color, 1.0f));
		material->SetUniform("material.metallicFactor"_h, 0.0f);
		material->SetUniform("material.roughnessFactor"_h, 1.0f);
		return material;
	}

	class CpuTextureFixture final : public Texture
	{
	public:
		explicit CpuTextureFixture(FileId fileId) : Texture(fileId) {}

		void SetPixel(const glm::u8vec4& pixel)
		{
			m_width = 1;
			m_height = 1;
			m_mipLevels = 1u;
			TVector<uint8_t> data(4u);
			for (glm::length_t component = 0; component < 4; ++component)
			{
				data[component] = pixel[component];
			}
			SetDecodedData(std::move(data));
		}
	};

	struct EveningLandscapeRaytracingFixture final
	{
		Memory::ObjectAllocatorPtr m_allocator{};
		TVector<MaterialPtr> m_materials{};
		TVector<Raytracing::PathTracer::TLASInstance> m_instances{};
		TVector<Raytracing::LightProxy> m_lights{};
		TSharedPtr<TVector<Math::Triangle>> m_triangles{};
		TSharedPtr<Raytracing::BVH> m_blas{};
		Math::AABB m_bounds{};
	};

	class CapturedGiTestMaterial final : public Material
	{
	public:
		CapturedGiTestMaterial() : Material(FileId::Invalid) {}
		bool IsReady() const override { return true; }
	};

	class CapturedGiTestModel final : public Model
	{
	public:
		explicit CapturedGiTestModel(const EveningLandscapeRaytracingFixture& fixture) : Model(FileId::Invalid)
		{
			m_boundsAabb = fixture.m_bounds;
			auto data = TSharedPtr<BLASData>::Make();
			data->m_triangles = TSharedPtr<TVector<Math::Triangle>>::Make(*fixture.m_triangles);
			data->m_blas = fixture.m_blas;
			data->m_bounds = fixture.m_bounds;
			data->m_materialSlots = static_cast<uint32_t>(fixture.m_materials.Num());
			auto geometry = TSharedPtr<BLASGeometry>::Make();
			geometry->m_instances.Add({ data });
			m_blasGeometry = std::move(geometry);
			m_meshes.Add(RHI::RHIMeshPtr::Make());
			Flush();
		}
	};

	EveningLandscapeRaytracingFixture
	MakeEveningLandscapeRaytracingFixture()
	{
		using namespace GlobalIlluminationLandscapeTestScene;
		EveningLandscapeRaytracingFixture fixture;
		fixture.m_allocator = Memory::ObjectAllocatorPtr::Make(
			Memory::EAllocationPolicy::SharedMemory_MultiThreaded);
		fixture.m_materials.Add(MakeDiffuseFixtureMaterial(
			fixture.m_allocator,
			glm::vec3(0.34f, 0.40f, 0.24f)));
		fixture.m_materials.Add(MakeDiffuseFixtureMaterial(
			fixture.m_allocator,
			glm::vec3(0.10f, 0.12f, 0.16f)));
		fixture.m_materials.Add(MakeDiffuseFixtureMaterial(
			fixture.m_allocator,
			glm::vec3(0.92f, 0.24f, 0.055f)));
		fixture.m_materials.Add(MakeDiffuseFixtureMaterial(
			fixture.m_allocator,
			glm::vec3(0.56f, 0.66f, 0.78f)));

		TVector<Math::Triangle> triangles;
		BuildBakeTriangles(triangles, fixture.m_bounds);
		fixture.m_triangles =
			TSharedPtr<TVector<Math::Triangle>>::Make(std::move(triangles));
		fixture.m_blas = TSharedPtr<Raytracing::BVH>::Make(
			static_cast<uint32_t>(fixture.m_triangles->Num()));
		BuildBakeBlas(*fixture.m_blas, *fixture.m_triangles);

		Raytracing::PathTracer::TLASInstance instance;
		instance.m_triangles = fixture.m_triangles;
		instance.m_blas = fixture.m_blas;
		instance.m_worldBounds = fixture.m_bounds;
		instance.m_worldMatrix = glm::mat4(1.0f);
		instance.m_inverseWorldMatrix = glm::mat4(1.0f);
		instance.m_materialBaseOffset = 0;
		fixture.m_instances.Add(std::move(instance));

		Raytracing::LightProxy light;
		light.m_type = ELightType::Directional;
		light.m_direction = GetEveningLightDirection();
		light.m_intensity = GetEveningSunIlluminance();
		light.m_indirectLightingIntensity = 1.0f;
		fixture.m_lights.Add(std::move(light));
		return fixture;
	}

	GIProbesData MakeEveningLandscapeBounceVolume()
	{
		EveningLandscapeRaytracingFixture fixture =
			MakeEveningLandscapeRaytracingFixture();
		GIProbesBakeSettings settings;
		settings.m_raysPerProbe = 256u;
		settings.m_bounceCount = 3u;
		settings.m_randomSeed = 155u;
		settings.m_maxSubdivisionLevel = 3u;
		settings.m_minProbeSpacing = 5.0f;
		settings.m_normalBias = 0.04f;
		settings.m_viewBias = 0.02f;
		settings.m_maxRayDistance = 120.0f;
		settings.m_bIncludeSky = false;
		settings.m_bIncludeEmissive = false;
		settings.m_bIncludeDirectLighting = true;

		Raytracing::GIProbesPathTracer pathTracer;
		Require(pathTracer.Initialize(
				fixture.m_instances,
				fixture.m_materials,
				fixture.m_lights,
				settings,
				glm::vec3(0.0f)),
			"the evening landscape fixture must initialize the CPU path tracer");

		GIProbesBakeRequest request;
		request.m_stateName = "Evening Landscape Bounce";
		request.m_bakerVersion =
			"Sailor deterministic evening-landscape visual fixture/1";
		request.m_volumeMin = glm::vec3(-22.0f, -6.0f, -18.0f);
		request.m_volumeMax = glm::vec3(22.0f, 16.0f, 18.0f);
		request.m_settings = settings;
		request.m_sceneGeometryBounds.Add(fixture.m_bounds);
		request.m_sourceWorldHash = 0x155e11e71a9d5ca3ull;
		GIProbesBakeResult result = GIProbesBaker::Bake(request, pathTracer);
		Require(result.IsSuccess(),
			"the evening landscape visual fixture must bake: " +
				result.m_diagnostic);
		result.m_data->m_diagnostics.m_message =
			"Evening landscape: the receiver's sun ray is occluded by the ridge; "
			"stored irradiance comes from reflected light, including the sunlit cliff.";
		result.m_data->m_diagnostics.m_bakeDurationSeconds = 0.0f;
		std::string diagnostic;
		Require(result.m_data->Validate(diagnostic),
			"the generated evening landscape state must validate: " + diagnostic);
		return std::move(*result.m_data);
	}

	int GenerateVisualAssets(const std::filesystem::path& outputDirectory)
	{
		std::error_code error;
		std::filesystem::create_directories(outputDirectory, error);
		if (error)
		{
			std::cerr << "Cannot create visual fixture directory: " <<
				error.message() << std::endl;
			return 1;
		}
		struct Fixture final
		{
			const char* m_filename = nullptr;
			const char* m_stateName = nullptr;
			glm::vec3 m_irradiance{};
			uint64_t m_lightingHash = 0u;
		};
		const Fixture fixtures[] = {
			{ "Day.probes", "Day", glm::vec3(1.15f, 0.95f, 0.72f), 0x1001u },
			{ "Evening.probes", "Evening", glm::vec3(1.0f, 0.30f, 0.10f), 0x1002u },
			{ "Night.probes", "Night", glm::vec3(0.08f, 0.16f, 0.52f), 0x1003u },
			{ "Lamps.probes", "Lamps", glm::vec3(0.28f, 0.12f, 0.025f), 0x1004u }
		};
		for (const Fixture& fixture : fixtures)
		{
			std::string diagnostic;
			const std::filesystem::path outputPath =
				outputDirectory / fixture.m_filename;
			if (!GIProbesBinary::SaveAtomic(
					outputPath,
					MakeVisualVolume(
						fixture.m_stateName,
						fixture.m_irradiance,
						fixture.m_lightingHash),
					diagnostic))
			{
				std::cerr << "Cannot generate " << fixture.m_filename << ": " <<
					diagnostic << std::endl;
				return 1;
			}
			const GIProbesBinaryResult loaded =
				GIProbesBinary::Load(outputPath);
			if (!loaded.IsSuccess() ||
				loaded.m_data->m_stateName != fixture.m_stateName ||
				loaded.m_data->m_lightingHash != fixture.m_lightingHash)
			{
				std::cerr << "Cannot verify " << fixture.m_filename << ": " <<
					loaded.m_diagnostic << std::endl;
				return 1;
			}
		}

		const std::filesystem::path eveningLandscapePath =
			outputDirectory / "EveningLandscapeBounce.probes";
		std::string diagnostic;
		if (!GIProbesBinary::SaveAtomic(
				eveningLandscapePath,
				MakeEveningLandscapeBounceVolume(),
				diagnostic))
		{
			std::cerr << "Cannot generate EveningLandscapeBounce.probes: " <<
				diagnostic << std::endl;
			return 1;
		}
		const GIProbesBinaryResult eveningLandscape =
			GIProbesBinary::Load(eveningLandscapePath);
		if (!eveningLandscape.IsSuccess() ||
			eveningLandscape.m_data->m_stateName !=
				"Evening Landscape Bounce" ||
			eveningLandscape.m_data->m_probes.Num() < 64u)
		{
			std::cerr << "Cannot verify EveningLandscapeBounce.probes: " <<
				eveningLandscape.m_diagnostic << std::endl;
			return 1;
		}
		std::cout << "Generated deterministic GI visual fixtures in " <<
			outputDirectory << std::endl;
		return 0;
	}

	FileId ParseFileId(const char* value)
	{
		FileId result;
		result.Deserialize(YAML::Node(value));
		return result;
	}

	class ConstantBakeRaySampler final : public IGIProbeBakeRaySampler
	{
	public:
		explicit ConstantBakeRaySampler(glm::vec3 radiance) :
			m_radiance(radiance)
		{}

		bool Sample(
			const glm::vec3&,
			const glm::vec3&,
			float maxDistance,
			uint32_t,
			GIProbeBakeRaySample& outSample,
			std::string&, float = 0.0f) const override
		{
			m_irradianceSampleCount.fetch_add(1u, std::memory_order_relaxed);
			m_lastMaxDistance.store(maxDistance, std::memory_order_relaxed);
			outSample.m_radiance = m_radiance;
			outSample.m_distance = maxDistance;
			outSample.m_bHit = false;
			return true;
		}

		bool SampleVisibility(
			const glm::vec3&,
			const glm::vec3&,
			float maxDistance,
			uint32_t,
			GIProbeBakeRaySample& outSample,
			std::string&) const override
		{
			m_visibilitySampleCount.fetch_add(1u, std::memory_order_relaxed);
			m_lastMaxDistance.store(maxDistance, std::memory_order_relaxed);
			outSample.m_radiance = m_radiance;
			outSample.m_distance = maxDistance;
			outSample.m_bHit = false;
			return true;
		}

		float GetLastMaxDistance() const noexcept
		{
			return m_lastMaxDistance.load(std::memory_order_relaxed);
		}

		uint64_t GetIrradianceSampleCount() const noexcept
		{
			return m_irradianceSampleCount.load(std::memory_order_relaxed);
		}

		uint64_t GetVisibilitySampleCount() const noexcept
		{
			return m_visibilitySampleCount.load(std::memory_order_relaxed);
		}

	private:
		glm::vec3 m_radiance{};
		mutable std::atomic<float> m_lastMaxDistance{ 0.0f };
		mutable std::atomic<uint64_t> m_irradianceSampleCount{ 0u };
		mutable std::atomic<uint64_t> m_visibilitySampleCount{ 0u };
	};

	class AnalyticSphereSampler : public IGIProbeBakeRaySampler
	{
	public:
		bool Sample(const glm::vec3&, const glm::vec3& direction, float maxDistance,
			uint32_t, GIProbeBakeRaySample& outSample, std::string&, float = 0.0f) const override
		{
			++m_sampleCount;
			// Three independent analytic fields: a constant sphere and its two hemispheres.
			outSample = {};
			outSample.m_radiance = glm::vec3(1.0f, direction.y > 0.0f ? 1.0f : 0.0f,
				direction.y < 0.0f ? 1.0f : 0.0f);
			outSample.m_distance = maxDistance;
			return true;
		}

		bool SampleVisibility(const glm::vec3&, const glm::vec3&, float maxDistance,
			uint32_t, GIProbeBakeRaySample& outSample, std::string&) const override
		{
			outSample = {};
			outSample.m_distance = maxDistance;
			return true;
		}

		uint64_t GetSampleCount() const
		{
			return m_sampleCount.load();
		}

	private:
		mutable std::atomic<uint64_t> m_sampleCount{ 0u };
	};

	// Records the production accumulator's primary inputs; only used by single-threaded range tests.
	class ProgressiveDirectionProbe final : public AnalyticSphereSampler
	{
	public:
		struct PrimarySample
		{
			glm::vec3 m_uniformDirection;
			glm::vec3 m_direction;
			float m_pdf;
			uint32_t m_randomSeed;
		};

		explicit ProgressiveDirectionProbe(const Raytracing::GIProbesPathTracer* sampler = nullptr) :
			m_sampler(sampler)
		{}

		bool SamplePrimaryDirection(const glm::vec3& uniformDirection, uint32_t sampleIndex,
			uint32_t sampleCount, uint32_t randomSeed, glm::vec3& outDirection, float& outPdf,
			std::string& outDiagnostic) const override
		{
			const bool success = m_sampler ?
				m_sampler->SamplePrimaryDirection(uniformDirection, sampleIndex, sampleCount,
					randomSeed, outDirection, outPdf, outDiagnostic) :
				IGIProbeBakeRaySampler::SamplePrimaryDirection(uniformDirection, sampleIndex, sampleCount,
					randomSeed, outDirection, outPdf, outDiagnostic);
			if (success)
			{
				m_samples.Add({ uniformDirection, outDirection, outPdf, randomSeed });
			}
			return success;
		}

		mutable TVector<PrimarySample> m_samples;

	private:
		const Raytracing::GIProbesPathTracer* m_sampler;
	};

	class SeedDrivenBakeRaySampler final : public IGIProbeBakeRaySampler
	{
	public:
		bool Sample(
			const glm::vec3&,
			const glm::vec3&,
			float maxDistance,
			uint32_t randomSeed,
			GIProbeBakeRaySample& outSample,
			std::string&, float = 0.0f) const override
		{
			const float value = static_cast<float>(randomSeed & 0xffffu) /
				65535.0f;
			outSample.m_radiance = glm::vec3(
				value,
				value * value,
				1.0f - value);
			outSample.m_distance = maxDistance;
			outSample.m_bHit = false;
			return true;
		}
	};

	class FailingBakeRaySampler final : public IGIProbeBakeRaySampler
	{
	public:
		bool Sample(
			const glm::vec3&,
			const glm::vec3&,
			float,
			uint32_t,
			GIProbeBakeRaySample&,
			std::string& outDiagnostic, float = 0.0f) const override
		{
			outDiagnostic = "intentional runtime GI sampler failure";
			return false;
		}
	};

	class ConcurrentFailureSampler final : public IGIProbeBakeRaySampler
	{
	public:
		enum class Failure
		{
			ReturnFalse,
			StandardException,
			UnknownException,
			Mixed
		};

		ConcurrentFailureSampler(Failure failure, uint32_t expectedThreads) :
			m_failure(failure), m_expectedThreads(expectedThreads)
		{}

		bool Sample(const glm::vec3&, const glm::vec3&, float, uint32_t,
			GIProbeBakeRaySample&, std::string& outDiagnostic, float = 0.0f) const override
		{
			struct Completion
			{
				std::atomic<uint32_t>& m_count;
				~Completion()
				{
					m_count.fetch_add(1u, std::memory_order_release);
				}
			} completion{ m_completed };
			uint32_t ticket;
			{
				std::unique_lock<std::mutex> lock(m_mutex);
				ticket = static_cast<uint32_t>(m_threads.size());
				m_threads.insert(std::this_thread::get_id());
				if (m_threads.size() == m_expectedThreads)
				{
					m_released = true;
					m_condition.notify_all();
				}
				else if (!m_condition.wait_for(lock, std::chrono::seconds(5), [this]() { return m_released; }))
				{
					m_timedOut = true;
					m_released = true;
					m_condition.notify_all();
					outDiagnostic = "the failing bake workers did not all enter the sampler";
					return false;
				}
			}

			const Failure failure = m_failure == Failure::Mixed ?
				static_cast<Failure>(ticket % 3u) : m_failure;
			if (failure == Failure::StandardException)
			{
				throw std::runtime_error("intentional sampler exception " + std::to_string(ticket));
			}
			if (failure == Failure::UnknownException)
			{
				throw ticket;
			}
			outDiagnostic = "intentional sampler failure " + std::to_string(ticket);
			return false;
		}

		bool HasCompletedAllWorkers() const
		{
			const std::lock_guard<std::mutex> lock(m_mutex);
			return !m_timedOut && m_threads.size() == m_expectedThreads &&
				m_completed.load(std::memory_order_acquire) == m_expectedThreads;
		}

	private:
		Failure m_failure;
		uint32_t m_expectedThreads;
		mutable std::mutex m_mutex;
		mutable std::condition_variable m_condition;
		mutable std::set<std::thread::id> m_threads;
		mutable std::atomic<uint32_t> m_completed{ 0u };
		mutable bool m_released = false;
		mutable bool m_timedOut = false;
	};

	class CancellingBakeRaySampler final : public IGIProbeBakeRaySampler
	{
	public:
		explicit CancellingBakeRaySampler(std::atomic<bool>& cancel) :
			m_cancel(cancel)
		{}

		bool Sample(
			const glm::vec3&,
			const glm::vec3&,
			float maxDistance,
			uint32_t,
			GIProbeBakeRaySample& outSample,
			std::string& outDiagnostic, float = 0.0f) const override
		{
			outSample.m_radiance = glm::vec3(1.0f);
			outSample.m_distance = maxDistance;
			outSample.m_bHit = false;
			outDiagnostic.clear();
			if (++m_sampleCount == 2u)
			{
				m_cancel.store(true, std::memory_order_release);
			}
			return true;
		}

	private:
		std::atomic<bool>& m_cancel;
		mutable uint32_t m_sampleCount = 0u;
	};

	class PdfWeightedPrimaryDirectionSampler final :
		public IGIProbeBakeRaySampler
	{
	public:
		bool SamplePrimaryDirection(
			const glm::vec3&,
			uint32_t sampleIndex,
			uint32_t,
			uint32_t,
			glm::vec3& outDirection,
			float& outPdf,
			std::string& outDiagnostic) const override
		{
			const bool bUpper = (sampleIndex & 1u) == 0u;
			outDirection = bUpper ?
				glm::vec3(0.0f, 1.0f, 0.0f) :
				glm::vec3(0.0f, -1.0f, 0.0f);
			outPdf = bUpper ? UpperPdf : LowerPdf;
			outDiagnostic.clear();
			return true;
		}

		bool Sample(
			const glm::vec3&,
			const glm::vec3& direction,
			float maxDistance,
			uint32_t,
			GIProbeBakeRaySample& outSample,
			std::string& outDiagnostic, float = 0.0f) const override
		{
			const float pdf = direction.y >= 0.0f ? UpperPdf : LowerPdf;
			outSample.m_radiance = glm::vec3(pdf * RadianceOverPdf);
			outSample.m_distance = maxDistance;
			outSample.m_bHit = false;
			outDiagnostic.clear();
			return true;
		}

		static constexpr float RadianceOverPdf = 4.0f;

	private:
		static constexpr float UpperPdf =
			1.0f / (16.0f * 3.14159265358979323846f);
		static constexpr float LowerPdf =
			1.0f / (8.0f * 3.14159265358979323846f);
	};

	class ConcurrentSeedDrivenBakeRaySampler final :
		public IGIProbeBakeRaySampler
	{
	public:
		explicit ConcurrentSeedDrivenBakeRaySampler(uint32_t expectedThreads) :
			m_expectedThreads(expectedThreads)
		{}

		bool Sample(
			const glm::vec3&,
			const glm::vec3&,
			float maxDistance,
			uint32_t randomSeed,
			GIProbeBakeRaySample& outSample,
			std::string& outDiagnostic, float = 0.0f) const override
		{
			{
				std::unique_lock<std::mutex> lock(m_mutex);
				m_threads.insert(std::this_thread::get_id());
				if (m_threads.size() >= m_expectedThreads)
				{
					m_released = true;
					m_condition.notify_all();
				}
				else if (!m_condition.wait_for(
						lock,
						std::chrono::seconds(2),
						[this]() { return m_released; }))
				{
					outDiagnostic =
						"the configured bake threads did not execute concurrently";
					return false;
				}
			}

			const float value = static_cast<float>(randomSeed & 0xffffu) /
				65535.0f;
			outSample.m_radiance = glm::vec3(
				value,
				value * value,
				1.0f - value);
			outSample.m_distance = maxDistance;
			outSample.m_bHit = false;
			outDiagnostic.clear();
			return true;
		}

		size_t GetObservedThreadCount() const
		{
			const std::lock_guard<std::mutex> lock(m_mutex);
			return m_threads.size();
		}

	private:
		uint32_t m_expectedThreads = 1u;
		mutable std::mutex m_mutex;
		mutable std::condition_variable m_condition;
		mutable std::set<std::thread::id> m_threads;
		mutable bool m_released = false;
	};

	bool HasSameFloatBits(float lhs, float rhs)
	{
		return std::bit_cast<uint32_t>(lhs) == std::bit_cast<uint32_t>(rhs);
	}

	bool HasSameVectorBits(const glm::vec2& lhs, const glm::vec2& rhs)
	{
		return HasSameFloatBits(lhs.x, rhs.x) &&
			HasSameFloatBits(lhs.y, rhs.y);
	}

	bool HasSameVectorBits(const glm::vec3& lhs, const glm::vec3& rhs)
	{
		return HasSameFloatBits(lhs.x, rhs.x) &&
			HasSameFloatBits(lhs.y, rhs.y) &&
			HasSameFloatBits(lhs.z, rhs.z);
	}

	bool HasSameProbeBits(
		const GIProbe& lhs,
		const GIProbe& rhs)
	{
		if (!HasSameVectorBits(lhs.m_position, rhs.m_position) ||
			!HasSameVectorBits(lhs.m_relocationOffset, rhs.m_relocationOffset) ||
			!HasSameFloatBits(lhs.m_validity, rhs.m_validity) ||
			lhs.m_flags != rhs.m_flags)
		{
			return false;
		}
		for (size_t index = 0u; index < lhs.m_irradiance.size(); ++index)
		{
			if (!HasSameVectorBits(
					lhs.m_irradiance[index],
					rhs.m_irradiance[index]))
			{
				return false;
			}
		}
		for (size_t index = 0u; index < lhs.m_visibility.size(); ++index)
		{
			if (!HasSameVectorBits(
					lhs.m_visibility[index],
					rhs.m_visibility[index]))
			{
				return false;
			}
			if (!HasSameFloatBits(
					lhs.m_environmentVisibility[index],
					rhs.m_environmentVisibility[index]))
			{
				return false;
			}
		}
		return true;
	}

	bool HasSameIrradianceBits(
		const GIProbe& lhs,
		const GIProbe& rhs)
	{
		for (size_t index = 0u; index < lhs.m_irradiance.size(); ++index)
		{
			if (!HasSameVectorBits(
					lhs.m_irradiance[index],
					rhs.m_irradiance[index]))
			{
				return false;
			}
		}
		return true;
	}

	bool HasSameTransportBits(
		const GIProbe& lhs,
		const GIProbe& rhs)
	{
		if (!HasSameVectorBits(lhs.m_position, rhs.m_position) ||
			!HasSameVectorBits(lhs.m_relocationOffset, rhs.m_relocationOffset) ||
			!HasSameFloatBits(lhs.m_validity, rhs.m_validity) ||
			lhs.m_flags != rhs.m_flags)
		{
			return false;
		}
		for (size_t index = 0u; index < lhs.m_visibility.size(); ++index)
		{
			if (!HasSameVectorBits(lhs.m_visibility[index], rhs.m_visibility[index]) ||
				!HasSameFloatBits(
					lhs.m_environmentVisibility[index],
					rhs.m_environmentVisibility[index]))
			{
				return false;
			}
		}
		return true;
	}

	class BoundaryRelocationSampler final : public IGIProbeBakeRaySampler
	{
	public:
		bool Sample(
			const glm::vec3&,
			const glm::vec3& direction,
			float maxDistance,
			uint32_t,
			GIProbeBakeRaySample& outSample,
			std::string&, float = 0.0f) const override
		{
			m_sampleCount.fetch_add(1u, std::memory_order_relaxed);
			const bool bPositiveXAxis = direction.x > 0.9999f &&
				std::abs(direction.y) < 0.0001f &&
				std::abs(direction.z) < 0.0001f;
			outSample.m_radiance = glm::vec3(0.25f);
			outSample.m_distance = bPositiveXAxis ? 0.0f : maxDistance;
			outSample.m_bHit = bPositiveXAxis;
			return true;
		}

		uint64_t GetSampleCount() const noexcept
		{
			return m_sampleCount.load(std::memory_order_relaxed);
		}

	private:
		mutable std::atomic<uint64_t> m_sampleCount{ 0u };
	};

	class ObliqueNearWallBakeRaySampler final :
		public IGIProbeBakeRaySampler
	{
	public:
		bool Sample(
			const glm::vec3& origin,
			const glm::vec3& direction,
			float maxDistance,
			uint32_t randomSeed,
			GIProbeBakeRaySample& outSample,
			std::string& outDiagnostic, float = 0.0f) const override
		{
			if (!SampleVisibility(
					origin,
					direction,
					maxDistance,
					randomSeed,
					outSample,
					outDiagnostic))
			{
				return false;
			}
			outSample.m_radiance = glm::vec3(0.25f);
			return true;
		}

		bool SampleVisibility(
			const glm::vec3& origin,
			const glm::vec3& direction,
			float maxDistance,
			uint32_t,
			GIProbeBakeRaySample& outSample,
			std::string& outDiagnostic) const override
		{
			outSample = {};
			outSample.m_distance = maxDistance;
			const glm::vec3 wallNormal = glm::normalize(
				glm::vec3(1.0f, 0.0f, 1.0f));
			const float alignment = glm::dot(direction, -wallNormal);
			// Model a small diagonal wall patch. None of the six signed-axis rays
			// can see it, while the fixed spherical transport directions can.
			if (alignment > 0.8f)
			{
				const float signedDistance =
					0.05f + glm::dot(origin, wallNormal);
				const float hitDistance = signedDistance / alignment;
				if (hitDistance >= 0.0f && hitDistance <= maxDistance)
				{
					outSample.m_bHit = true;
					outSample.m_distance = hitDistance;
				}
			}
			outDiagnostic.clear();
			return true;
		}
	};

	class HalfSpaceBakeRaySampler final : public IGIProbeBakeRaySampler
	{
	public:
		bool Sample(
			const glm::vec3& origin,
			const glm::vec3& direction,
			float maxDistance,
			uint32_t randomSeed,
			GIProbeBakeRaySample& outSample,
			std::string& outDiagnostic, float = 0.0f) const override
		{
			if (!SampleVisibility(
					origin,
					direction,
					maxDistance,
					randomSeed,
					outSample,
					outDiagnostic))
			{
				return false;
			}
			outSample.m_radiance = glm::vec3(0.25f);
			return true;
		}

		bool SampleVisibility(
			const glm::vec3& origin,
			const glm::vec3& direction,
			float maxDistance,
			uint32_t,
			GIProbeBakeRaySample& outSample,
			std::string& outDiagnostic) const override
		{
			outSample = {};
			outSample.m_distance = maxDistance;
			const bool bFromNegativeSide = origin.x < -0.0001f &&
				direction.x > 0.0001f;
			const bool bFromPositiveSide = origin.x > 0.0001f &&
				direction.x < -0.0001f;
			if (bFromNegativeSide || bFromPositiveSide)
			{
				const float distance = -origin.x / direction.x;
				if (distance >= 0.0f && distance <= maxDistance)
				{
					outSample.m_bHit = true;
					outSample.m_distance = distance;
					outSample.m_bBackFace = bFromNegativeSide;
				}
			}
			outDiagnostic.clear();
			return true;
		}
	};

	class FullyEmbeddedBakeRaySampler final : public IGIProbeBakeRaySampler
	{
	public:
		bool Sample(
			const glm::vec3& origin,
			const glm::vec3& direction,
			float maxDistance,
			uint32_t randomSeed,
			GIProbeBakeRaySample& outSample,
			std::string& outDiagnostic, float = 0.0f) const override
		{
			if (!SampleVisibility(
					origin,
					direction,
					maxDistance,
					randomSeed,
					outSample,
					outDiagnostic))
			{
				return false;
			}
			outSample.m_radiance = glm::vec3(100.0f);
			return true;
		}

		bool SampleVisibility(
			const glm::vec3&,
			const glm::vec3&,
			float maxDistance,
			uint32_t,
			GIProbeBakeRaySample& outSample,
			std::string& outDiagnostic) const override
		{
			outSample = {};
			outSample.m_bHit = true;
			outSample.m_bBackFace = true;
			outSample.m_distance = (std::min)(0.1f, maxDistance);
			outDiagnostic.clear();
			return true;
		}
	};

	class DirectionalDistanceBakeRaySampler final :
		public IGIProbeBakeRaySampler
	{
	public:
		bool Sample(
			const glm::vec3&,
			const glm::vec3& direction,
			float maxDistance,
			uint32_t,
			GIProbeBakeRaySample& outSample,
			std::string& outDiagnostic, float = 0.0f) const override
		{
			outSample = {};
			outSample.m_radiance = glm::vec3(0.25f);
			outSample.m_bHit = true;
			outSample.m_distance = (std::min)(
				maxDistance,
				1.25f + direction.x * 0.25f + direction.z * 0.125f);
			outDiagnostic.clear();
			return true;
		}
	};

	class InspectablePathTracer final : public Raytracing::PathTracer
	{
	public:
		float TraceDirectTransmittance(
			const Math::Ray& ray,
			float maxDistance) const
		{
			return TraceDirectLightTransmittance(
				ray,
				maxDistance);
		}

		bool IntersectIgnoring(
			const Math::Ray& ray,
			uint32_t ignoreInstance,
			uint32_t ignoreTriangle,
			uint32_t& outTriangle,
			float& outDistance) const
		{
			TLASHit hit;
			if (!IntersectScene(
					ray,
					hit,
					100.0f,
					ignoreInstance,
					ignoreTriangle))
			{
				return false;
			}
			outTriangle = hit.m_triangleIndex;
			outDistance = hit.m_hit.m_rayLenght;
			return true;
		}

		bool UsesEnvironmentImportance() const
		{
			return m_bUseRuntimeEnvironmentImportance;
		}

		bool SampleEnvironment(
			const glm::vec3& worldNormal,
			uint32_t& randomState,
			glm::vec3& outDirection,
			float& outPdf) const
		{
			return SampleDirectEnvironment(
				worldNormal,
				randomState,
				outDirection,
				outPdf);
		}

		float EnvironmentPdf(
			const glm::vec3& worldNormal,
			const glm::vec3& direction) const
		{
			return DirectEnvironmentPdf(worldNormal, direction);
		}

		glm::vec3 DirectEnvironmentRadiance(
			const glm::vec3& direction) const
		{
			return SampleRuntimeDirectEnvironment(direction);
		}
	};

	class MaterialSamplingPathTracer final : public Raytracing::PathTracer
	{
	public:
		const Raytracing::Material& PreparedMaterial(size_t index) const { return m_preparedMaterials->m_materials[index]; }
		Raytracing::LightingModel::SampledData SamplePreparedMaterial(
			size_t materialIndex,
			glm::vec2 uv = glm::vec2(0.5f)) const
		{
			return GetMaterialData(materialIndex, uv);
		}

		Raytracing::LightingModel::SampledData SampleLayeredMaterial(
			const glm::vec4& first,
			const glm::vec4& second,
			const glm::vec4& weights)
		{
			m_preparedMaterials->m_materials.Clear();
			m_preparedMaterials->m_textures.Clear();

			Raytracing::Material material;
			material.m_baseColorFactor = glm::vec4(0.5f, 1.0f, 1.0f, 1.0f);
			material.m_layerColorIndices[0] = 0u;
			material.m_layerColorIndices[1] = 1u;
			m_preparedMaterials->m_materials.Add(material);

			auto addTexture = [this](const glm::vec4& color)
			{
				TSharedPtr<Raytracing::CombinedSampler2D> texture =
					TSharedPtr<Raytracing::CombinedSampler2D>::Make();
				texture->Initialize<glm::vec4>(1u, 1u, 4u);
				texture->SetPixel(0u, 0u, color);
				m_preparedMaterials->m_textures.Add(std::move(texture));
			};
			addTexture(first);
			addTexture(second);

			return GetMaterialData(0u, glm::vec2(0.0f), weights);
		}

		glm::vec3 SampleScaledNormal(
			const glm::vec3& normal,
			float normalScale)
		{
			m_preparedMaterials->m_materials.Clear();
			m_preparedMaterials->m_textures.Clear();

			Raytracing::Material material;
			material.m_normalIndex = 0u;
			material.m_normalScale = normalScale;
			m_preparedMaterials->m_materials.Add(material);

			TSharedPtr<Raytracing::CombinedSampler2D> texture =
				TSharedPtr<Raytracing::CombinedSampler2D>::Make();
			texture->Initialize<glm::vec3>(1u, 1u, 3u);
			texture->SetPixel(0u, 0u, normal);
			m_preparedMaterials->m_textures.Add(std::move(texture));

			return GetMaterialData(0u, glm::vec2(0.0f)).m_normal;
		}

		glm::vec4 SampleVertexTint(
			const glm::vec4& baseColor,
			const glm::vec4& vertexColor)
		{
			m_preparedMaterials->m_materials.Clear();
			m_preparedMaterials->m_textures.Clear();

			Raytracing::Material material;
			material.m_baseColorFactor = baseColor;
			m_preparedMaterials->m_materials.Add(material);
			return GetMaterialData(
				0u,
				glm::vec2(0.0f),
				vertexColor).m_baseColor;
		}
	};

	void TestBinaryRoundTripDeterminismAndCorruption()
	{
		const std::string versionText = std::string(GIProbesCurrentBakerVersion) + "-suffix";
		Require(IsGIProbesBakerVersionSupported(std::string_view(versionText).substr(0, GIProbesCurrentBakerVersion.size())) &&
			!IsGIProbesBakerVersionSupported(versionText),
			"baker version matching must respect the supplied text boundary");
		GIProbesData source = MakeVolume(2.0f, 11u);
		source.m_bakeSettings.m_skyIndirectIntensity = 1.75f;
		source.m_probes[7].m_flags |= GIProbeBlockedDirectionBit(5u);
		std::string diagnostic;
		Require(source.Validate(diagnostic), "test volume must be valid: " + diagnostic);

		TVector<uint8_t> first;
		TVector<uint8_t> second;
		Require(GIProbesBinary::Serialize(source, first, diagnostic),
			"valid volume should serialize: " + diagnostic);
		Require(GIProbesBinary::Serialize(source, second, diagnostic) && first == second,
			"the same bake state must serialize to deterministic bytes");

		const GIProbesBinaryResult roundTrip =
			GIProbesBinary::Deserialize(first.GetData(), first.Num());
		Require(roundTrip.IsSuccess(), "serialized volume should round-trip: " + roundTrip.m_diagnostic);
		Require(roundTrip.m_data->m_probes.Num() == 8u &&
			roundTrip.m_data->m_bricks.Num() == 1u &&
			roundTrip.m_data->m_bricks[0].m_probeCounts == glm::uvec3(2u) &&
			roundTrip.m_data->m_lightingHash == 11u &&
			roundTrip.m_data->m_stateName == "Test State" &&
			IsNear(roundTrip.m_data->m_bakeSettings.m_skyIndirectIntensity, 1.75f) &&
			roundTrip.m_data->m_probes[7].m_irradiance[0] == glm::vec3(2.0f) &&
			HasSameProbeBits(
				source.m_probes[7],
				roundTrip.m_data->m_probes[7]),
			"round-trip must preserve settings, adaptive layout, hashes, and L2 SH");

		TVector<uint8_t> corrupted = first;
		corrupted[corrupted.Num() - 1u] ^= 0x40u;
		const GIProbesBinaryResult rejected =
			GIProbesBinary::Deserialize(corrupted.GetData(), corrupted.Num());
		Require(rejected.m_status == EGIProbesBinaryStatus::ChecksumMismatch,
			"payload corruption must be detected before publication");

		const GIProbesBinaryResult truncated =
			GIProbesBinary::Deserialize(first.GetData(), first.Num() - 1u);
		Require(truncated.m_status == EGIProbesBinaryStatus::Truncated,
			"truncated payload must be rejected without partial data");

		TVector<uint8_t> unsupportedHeader = first;
		unsupportedHeader[20u] = 1u;
		const GIProbesBinaryResult unsupportedHeaderResult =
			GIProbesBinary::Deserialize(
				unsupportedHeader.GetData(),
				unsupportedHeader.Num());
		Require(
			unsupportedHeaderResult.m_status ==
				EGIProbesBinaryStatus::InvalidPayload,
			"unknown fixed-header flags must be rejected explicitly");

		GIProbesData unidentified = source;
		unidentified.m_stateName.clear();
		Require(!GIProbesBinary::Serialize(
			unidentified,
			second,
			diagnostic),
			"a .probes file must identify its one baked state");
		GIProbesData unhashed = source;
		unhashed.m_transportHash = 0u;
		Require(!GIProbesBinary::Serialize(
			unhashed,
			second,
			diagnostic),
			"a .probes file must carry transport identity for safe composition");
		GIProbesData excessiveSettings = source;
		excessiveSettings.m_bakeSettings.m_maxSubdivisionLevel =
			GIProbesMaxSubdivisionLevel + 1u;
		Require(!GIProbesBinary::Serialize(
			excessiveSettings,
			second,
			diagnostic),
			"a .probes file must reject unsupported bake-setting ranges");
		GIProbesData invalidSkyIndirectIntensity = source;
		invalidSkyIndirectIntensity.m_bakeSettings.m_skyIndirectIntensity = -0.01f;
		Require(!GIProbesBinary::Serialize(
			invalidSkyIndirectIntensity,
			second,
			diagnostic),
			"a .probes file must reject a negative sky intensity");

		GIProbesData overflowingGrid = source;
		overflowingGrid.m_bricks[0].m_probeCounts = glm::uvec3(
			(std::numeric_limits<uint32_t>::max)());
		Require(!overflowingGrid.Validate(diagnostic) &&
			diagnostic.find("overflows") != std::string::npos,
			"malicious brick dimensions must not wrap their probe-grid product");

		GIProbesData outsideVolume = source;
		outsideVolume.m_probes[0].m_position.x = -1.0f;
		outsideVolume.m_layoutHash = ComputeGIProbesLayoutHash(outsideVolume);
		Require(!outsideVolume.Validate(diagnostic),
			"a .probes payload must reject samples outside its declared volume");
	}

	void TestAtomicFileAndPortableIdentityBoundary()
	{
		Tests::TempDirectory directory("probes-atomic");
		const auto firstPath = directory.Path("Day.probes");
		const auto copyPath = directory.Path("CopiedDay.probes");
		std::string diagnostic;
		const GIProbesData source = MakeVolume(1.0f, 21u);
		Require(GIProbesBinary::SaveAtomic(firstPath, source, diagnostic),
			"atomic .probes save should succeed: " + diagnostic);
		const GIProbesData replacement = MakeVolume(2.0f, 22u);
		Require(!GIProbesBinary::SaveAtomic(
			firstPath,
			replacement,
			diagnostic,
			false),
			"Overwrite=false must atomically reject an existing .probes target");
		const GIProbesBinaryResult preserved =
			GIProbesBinary::Load(firstPath);
		Require(
			preserved.IsSuccess() && preserved.m_data->m_lightingHash == 21u,
			"a rejected no-overwrite save must preserve the complete existing state");
		std::filesystem::copy_file(firstPath, copyPath);
		const GIProbesBinaryResult copied = GIProbesBinary::Load(copyPath);
		Require(copied.IsSuccess() && copied.m_data->m_lightingHash == 21u,
			"a copied binary must remain independently loadable without an embedded FileId");
	}

	void TestProbeFixtureCleanupAfterFailure()
	{
		struct ExpectedFailure {};
		std::filesystem::path fixturePath;
		try
		{
			Tests::TempDirectory directory("probes-failure");
			fixturePath = directory.Get();
			std::string diagnostic;
			Require(GIProbesBinary::SaveAtomic(directory.Path("Day.probes"), MakeVolume(1, 21), diagnostic),
				"failure fixture must create real temporary probe data: " + diagnostic);
			Require(!GIProbesBinary::Load(directory.Path("Missing.probes")).IsSuccess(),
				"missing probes must fail to load");
			throw ExpectedFailure{};
		}
		catch (const ExpectedFailure&) {}
		Require(!std::filesystem::exists(fixturePath),
			"failed-load fixture must clean up probe data during unwinding");
	}

	void TestBlendAndAdditiveComposition()
	{
		GIProbesDataPtr day = GIProbesDataPtr::Make();
		GIProbesDataPtr evening = GIProbesDataPtr::Make();
		GIProbesDataPtr lamps = GIProbesDataPtr::Make();
		*day = MakeVolume(1.0f, 1u);
		*evening = MakeVolume(3.0f, 2u);
		*lamps = MakeVolume(2.0f, 3u);

		TVector<GIProbesCompositionInput> inputs;
		inputs.Add({ "Day", day, EGlobalIlluminationProbeMode::Blend, 1.0f });
		inputs.Add({ "Evening", evening, EGlobalIlluminationProbeMode::Blend, 3.0f });
		inputs.Add({ "Lamps", lamps, EGlobalIlluminationProbeMode::Additive, 0.5f });
		GIProbesCompositionResult result = GIProbesComposer::Compose(inputs, 3u);
		Require(result.IsSuccess(), "compatible Blend/Additive states should compose: " + result.m_diagnostic);
		Require(IsNear(result.m_data->m_probes[0].m_irradiance[0].x, 3.5f),
			"Blend must normalize to 2.5 and Additive must contribute an unnormalized 1.0");
		Require(IsNear(result.m_effectiveWeights[0], 0.25f) &&
			IsNear(result.m_effectiveWeights[1], 0.75f) &&
			IsNear(result.m_effectiveWeights[2], 0.5f),
			"snapshot must expose effective normalized Blend and raw Additive weights");

		const GIProbesCompositionResult overBudget =
			GIProbesComposer::Compose(inputs, 2u);
		Require(overBudget.m_status == EGIProbesCompositionStatus::BudgetExceeded &&
			!overBudget.m_data,
			"quality budget overflow must reject the complete mixture without dropping Additive states");

		lamps->m_transportHash += 1u;
		const GIProbesCompositionResult incompatible =
			GIProbesComposer::Compose(inputs, 3u);
		Require(incompatible.m_status == EGIProbesCompositionStatus::Incompatible,
			"different transport/visibility states must not be blended");
	}

	void TestSphericalHarmonicsAndSpatialSampling()
	{
		GIProbesData data = MakeVolume(0.0f, 31u);
		for (uint32_t index = 0u; index < data.m_probes.Num(); ++index)
		{
			data.m_probes[index].m_irradiance[0] =
				glm::vec3(static_cast<float>(index + 1u));
		}
		glm::vec3 sampled{};
		GIProbeDebugInfo debug;
		Require(SampleGIProbesIrradiance(
			data,
			glm::vec3(0.5f),
			glm::vec3(0.0f),
			sampled,
			&debug),
			"center of a valid adaptive brick should sample");
		Require(IsNear(sampled.x, 4.5f * 0.2820947918f) &&
			IsNear(debug.m_totalUnnormalizedWeight, 1.0f),
			"trilinear sampling must average all eight L2 SH payloads at brick center");
		float normalizedWeight = 0.0f;
		for (float weight : debug.m_weights) normalizedWeight += weight;
		Require(IsNear(normalizedWeight, 1.0f),
			"debug weights must expose the normalized receiver-side interpolation coefficients used by shading");

		const float unoccludedIrradiance = sampled.x;
		for (GIProbe& probe : data.m_probes)
		{
			for (glm::vec2& visibility : probe.m_visibility)
			{
				visibility = glm::vec2(0.5f, 0.3839746f);
			}
		}
		Require(SampleGIProbesIrradiance(
			data,
			glm::vec3(0.5f),
			glm::vec3(0.0f),
			sampled,
			&debug) &&
			IsNear(sampled.x, unoccludedIrradiance),
			"clearance moments without blocker metadata must not alter receiver-side interpolation");
		float attenuatedWeight = 0.0f;
		for (float weight : debug.m_weights) attenuatedWeight += weight;
		Require(IsNear(attenuatedWeight, 1.0f),
			"selected receiver-side probe weights must normalize before shading");

		for (GIProbe& probe : data.m_probes)
		{
			for (glm::vec2& visibility : probe.m_visibility)
			{
				visibility = glm::vec2(0.05f, 0.002501f);
			}
			probe.m_flags |= GIProbeBlockedDirectionMask;
		}
		Require(!SampleGIProbesIrradiance(
			data,
			glm::vec3(0.5f),
			glm::vec3(0.0f),
			sampled,
			&debug),
			"near-zero local distance moments must reject a receiver beyond nearby geometry");

		GIProbesData directional;
		directional.m_volumeMin = glm::vec3(-2.0f);
		directional.m_volumeMax = glm::vec3(2.0f);
		GIProbeBrick directionalBrick;
		directionalBrick.m_min = directional.m_volumeMin;
		directionalBrick.m_max = directional.m_volumeMax;
		directionalBrick.m_probeCounts = glm::uvec3(2u, 1u, 1u);
		directionalBrick.m_probeCount = 2u;
		directional.m_bricks.Add(directionalBrick);
		GIProbe directionalProbe;
		directionalProbe.m_irradiance[0] = glm::vec3(1.0f);
		for (glm::vec2& visibility : directionalProbe.m_visibility)
		{
			visibility = glm::vec2(2.0f, 4.0f);
		}
		directionalProbe.m_visibility[2u] = glm::vec2(0.1f, 0.01001f);
		directionalProbe.m_flags |= GIProbeBlockedDirectionBit(2u);
		directional.m_probes.Add(directionalProbe);
		GIProbe referenceProbe;
		referenceProbe.m_position = glm::vec3(2.0f, 0.0f, 0.0f);
		referenceProbe.m_irradiance[0] = glm::vec3(1.0f);
		for (glm::vec2& visibility : referenceProbe.m_visibility)
		{
			visibility = glm::vec2(2.0f, 4.0f);
		}
		directional.m_probes.Add(referenceProbe);
		glm::vec3 xDominant{};
		glm::vec3 yDominant{};
		GIProbeDebugInfo xDominantDebug;
		GIProbeDebugInfo yDominantDebug;
		Require(SampleGIProbesIrradiance(
			directional,
			glm::vec3(1.0f, 0.99f, 0.0f),
			glm::vec3(0.0f),
			xDominant,
			&xDominantDebug) &&
			SampleGIProbesIrradiance(
				directional,
				glm::vec3(0.99f, 1.0f, 0.0f),
				glm::vec3(0.0f),
				yDominant,
				&yDominantDebug),
			"directional visibility fixtures should sample inside their brick");
		const float fullDirectionalIrradiance = 0.2820947918f;
		Require(
			IsNear(xDominant.x, fullDirectionalIrradiance) &&
			IsNear(yDominant.x, fullDirectionalIrradiance) &&
			xDominantDebug.m_totalUnnormalizedWeight < 1.0f &&
			yDominantDebug.m_totalUnnormalizedWeight < 1.0f &&
			std::abs(
				xDominantDebug.m_totalUnnormalizedWeight -
				yDominantDebug.m_totalUnnormalizedWeight) < 0.02f,
			"broad visibility moments must vary smoothly across signed-axis lobe boundaries");
		Require(!SampleGIProbesIrradiance(
			data,
			glm::vec3(2.0f),
			glm::vec3(0.0f, 1.0f, 0.0f),
			sampled),
			"positions outside all bricks must select the environment fallback");
	}

	void TestConstantIrradianceReceiverSelection()
	{
		for (const float spacing : { 0.5f, 1.5f, 6.0f })
		{
			auto data = MakeVolume(1.0f, 32u);
			data.m_volumeMax = glm::vec3(spacing);
			data.m_bricks[0].m_max = data.m_volumeMax;
			data.m_bakeSettings.m_normalBias = 0.04f;
			data.m_bakeSettings.m_minProbeSpacing = spacing;
			for (auto& probe : data.m_probes) probe.m_position *= spacing;
			for (int latitude = 1; latitude < 32; ++latitude)
			{
				for (int longitude = 0; longitude < 64; ++longitude)
				{
					const float polar = glm::pi<float>() * latitude / 32.0f;
					const float azimuth = glm::two_pi<float>() * longitude / 64.0f;
					const glm::vec3 normal(std::sin(polar) * std::cos(azimuth),
						std::cos(polar), std::sin(polar) * std::sin(azimuth));
					const auto position = glm::vec3(spacing * 0.5f) + normal * spacing * 0.31f;
					glm::vec3 irradiance;
					Require(SampleGIProbesIrradiance(data, position, normal, irradiance) &&
						glm::length(irradiance - glm::vec3(0.2820947918f)) < 0.0001f,
						"a constant unoccluded field must not acquire normal-dependent bands");
				}
			}
			for (auto& probe : data.m_probes)
				probe.m_irradiance[0] = glm::vec3(probe.m_position.x == 0.0f ? 100.0f : 1.0f);
			glm::vec3 previous;
			for (int degree = 0; degree <= 360; ++degree)
			{
				const float angle = glm::radians(static_cast<float>(degree));
				glm::vec3 current;
				Require(SampleGIProbesIrradiance(data, glm::vec3(spacing * 0.5f),
					glm::vec3(std::cos(angle), std::sin(angle), 0), current),
					"the normal-rotation fixture must retain probe support");
				if (degree != 0)
					Require(std::abs(current.x - previous.x) < 0.04f * 99.0f * 0.2820947918f,
						"one-degree normal changes must not abruptly swap contrasting probes");
				previous = current;
			}
			for (auto& probe : data.m_probes)
			{
				probe.m_irradiance[0] = glm::vec3(1.0f);
				probe.m_flags |= GIProbeBlockedDirectionMask;
				for (auto& moment : probe.m_visibility)
					moment = glm::vec2(0.1f * spacing, 0.01001f * spacing * spacing);
			}
			glm::vec3 occluded;
			Require(!SampleGIProbesIrradiance(data, glm::vec3(spacing * 0.5f),
				glm::vec3(0, 1, 0), occluded) || glm::length(occluded) < 0.01f,
				"normalization must not restore irradiance rejected by blocker moments");
		}
	}

	void TestReceiverPlaneProbeRejection()
	{
		GIProbesData data;
		data.m_volumeMin = glm::vec3(-1.0f);
		data.m_volumeMax = glm::vec3(1.0f);
		GIProbeBrick brick;
		brick.m_min = data.m_volumeMin;
		brick.m_max = data.m_volumeMax;
		brick.m_probeCounts = glm::uvec3(1u, 1u, 2u);
		brick.m_probeCount = 2u;
		data.m_bricks.Add(brick);

		GIProbe leakingProbe;
		leakingProbe.m_position = glm::vec3(0.0f, 0.0f, -1.0f);
		leakingProbe.m_irradiance[0] = glm::vec3(100.0f);
		for (glm::vec2& visibility : leakingProbe.m_visibility)
		{
			visibility = glm::vec2(2.0f, 4.0f);
		}
		leakingProbe.m_visibility[4u] = glm::vec2(0.25f, 0.0625f);
		leakingProbe.m_flags |= GIProbeBlockedDirectionBit(4u);
		data.m_probes.Add(leakingProbe);

		GIProbe referenceProbe;
		referenceProbe.m_position = glm::vec3(0.0f, 0.0f, 1.0f);
		referenceProbe.m_irradiance[0] = glm::vec3(1.0f);
		for (glm::vec2& visibility : referenceProbe.m_visibility)
		{
			visibility = glm::vec2(2.0f, 4.0f);
		}
		data.m_probes.Add(referenceProbe);

		glm::vec3 sampled{};
		GIProbeDebugInfo debug;
		const glm::vec3 obliqueSurface(0.75f, 0.0f, 0.0f);
		Require(SampleGIProbesIrradiance(
			data,
			obliqueSurface,
			glm::vec3(0.0f),
			sampled,
			&debug),
			"a surface between two valid probes should sample");
		const float obliqueIrradiance = sampled.x;
		glm::vec3 nearbySample{};
		Require(
			obliqueIrradiance > 10.0f * 0.2820947918f &&
			obliqueIrradiance < 50.5f * 0.2820947918f &&
			SampleGIProbesIrradiance(
				data,
				glm::vec3(0.74f, 0.0f, 0.0f),
				glm::vec3(0.0f),
				nearbySample) &&
			std::abs(nearbySample.x - obliqueIrradiance) <
				obliqueIrradiance * 0.05f,
			"broad distance moments must attenuate cross-wall leakage without an "
				"infinite hard rejection plane");

		data.m_probes[0].m_flags &= ~GIProbeBlockedDirectionMask;
		data.m_probes[0].m_visibility[4u] = glm::vec2(2.0f, 4.0f);
		Require(SampleGIProbesIrradiance(
			data,
			glm::vec3(0.0f),
			glm::vec3(0.0f, 0.0f, 1.0f),
			sampled,
			&debug),
			"normal-side selection fixture should sample");
		Require(IsNear(sampled.x, 0.2820947918f, 0.0001f),
			"a bright probe behind the shaded surface must not win over a "
			"same-side reference probe");

		Require(SampleGIProbesIrradiance(
			data,
			glm::vec3(0.0f, 0.0f, -0.8f),
			glm::vec3(0.0f, 0.0f, 1.0f),
			sampled,
			&debug),
			"low receiver coverage should retain its same-side probe support");
		Require(IsNear(sampled.x, 0.2820947918f, 0.0001f),
			"normal-facing selection must not dim an unoccluded same-side field");
		float lowCoverageWeight = 0.0f;
		for (float weight : debug.m_weights) lowCoverageWeight += weight;
		Require(IsNear(lowCoverageWeight, 1.0f, 0.0001f),
			"debug weights must normalize unoccluded normal-facing support");

		data.m_probes[0].m_visibility[4u] = glm::vec2(0.25f, 0.0625f);
		data.m_probes[0].m_flags |= GIProbeBlockedDirectionBit(4u);
		Require(SampleGIProbesIrradiance(
			data,
			glm::vec3(0.0f),
			glm::vec3(0.0f, 0.0f, 1.0f),
			sampled,
			&debug),
			"surface-facing rescue should handle a fully blocked interpolation cell");
		Require(IsNear(sampled.x, 0.2820947918f, 0.0001f),
			"the fully blocked rescue path must still reject a bright probe "
			"behind the shaded surface");
		Require(!SampleGIProbesIrradiance(
			data,
			glm::vec3(0.75f, 0.0f, 0.0f),
			glm::vec3(1.0f, 0.0f, 0.0f),
			sampled,
			&debug),
			"a cell without any surface-facing probe must request the "
			"environment fallback instead of sampling behind the surface");
	}

	void TestWorldBindingRoundTripAndModes()
	{
		GISettings source;
		source.m_mode = EGlobalIlluminationMode::Baked;
		source.m_runtimeProbes.m_bounceCount = 2u;
		source.m_runtimeProbes.m_minProbeSpacing = 2.5f;
		source.m_runtimeProbes.m_normalBias = 0.075f;
		source.m_runtimeProbes.m_viewBias = 0.125f;
		source.m_runtimeProbes.m_maxRayDistance = 750.0f;
		source.m_runtimeProbes.m_sunAngleThresholdDegrees = 12.0f;
		source.m_runtimeProbes.m_bIncludeSky = false;
		GlobalIlluminationProbeBinding day;
		day.m_asset = ParseFileId("11111111-1111-1111-1111-111111111111");
		day.m_mode = EGlobalIlluminationProbeMode::Blend;
		day.m_initialWeight = 0.75f;
		source.m_probes.Insert("Day", day);
		GlobalIlluminationProbeBinding lamps;
		lamps.m_asset = ParseFileId("22222222-2222-2222-2222-222222222222");
		lamps.m_mode = EGlobalIlluminationProbeMode::Additive;
		lamps.m_initialWeight = 0.25f;
		lamps.m_bPreload = true;
		source.m_probes.Insert("Lamps", lamps);

		YAML::Node root;
		root["globalIllumination"] = source.Serialize();
		GISettings parsed;
		std::string diagnostic;
		Require(parsed.Deserialize(root, diagnostic),
			"world GI settings should round-trip: " + diagnostic);
		Require(parsed.m_mode == EGlobalIlluminationMode::Baked &&
			parsed.m_runtimeProbes.m_version == 1u &&
			parsed.m_runtimeProbes.m_bounceCount == 2u &&
			IsNear(parsed.m_runtimeProbes.m_minProbeSpacing, 2.5f) &&
			IsNear(parsed.m_runtimeProbes.m_normalBias, 0.075f) &&
			IsNear(parsed.m_runtimeProbes.m_viewBias, 0.125f) &&
			IsNear(parsed.m_runtimeProbes.m_maxRayDistance, 750.0f) &&
			IsNear(parsed.m_runtimeProbes.m_sunAngleThresholdDegrees, 12.0f) &&
			!parsed.m_runtimeProbes.m_bIncludeSky &&
			parsed.m_probes.Num() == 2u &&
			parsed.m_probes["Day"].m_mode == EGlobalIlluminationProbeMode::Blend &&
			parsed.m_probes["Lamps"].m_mode == EGlobalIlluminationProbeMode::Additive &&
			parsed.m_probes["Lamps"].m_bPreload,
			"each named .probes binding must retain its independent Blend/Additive role");

		YAML::Node incompleteRoot = YAML::Clone(root);
		incompleteRoot["globalIllumination"].remove("mode");
		Require(!parsed.Deserialize(incompleteRoot, diagnostic) &&
			diagnostic.find("mode is required") != std::string::npos &&
			parsed.m_mode == EGlobalIlluminationMode::Baked &&
			parsed.m_probes.Num() == 2u,
			"invalid world GI settings must preserve the previous complete value");

		root["globalIllumination"]["mode"] = "ReflectionsOnly";
		Require(!parsed.Deserialize(root, diagnostic) &&
			diagnostic.find("Runtime") != std::string::npos &&
			parsed.m_mode == EGlobalIlluminationMode::Baked,
			"unknown world GI modes must fail atomically");
		root["globalIllumination"]["mode"] = "Baked";

		root["globalIllumination"]["probes"]["Lamps"]["mode"] = "Multiply";
		Require(!parsed.Deserialize(root, diagnostic) &&
			diagnostic.find("Blend or Additive") != std::string::npos,
			"unknown world composition modes must fail atomically");
	}

	void TestWorldRuntimeProbeDefaults()
	{
		const RuntimeGIProbesSettings defaults;
		const auto fields = defaults.Serialize();
		for (const auto& field : fields)
		{
			YAML::Node root;
			root["globalIllumination"]["mode"] = "Runtime";
			root["globalIllumination"]["runtimeProbes"] = YAML::Clone(fields);
			root["globalIllumination"]["runtimeProbes"].remove(field.first.as<std::string>());
			GISettings parsed;
			std::string diagnostic;
			Require(parsed.Deserialize(root, diagnostic) && diagnostic.empty() &&
				parsed.m_mode == EGlobalIlluminationMode::Runtime && parsed.m_runtimeProbes == defaults,
				"omitting a runtime probe setting must retain its default without rejecting the world");
		}

		GISettings parsed;
		std::string diagnostic;
		auto root = YAML::Load(R"yaml(
globalIllumination:
  mode: Runtime
  runtimeProbes:
    version: 1
    includeSky: false
    minProbeSpacing: 1.5
    normalBias: 0.04
    maxRayDistance: 100
)yaml");
		auto expected = defaults;
		expected.m_bIncludeSky = false;
		expected.m_minProbeSpacing = 1.5f;
		expected.m_normalBias = 0.04f;
		expected.m_maxRayDistance = 100.0f;
		Require(parsed.Deserialize(root, diagnostic) && parsed.m_runtimeProbes == expected,
			"partial runtime settings must preserve authored values and default the omitted fields");

		root["globalIllumination"]["runtimeProbes"] = YAML::Node(YAML::NodeType::Map);
		Require(parsed.Deserialize(root, diagnostic) && parsed.m_runtimeProbes == defaults,
			"an empty runtime probe map must reset previously loaded values to defaults");
		root["globalIllumination"].remove("runtimeProbes");
		Require(parsed.Deserialize(root, diagnostic) && parsed.m_runtimeProbes == defaults,
			"an omitted runtime probe map must use defaults");

		root["globalIllumination"]["runtimeProbes"]["minProbeSpacing"] = "not a number";
		Require(!parsed.Deserialize(root, diagnostic) && !diagnostic.empty() &&
			parsed.m_runtimeProbes == defaults,
			"an invalid authored value must remain distinguishable from an omitted setting");
	}

	void TestProbeBakeSavedWorldComparisonIgnoresEditorOnlyPrefabs()
	{
		const YAML::Node saved = YAML::Load(R"yaml(
name: BakeWorld
prefabs:
  - gameObjects:
      - name: Static Geometry
        components: [0]
    components:
      - typename: Sailor::MeshRendererComponent
        overrideProperties:
          meshIndex: 0
)yaml");
		YAML::Node current = YAML::Clone(saved);
		current["prefabs"].push_back(YAML::Load(R"yaml(
gameObjects:
  - name: Editor Camera
    position: [10, 20, 30, 1]
    components: [0, 1]
components:
  - typename: Sailor::CameraComponent
    overrideProperties:
      fov: 90
  - typename: Sailor::EditorComponent
    overrideProperties: {}
)yaml"));

		std::string diagnostic;
		Require(AreWorldDocumentsEquivalentForProbeBake(
				saved,
				current,
				diagnostic),
			"an injected editor camera must not make a saved level look dirty: " +
				diagnostic);

		current["prefabs"][0]["components"][0]["overrideProperties"]
			["meshIndex"] = 1;
		Require(!AreWorldDocumentsEquivalentForProbeBake(
				saved,
				current,
				diagnostic),
			"a real level edit must still fail the saved-world bake preflight");
	}

	void TestProbeBakeComparisonIgnoresMapOrder()
	{
		const auto saved = YAML::Load(R"yaml(
name: BakeWorld
prefabs:
  - gameObjects: [{name: Geometry, components: [0]}]
    components:
      - typename: Sailor::MeshRendererComponent
        overrideProperties: {meshIndex: 2, minLod: 1}
)yaml");
		const auto reordered = YAML::Load(R"yaml(
prefabs:
  - components:
      - overrideProperties: {minLod: 1, meshIndex: 2}
        typename: Sailor::MeshRendererComponent
    gameObjects: [{components: [0], name: Geometry}]
name: BakeWorld
)yaml");
		std::string diagnostic = "previous failure";
		Require(AreWorldDocumentsEquivalentForProbeBake(saved, reordered, diagnostic) && diagnostic.empty(),
			"reordering YAML maps must not make an unchanged world require a save before baking");
		Require(AreWorldDocumentsEquivalentForProbeBake(reordered, saved, diagnostic),
			"saved-world equivalence must be symmetric");
	}

	void TestProbeBakeComparisonUsesComponentDefaults()
	{
		const auto& defaults = Reflection::GetCDO("Sailor::MeshRendererComponent");
		Require(defaults.IsValid() && defaults.GetProperties().ContainsKey("minLod"),
			"the comparison fixture must use registered engine defaults");
		YAML::Node saved = YAML::Load(R"yaml(
name: BakeWorld
prefabs:
  - gameObjects: [{name: Geometry, components: [0]}]
    components: []
)yaml");
		saved["prefabs"][0]["components"].push_back(defaults.Serialize());
		auto omitted = YAML::Clone(saved);
		omitted["prefabs"][0]["components"][0]["overrideProperties"].remove("minLod");
		std::string diagnostic;
		Require(AreWorldDocumentsEquivalentForProbeBake(saved, omitted, diagnostic) &&
			AreWorldDocumentsEquivalentForProbeBake(omitted, saved, diagnostic),
			"omitting a reflected default must not make an unchanged world require a save before baking");
		Require(saved["prefabs"][0]["components"][0]["overrideProperties"]["minLod"].IsDefined() &&
			!static_cast<const YAML::Node&>(omitted)["prefabs"][0]["components"][0]["overrideProperties"]["minLod"],
			"comparison must leave both input documents unchanged");
		omitted["prefabs"][0]["components"][0]["overrideProperties"]["minLod"] = 1;
		Require(!AreWorldDocumentsEquivalentForProbeBake(saved, omitted, diagnostic) && !diagnostic.empty(),
			"changing a contributor away from its default must still require a save");
	}

	void TestProbeBakeComparisonPreservesNestedRecords()
	{
		LandscapeVegetationSettings trees;
		trees.m_modelFileId = FileId::CreateNewFileId();
		trees.m_instancesPerChunk = 42u;
		LandscapeVegetationSettings grass = trees;
		grass.m_residency = ELandscapeVegetationResidency::Grass;
		grass.m_instancesPerChunk = 256u;
		LandscapeComponent original;
		original.SetVegetationProfiles({ trees, grass });
		YAML::Node saved = YAML::Load(R"yaml(
name: BakeWorld
prefabs:
  - gameObjects: [{name: Landscape, components: [0]}]
    components: []
)yaml");
		saved["prefabs"][0]["components"].push_back(original.GetReflectedData().Serialize());
		auto reorderedFields = YAML::Clone(saved);
		auto profile = reorderedFields["prefabs"][0]["components"][0]["overrideProperties"]["vegetationProfiles"][0];
		TVector<YAML::Node> fields;
		for (const auto& field : profile) fields.Add(field.first);
		YAML::Node reorderedProfile(YAML::NodeType::Map);
		for (size_t i = fields.Num(); i-- > 0;) reorderedProfile[fields[i]] = YAML::Clone(profile[fields[i]]);
		profile = reorderedProfile;
		ReflectedData data;
		data.Deserialize(reorderedFields["prefabs"][0]["components"][0]);
		LandscapeComponent loaded;
		loaded.ApplyReflection(data);
		Require(loaded.GetVegetationProfiles() == original.GetVegetationProfiles(),
			"reordered record fields must produce the same typed component through normal reflection");

		const auto savedBefore = YAML::Dump(saved);
		const auto reorderedBefore = YAML::Dump(reorderedFields);
		std::string diagnostic;
		Require(AreWorldDocumentsEquivalentForProbeBake(saved, reorderedFields, diagnostic) &&
			AreWorldDocumentsEquivalentForProbeBake(reorderedFields, saved, diagnostic),
			"reordering nested record fields must not make an unchanged world require a save before baking");
		Require(YAML::Dump(saved) == savedBefore && YAML::Dump(reorderedFields) == reorderedBefore,
			"nested-record comparison must leave both input documents unchanged");
		profile["priority"] = 2.0f;
		Require(!AreWorldDocumentsEquivalentForProbeBake(saved, reorderedFields, diagnostic),
			"a changed nested setting must still require a save before baking");
		auto reordered = YAML::Clone(saved);
		reordered["prefabs"][0]["components"][0]["overrideProperties"]["vegetationProfiles"] =
			TVector<LandscapeVegetationSettings>{ grass, trees };
		Require(!AreWorldDocumentsEquivalentForProbeBake(saved, reordered, diagnostic),
			"comparison must preserve the order of reflected record lists");

		profile.remove("priority");
		LandscapeVegetationSettings invalid;
		Require(!External::TryConvertYaml(profile, invalid, diagnostic) && diagnostic.find("priority") != std::string::npos,
			"a nested field without YamlOptional remains required, even when the C++ record has a default");
		Require(!AreWorldDocumentsEquivalentForProbeBake(saved, reorderedFields, diagnostic),
			"comparison must not invent missing required record fields");
	}

	void TestProbeBakeComparisonPreservesContributorEdits()
	{
		const auto saved = YAML::Load(R"yaml(
name: BakeWorld
prefabs:
  - gameObjects: [{name: Geometry, components: [0], position: [0, 0, 0, 1]}]
    components:
      - typename: Sailor::MeshRendererComponent
        overrideProperties: {model: FirstModel, overrideMaterials: [FirstMaterial], meshIndex: 0}
  - gameObjects: [{name: Light, components: [0]}]
    components:
      - typename: Sailor::LightComponent
        overrideProperties: {intensity: [1, 2, 3]}
)yaml");
		auto requireEdit = [&](auto edit, std::string_view message)
		{
			auto current = YAML::Clone(saved);
			edit(current);
			std::string diagnostic;
			Require(!AreWorldDocumentsEquivalentForProbeBake(saved, current, diagnostic) && !diagnostic.empty(), message);
		};
		requireEdit([](YAML::Node& document)
			{ document["prefabs"][0]["components"][0]["overrideProperties"]["model"] = "SecondModel"; },
			"a model change must still require a save before baking");
		requireEdit([](YAML::Node& document)
			{ document["prefabs"][0]["components"][0]["overrideProperties"]["overrideMaterials"][0] = "SecondMaterial"; },
			"a material change must still require a save before baking");
		requireEdit([](YAML::Node& document)
			{ document["prefabs"][1]["components"][0]["overrideProperties"]["intensity"][0] = 2; },
			"a light change must still require a save before baking");
		requireEdit([](YAML::Node& document)
			{ document["prefabs"][0]["gameObjects"][0]["position"][0] = 1; },
			"a transform change must still require a save before baking");
	}

	void TestBakeControllerRejectsInvalidThreadCountBeforeSceneCapture()
	{
		GlobalIlluminationBakeController controller;
		EditorGIProbesBakeRequest request;
		request.m_threadCount = 0u;
		std::string diagnostic;
		Require(
			!controller.Start(nullptr, request, diagnostic) &&
				diagnostic.find("between 1 and") != std::string::npos,
			"the editor bake controller must reject zero threads before capturing a scene");

		request.m_threadCount = GIProbesMaxBakeThreadCount + 1u;
		diagnostic.clear();
		Require(
			!controller.Start(nullptr, request, diagnostic) &&
				diagnostic.find("between 1 and") != std::string::npos,
			"the editor bake controller must reject excessive threads before capturing a scene");
	}

	struct BakeTaskObservation
	{
		std::mutex m_mutex;
		std::condition_variable m_changed;
		bool m_observeWait = false;
		bool m_waitObserved = false;
		bool m_ownerReturned = false;
		bool m_taskEntered = false;
		bool m_releaseTask = false;
		bool m_taskTimedOut = false;
	};

	// Only observe the existing completion query; execution and completion stay in Task.
	class ObservedBakeTask final : public Tasks::Task<>
	{
	public:
		ObservedBakeTask(Function function,
			TSharedPtr<BakeTaskObservation> observation) :
			Task("Controlled background bake"_h, std::move(function), EThreadType::Background),
			m_observation(std::move(observation))
		{}

		bool IsFinished() const override
		{
			std::lock_guard lock(m_observation->m_mutex);
			if (m_observation->m_observeWait)
			{
				m_observation->m_waitObserved = true;
				m_observation->m_changed.notify_all();
			}
			return Tasks::Task<>::IsFinished();
		}

	private:
		TSharedPtr<BakeTaskObservation> m_observation;
	};

	bool WaitForBakeOwner(BakeTaskObservation& observation)
	{
		std::unique_lock lock(observation.m_mutex);
		return observation.m_changed.wait_for(lock, std::chrono::seconds(5), [&]()
			{
				return observation.m_waitObserved || observation.m_ownerReturned;
			}) && observation.m_waitObserved && !observation.m_ownerReturned;
	}

	void TestEditorWaitsForTerminalBakeTask()
	{
		for (const auto terminal : { EEditorGIProbesBakeState::Succeeded,
			EEditorGIProbesBakeState::Failed, EEditorGIProbesBakeState::Cancelled })
		{
			Tasks::Scheduler scheduler;
			scheduler.AttachCurrentThreadAsMainThread();
			Editor editor(nullptr);
			auto& controller = GlobalIlluminationBakeControllerTestAccess::GetController(editor);
			auto state = GlobalIlluminationBakeControllerTestAccess::GetState(controller);
			auto observation = TSharedPtr<BakeTaskObservation>::Make();
			auto task = TSharedPtr<ObservedBakeTask>::Make([state, observation, terminal]()
				{
					state->m_lock.Lock();
					state->m_status.m_state = terminal;
					state->m_lock.Unlock();
					std::unique_lock lock(observation->m_mutex);
					observation->m_taskEntered = true;
					observation->m_changed.notify_all();
					observation->m_taskTimedOut = !observation->m_changed.wait_for(
						lock, std::chrono::seconds(5), [&]() { return observation->m_releaseTask; });
				}, observation);
			scheduler.Run(task, false);
			Tasks::ITaskPtr queued;
			Require(scheduler.TryFetchNextAvailiableTask(queued, EThreadType::Background),
				"the terminal bake fixture must use the real Background queue");
			GlobalIlluminationBakeControllerTestAccess::SetTask(controller, task);
			std::jthread execution([queued]() { queued->Execute(); });
			bool entered = false;
			{
				std::unique_lock lock(observation->m_mutex);
				entered = observation->m_changed.wait_for(lock, std::chrono::seconds(5), [&]()
					{ return observation->m_taskEntered; });
				observation->m_observeWait = true;
			}
			const bool terminalStatus = !controller.GetStatus().IsRunning();
			std::jthread changeWorld([&]()
				{
					editor.SetWorld(nullptr);
					std::lock_guard lock(observation->m_mutex);
					observation->m_ownerReturned = true;
					observation->m_changed.notify_all();
				});
			const bool waited = WaitForBakeOwner(*observation);
			{
				std::lock_guard lock(observation->m_mutex);
				observation->m_releaseTask = true;
			}
			observation->m_changed.notify_all();
			execution.join();
			changeWorld.join();

			Require(entered && terminalStatus && waited && !observation->m_taskTimedOut &&
				observation->m_ownerReturned && task->IsFinished(),
				"SetWorld must wait for the real task tail even after the bake status becomes terminal");
		}
	}

	void TestBakeControllerCancelsQueuedPreparation()
	{
		Tasks::Scheduler scheduler;
		scheduler.AttachCurrentThreadAsMainThread();
		auto controller = TUniquePtr<GlobalIlluminationBakeController>::Make();
		auto state = GlobalIlluminationBakeControllerTestAccess::GetState(*controller);
		state->m_status.m_state = EEditorGIProbesBakeState::Preparing;
		auto snapshot = GIProbesSceneSnapshotPtr::Make();
		const TWeakPtr<GIProbesSceneSnapshot> retainedSnapshot = snapshot;
		const TWeakPtr<GlobalIlluminationBakeController::SharedState> retainedState = state;
		auto observation = TSharedPtr<BakeTaskObservation>::Make();
		bool prepared = true;
		GIProbesPreparedScene result;
		std::string diagnostic;
		auto task = TSharedPtr<ObservedBakeTask>::Make([snapshot, state, &prepared, &result, &diagnostic]()
			{
				prepared = PrepareGIProbesScene(*snapshot, GIProbesBakeSettings{}, &state->m_cancel,
					result, diagnostic);
			}, observation);
		scheduler.Run(task, false);
		GlobalIlluminationBakeControllerTestAccess::SetTask(*controller, task);
		observation->m_observeWait = true;
		snapshot.Clear();
		std::jthread teardown([controller = std::move(controller), observation]() mutable
			{
				controller.Clear();
				std::lock_guard lock(observation->m_mutex);
				observation->m_ownerReturned = true;
				observation->m_changed.notify_all();
			});
		const bool waited = WaitForBakeOwner(*observation);
		const bool cancelled = state->m_cancel.load(std::memory_order_acquire);
		const bool retained = static_cast<bool>(retainedSnapshot.TryLock());
		Tasks::ITaskPtr queued;
		const bool fetched = scheduler.TryFetchNextAvailiableTask(queued, EThreadType::Background);
		if (!fetched)
		{
			// Release the owner's wait before reporting a broken queue contract.
			queued = task;
		}
		queued->Execute();
		teardown.join();
		state.Clear();
		queued.Clear();
		task.Clear();

		Require(waited && cancelled && retained && fetched && !prepared && !result.m_sampler &&
			diagnostic.find("cancelled") != std::string::npos &&
			!retainedSnapshot.TryLock() && !retainedState.TryLock(),
			"owner teardown must cancel and join queued preparation before releasing its retained inputs");
	}

	void TestEditorWaitsForBakeAtomicSave()
	{
		Tests::TempDirectory directory("gi-save-teardown");
		const auto path = directory.Path("complete.probes");
		Tasks::Scheduler scheduler;
		scheduler.AttachCurrentThreadAsMainThread();
		Editor editor(nullptr);
		auto& controller = GlobalIlluminationBakeControllerTestAccess::GetController(editor);
		auto state = GlobalIlluminationBakeControllerTestAccess::GetState(controller);
		auto observation = TSharedPtr<BakeTaskObservation>::Make();
		bool saved = false;
		std::string diagnostic;
		auto task = TSharedPtr<ObservedBakeTask>::Make([state, observation, path, &saved, &diagnostic]()
			{
				state->m_lock.Lock();
				state->m_status.m_state = EEditorGIProbesBakeState::Saving;
				state->m_lock.Unlock();
				{
					std::unique_lock lock(observation->m_mutex);
					observation->m_taskEntered = true;
					observation->m_changed.notify_all();
					observation->m_taskTimedOut = !observation->m_changed.wait_for(
						lock, std::chrono::seconds(5), [&]() { return observation->m_releaseTask; });
				}
				saved = GIProbesBinary::SaveAtomic(path, MakeVolume(2.0f, 71u), diagnostic);
			}, observation);
		scheduler.Run(task, false);
		Tasks::ITaskPtr queued;
		Require(scheduler.TryFetchNextAvailiableTask(queued, EThreadType::Background),
			"the save fixture must use the real Background queue");
		GlobalIlluminationBakeControllerTestAccess::SetTask(controller, task);
		std::jthread execution([queued]() { queued->Execute(); });
		bool entered = false;
		{
			std::unique_lock lock(observation->m_mutex);
			entered = observation->m_changed.wait_for(lock, std::chrono::seconds(5), [&]()
				{ return observation->m_taskEntered; });
			observation->m_observeWait = true;
		}
		std::jthread changeWorld([&]()
			{
				editor.SetWorld(nullptr);
				std::lock_guard lock(observation->m_mutex);
				observation->m_ownerReturned = true;
				observation->m_changed.notify_all();
			});
		const bool waited = WaitForBakeOwner(*observation);
		const bool cancelled = state->m_cancel.load(std::memory_order_acquire);
		{
			std::lock_guard lock(observation->m_mutex);
			observation->m_releaseTask = true;
		}
		observation->m_changed.notify_all();
		execution.join();
		changeWorld.join();
		const auto loaded = GIProbesBinary::Load(path);
		Require(entered && waited && !cancelled && !observation->m_taskTimedOut && saved &&
			loaded.IsSuccess() && loaded.m_data->m_lightingHash == 71u && loaded.m_data->m_probes.Num() == 8u,
			"SetWorld must finish the atomic save, not cancel or abandon its complete probe payload: " + diagnostic);
	}

	void TestEveningLandscapeVisualWorldIsSavedBakeableLevel()
	{
#if defined(SAILOR_TEST_SOURCE_DIR)
		const std::filesystem::path worldPath =
			std::filesystem::path(SAILOR_TEST_SOURCE_DIR) /
			"Content/Tests/Visual/GlobalIlluminationLandscapeEveningBounce.world";
#else
		const std::filesystem::path worldPath =
			"Content/Tests/Visual/GlobalIlluminationLandscapeEveningBounce.world";
#endif
		const YAML::Node world = YAML::LoadFile(worldPath.string());
		Require(world["name"].as<std::string>() ==
			"GlobalIlluminationLandscapeEveningBounce",
			"the visual fixture must be a named, reusable level asset");

		GISettings globalIllumination;
		std::string diagnostic;
		Require(globalIllumination.Deserialize(world, diagnostic),
			"the evening landscape world GI map must deserialize: " + diagnostic);
		const GlobalIlluminationProbeBinding* binding = nullptr;
		Require(globalIllumination.m_probes.Find(
				"Evening Landscape Bounce",
				binding) &&
			binding &&
			binding->m_asset == ParseFileId(
				"15500000-0000-4000-8000-000000000005") &&
			binding->m_mode == EGlobalIlluminationProbeMode::Blend &&
			IsNear(binding->m_initialWeight, 1.0f) &&
			binding->m_bPreload,
			"the saved level must bind its one baked evening state at full weight");

		bool bHasLandscape = false;
		bool bHasVisualTest = false;
		bool bHasEveningLight = false;
		bool bHasSky = false;
		bool bHasCamera = false;
		std::string eveningLightComponentId;
		std::string skyDirectionalLightComponentId;
		uint32_t savedTopologyCount = 0u;
		for (const YAML::Node& prefab : world["prefabs"])
		{
			const YAML::Node gameObjects = prefab["gameObjects"];
			const YAML::Node components = prefab["components"];
			if (!gameObjects || gameObjects.size() == 0u ||
				!components || components.size() == 0u)
			{
				continue;
			}
			const std::string name = gameObjects[0]["name"].as<std::string>();
			const std::string typeName =
				components[0]["typename"].as<std::string>();
			const YAML::Node properties = components[0]["overrideProperties"];
			bHasVisualTest |= typeName ==
				"Sailor::GlobalIlluminationLandscapeVisualTestComponent";
			bHasCamera |= typeName == "Sailor::CameraComponent";
			if (typeName == "Sailor::LandscapeComponent")
			{
				bHasLandscape =
					gameObjects[0]["position"][1].as<float>() ==
						GlobalIlluminationLandscapeTestScene::LandscapeWorldY &&
					properties["chunksX"].as<uint32_t>() ==
						GlobalIlluminationLandscapeTestScene::LandscapeChunksX &&
					properties["chunksZ"].as<uint32_t>() ==
						GlobalIlluminationLandscapeTestScene::LandscapeChunksZ &&
					properties["sculptStamps"].as<TVector<LandscapeSculptStamp>>() ==
						GlobalIlluminationLandscapeTestScene::
							GetLandscapeSculptStamps();
			}
			if (typeName == "Sailor::LightComponent")
			{
				bHasEveningLight = name == "Evening Sun" &&
					IsNear(
						properties["indirectLightingIntensity"].as<float>(),
						1.0f);
				if (bHasEveningLight)
				{
					eveningLightComponentId =
						properties["instanceId"].as<std::string>();
				}
			}
			if (typeName == "Sailor::SkyComponent")
			{
				const YAML::Node directionalLight =
					properties["m_directionalLight"];
				const YAML::Node illuminance =
					properties["sunIlluminance"];
				bHasSky = name == "Evening Sky" &&
					IsNear(
						properties["sunAngle"].as<float>(),
						GlobalIlluminationLandscapeTestScene::
							EveningSunAngleDegrees) &&
					directionalLight && directionalLight.IsMap() &&
					directionalLight["instanceId"] &&
					illuminance && illuminance.IsSequence() &&
					illuminance.size() == 3u &&
					IsNear(
						illuminance[0].as<float>(),
						GlobalIlluminationLandscapeTestScene::
							GetEveningSunIlluminance().x) &&
					IsNear(
						illuminance[1].as<float>(),
						GlobalIlluminationLandscapeTestScene::
							GetEveningSunIlluminance().y) &&
					IsNear(
						illuminance[2].as<float>(),
						GlobalIlluminationLandscapeTestScene::
							GetEveningSunIlluminance().z);
				if (bHasSky)
				{
					skyDirectionalLightComponentId =
						directionalLight["instanceId"].as<std::string>();
				}
			}
			if (typeName == "Sailor::MeshRendererComponent")
			{
				for (const auto& expected :
					GlobalIlluminationLandscapeTestScene::GetBoxes())
				{
					savedTopologyCount += name == expected.m_name ? 1u : 0u;
				}
			}
		}
		Require(bHasLandscape && bHasVisualTest && bHasEveningLight &&
			bHasSky && !eveningLightComponentId.empty() &&
			eveningLightComponentId == skyDirectionalLightComponentId &&
			bHasCamera && savedTopologyCount ==
				GlobalIlluminationLandscapeTestScene::GetBoxes().Num(),
			"the visual world must save the landscape, an evening light linked to "
			"the SkyComponent, camera, validation component, and all "
			"occlusion/bounce topology; runtime-only spawned geometry is not accepted");
	}

	void TestGIBakeQualityLabCoversCanonicalCases()
	{
#if defined(SAILOR_TEST_SOURCE_DIR)
		const std::filesystem::path sourceRoot = SAILOR_TEST_SOURCE_DIR;
#else
		const std::filesystem::path sourceRoot = ".";
#endif
		const YAML::Node world = YAML::LoadFile((sourceRoot /
			"Content/Tests/Visual/GIBakeQualityLab.world").string());
		Require(world["name"].as<std::string>() == "GIBakeQualityLab",
			"the GI quality lab must remain a named reusable visual-test level");

		GISettings globalIllumination;
		std::string diagnostic;
		Require(globalIllumination.Deserialize(world, diagnostic) &&
			globalIllumination.m_mode ==
				EGlobalIlluminationMode::Baked &&
			globalIllumination.m_probes.IsEmpty(),
			"the reusable GI quality lab must not check in local baked states: " +
				diagnostic);

		std::set<std::string> names;
		std::set<std::string> materialIds;
		uint32_t colorBleedObjects = 0u;
		uint32_t corridorObjects = 0u;
		uint32_t lightTrapObjects = 0u;
		uint32_t skyTubeObjects = 0u;
		uint32_t colorBleedLights = 0u;
		uint32_t corridorLights = 0u;
		uint32_t enclosedLights = 0u;
		bool bHasCloudlessSky = false;
		bool bSkyReferencesDirectionalLight = false;
		for (const YAML::Node& prefab : world["prefabs"])
		{
			const YAML::Node gameObjects = prefab["gameObjects"];
			if (!gameObjects || gameObjects.size() == 0u)
			{
				continue;
			}
			const std::string name = gameObjects[0]["name"].as<std::string>();
			names.insert(name);
			const bool bColorBleed = name.starts_with("A_ColorBleed_");
			const bool bCorridor = name.starts_with("B_Corridor_");
			const bool bLightTrap = name.starts_with("C_LightTrap_");
			const bool bSkyTube = name.starts_with("D_SkyTube_");
			colorBleedObjects += bColorBleed ? 1u : 0u;
			corridorObjects += bCorridor ? 1u : 0u;
			lightTrapObjects += bLightTrap ? 1u : 0u;
			skyTubeObjects += bSkyTube ? 1u : 0u;

			for (const YAML::Node& component : prefab["components"])
			{
				const std::string typeName =
					component["typename"].as<std::string>();
				const YAML::Node properties = component["overrideProperties"];
				if (typeName == "Sailor::LightComponent")
				{
					colorBleedLights += bColorBleed ? 1u : 0u;
					corridorLights += bCorridor ? 1u : 0u;
					enclosedLights += (bLightTrap || bSkyTube) ? 1u : 0u;
				}
				else if (typeName == "Sailor::SkyComponent")
				{
					bHasCloudlessSky =
						IsNear(properties["cloudsDensity"].as<float>(), 0.0f) &&
						IsNear(properties["cloudsCoverage"].as<float>(), 0.0f) &&
						properties["giIndirectIntensity"].as<float>() > 0.0f;
					const YAML::Node directionalLight =
						properties["m_directionalLight"];
					bSkyReferencesDirectionalLight = directionalLight &&
						directionalLight["instanceId"] &&
						!directionalLight["instanceId"].as<std::string>().empty();
				}
				else if (typeName == "Sailor::MeshRendererComponent")
				{
					Require(properties["model"]["fileId"].as<std::string>() ==
						"2387902B-538E-4191-93D6-53503B5571B1",
						"every GI quality-lab case must use the same Box primitive");
					const YAML::Node overrides = properties["overrideMaterials"];
					Require(overrides && overrides.size() == 1u,
						"every GI quality-lab primitive must name one controlled material");
					materialIds.insert(overrides[0].as<std::string>());
				}
			}
		}

		const std::array<const char*, 12> requiredObjects =
		{
			"A_ColorBleed_RedLeftWall",
			"A_ColorBleed_WhiteReferenceBlock",
			"A_ColorBleed_NeutralPoint",
			"B_Corridor_HalfWidthBaffle",
			"B_Corridor_WarmPointAtEnd",
			"C_LightTrap_FrontWallLeft",
			"C_LightTrap_FrontWallRight",
			"C_LightTrap_TransverseBaffle",
			"C_LightTrap_DiffuseReference",
			"C_LightTrap_GlossyReference",
			"D_SkyTube_ApertureLeftStrip",
			"D_SkyTube_ApertureReferenceBlock"
		};
		for (const char* requiredObject : requiredObjects)
		{
			Require(names.contains(requiredObject),
				std::string("GI quality lab is missing case geometry: ") +
					requiredObject);
		}
		Require(colorBleedObjects >= 8u && corridorObjects >= 8u &&
			lightTrapObjects >= 11u && skyTubeObjects >= 9u &&
			colorBleedLights == 1u && corridorLights == 1u &&
			enclosedLights == 0u && bHasCloudlessSky &&
			bSkyReferencesDirectionalLight,
			"the lab must retain color bleed, end-lit corridor, indirect-only light trap, and sky-aperture cases");

		const std::array<const char*, 4> materialPaths =
		{
			"Content/Tests/Visual/GIBakeQualityLab/MatteWhite.mat",
			"Content/Tests/Visual/GIBakeQualityLab/MatteRed.mat",
			"Content/Tests/Visual/GIBakeQualityLab/GlossyWhite.mat",
			"Content/Tests/Visual/GIBakeQualityLab/WarmEmitter.mat"
		};
		for (const char* relativePath : materialPaths)
		{
			const YAML::Node material = YAML::LoadFile(
				(sourceRoot / relativePath).string());
			Require(material["shaderUid"].as<std::string>().find(
					"1A4BA353-FDA4-4F65-941F-D9FFEE4630A0") !=
					std::string::npos &&
				material["samplers"].IsMap() &&
				material["samplers"].size() == 0u &&
				material["uniformsVec4"]["material.baseColorFactor"] &&
				material["uniformsVec4"]["material.emissiveFactor"] &&
				material["uniformsFloat"]["material.roughnessFactor"] &&
				material["uniformsFloat"]["material.metallicFactor"] &&
				material["uniformsFloat"]["material.normalScale"] &&
				material["uniformsFloat"]["material.occlusionStrength"] &&
				!material["uniformsVec4"]["material.albedo"] &&
				!material["uniformsFloat"]["material.roughness"],
				std::string("GI quality-lab textureless material must use the canonical Standard_glTF schema: ") +
					relativePath);
		}
		Require(materialIds == std::set<std::string>{
				"D1A60000-0000-4000-8000-000000000101",
				"D1A60000-0000-4000-8000-000000000102",
				"D1A60000-0000-4000-8000-000000000103",
				"D1A60000-0000-4000-8000-000000000104" },
			"the visual lab must use only its four controlled PBR reference materials");
	}

	void TestGpuLayoutContentIdentity()
	{
		auto original = GIProbesDataPtr::Make(MakeVolume(1.0f, 41u));
		Require(ComputeGIProbesTransportHash(*original, original->m_transportHash),
			"valid probe transport must have a content hash");
		RHI::RHIGlobalIlluminationSnapshot before;
		before.m_layout = original;
		RHI::RHIGlobalIlluminationState state;
		state.m_data = original;
		before.m_states.Add(state);
		auto copied = before;
		copied.m_layout = GIProbesDataPtr::Make(*original);
		copied.m_states[0].m_data = copied.m_layout;
		Require(RHI::ComputeGlobalIlluminationCoefficientSignature(copied) ==
			RHI::ComputeGlobalIlluminationCoefficientSignature(before),
			"identical coefficients in a fresh allocation must retain upload identity");
		auto refined = GIProbesDataPtr::Make(*original);
		refined->m_probes[0].m_irradiance[0] *= 2.0f;
		++refined->m_lightingHash;
		auto after = before;
		after.m_layout = refined;
		after.m_states[0].m_data = refined;
		const auto signature = RHI::ComputeGlobalIlluminationLayoutSignature(before);
		Require(original != refined && RHI::ComputeGlobalIlluminationLayoutSignature(after) == signature,
			"SH-only publication in a fresh allocation must preserve layout identity");
		Require(RHI::ComputeGlobalIlluminationCoefficientSignature(after) !=
			RHI::ComputeGlobalIlluminationCoefficientSignature(before),
			"SH refinement must still invalidate coefficient uploads");

		auto changesLayout = [&](auto edit)
		{
			auto changed = GIProbesDataPtr::Make(*original);
			edit(*changed);
			changed->m_layoutHash = ComputeGIProbesLayoutHash(*changed);
			Require(ComputeGIProbesTransportHash(*changed, changed->m_transportHash),
				"edited probe transport must hash successfully");
			after.m_layout = changed;
			Require(RHI::ComputeGlobalIlluminationLayoutSignature(after) != signature,
				"GPU spatial, visibility or packing inputs must invalidate layout uploads");
		};
		changesLayout([](GIProbesData& data) { data.m_probes[0].m_position.x += 0.01f; });
		changesLayout([](GIProbesData& data) { data.m_probes[0].m_validity = 0.5f; });
		changesLayout([](GIProbesData& data) { data.m_probes[0].m_visibility[0] *= 0.5f; });
		changesLayout([](GIProbesData& data) { data.m_probes[0].m_environmentVisibility[1] = 0.5f; });
		changesLayout([](GIProbesData& data) { data.m_probes[0].m_flags ^= GIProbeBlockedDirectionBit(2); });
		changesLayout([](GIProbesData& data) { data.m_bakeSettings.m_minProbeSpacing *= 2; });
		changesLayout([](GIProbesData& data) { data.m_bakeSettings.m_normalBias *= 2; });
		changesLayout([](GIProbesData& data) { data.m_bakeSettings.m_viewBias *= 2; });
		changesLayout([](GIProbesData& data) { data.m_bakeSettings.m_maxRayDistance *= 2; });

		refined->m_layoutHash = 0;
		refined->m_transportHash = 0;
		after.m_layout = refined;
		Require(RHI::ComputeGlobalIlluminationLayoutSignature(after) == signature,
			"in-memory payloads without stored hashes must use the same content identity");
		uint64_t untouched = 17;
		std::atomic<bool> cancel{ true };
		Require(!ComputeGIProbesTransportHash(*original, untouched, &cancel) && untouched == 17,
			"cancelled transport hashing must not publish a partial identity");
	}

	void TestGpuPackingAndWeightOnlyUpdates()
	{
		GIProbesDataPtr day = GIProbesDataPtr::Make();
		GIProbesDataPtr evening = GIProbesDataPtr::Make();
		*day = MakeVolume(1.0f, 41u);
		*evening = MakeVolume(3.0f, 42u);
		const uint32_t blockedDirection = GIProbeBlockedDirectionBit(5u);
		day->m_probes[0].m_flags |= blockedDirection;

		RHI::RHIGlobalIlluminationSnapshot snapshot;
		snapshot.m_generation = 7u;
		snapshot.m_lightingHash = 71u;
		snapshot.m_layout = day;
		snapshot.m_qualityBudget = 2u;
		RHI::RHIGlobalIlluminationState dayState;
		dayState.m_name = "Day";
		dayState.m_data = day;
		dayState.m_effectiveWeight = 0.75f;
		dayState.m_mode = EGlobalIlluminationProbeMode::Blend;
		snapshot.m_states.Add(dayState);
		RHI::RHIGlobalIlluminationState eveningState;
		eveningState.m_name = "Evening";
		eveningState.m_data = evening;
		eveningState.m_effectiveWeight = 0.25f;
		eveningState.m_mode = EGlobalIlluminationProbeMode::Blend;
		snapshot.m_states.Add(eveningState);

		const RHI::RHIGlobalIlluminationRenderStats renderStats =
			RHI::BuildGlobalIlluminationRenderStats(&snapshot);
		const uint64_t expectedCpuPayloadBytes = 2u * (
			sizeof(GIProbeBrick) +
			8u * sizeof(GIProbe));
		Require(renderStats.m_bActive &&
			renderStats.m_activeRevision == 7u &&
			renderStats.m_loadedBricks == 1u &&
			renderStats.m_totalBricks == 1u &&
			renderStats.m_probeCount == 8u &&
			renderStats.m_stateCount == 2u &&
			renderStats.m_qualityBudget == 2u &&
			renderStats.m_cpuPayloadBytes == expectedCpuPayloadBytes &&
			renderStats.m_gpuAllocatedBytes == 0u &&
			renderStats.m_uploadedGpuBytes == 0u,
			"render stats must report unique immutable CPU payloads and active GI counts");

		std::string diagnostic;
		RHI::RHIGlobalIlluminationGpuLayout layout;
		Require(RHI::BuildGlobalIlluminationGpuLayout(
			*day,
			layout,
			diagnostic),
			"valid adaptive layout should pack for GPU: " + diagnostic);
		Require(layout.m_nodes.Num() == 1u &&
			layout.m_bricks.Num() == 1u &&
			layout.m_probes.Num() == 8u &&
			layout.m_bricks[0].m_probeCountsAndValidCount ==
				glm::uvec4(2u, 2u, 2u, 8u) &&
			(std::bit_cast<uint32_t>(
				layout.m_bricks[0].m_minAndSubdivision.w) &
				RHI::GlobalIlluminationBrickFullyValidBit) != 0u &&
			(std::bit_cast<uint32_t>(layout.m_nodes[0].m_minAndLeft.w) &
				0x80000000u) != 0u,
			"single adaptive brick must produce one encoded BVH leaf and expose "
			"its valid probe count");
		GIProbesData partiallyInvalid = *day;
		partiallyInvalid.m_probes[
			partiallyInvalid.m_probes.Num() - 1u].m_validity = 0.0f;
		RHI::RHIGlobalIlluminationGpuLayout partiallyInvalidLayout;
		Require(RHI::BuildGlobalIlluminationGpuLayout(
				partiallyInvalid,
				partiallyInvalidLayout,
				diagnostic) &&
			partiallyInvalidLayout.m_bricks[0].m_probeCountsAndValidCount.w == 7u &&
			(std::bit_cast<uint32_t>(partiallyInvalidLayout.m_bricks[0]
				.m_minAndSubdivision.w) &
				RHI::GlobalIlluminationBrickFullyValidBit) == 0u,
			"GPU brick metadata must exclude invalid probes so selection can "
			"fall back to neighboring bricks");

		GIProbesData adaptiveNeighbors = MakeVolume(1.0f, 43u);
		adaptiveNeighbors.m_volumeMax = glm::vec3(2.0f, 1.0f, 1.0f);
		adaptiveNeighbors.m_bricks.Clear();
		adaptiveNeighbors.m_probes.Clear();
		auto appendBrick = [&](const glm::vec3& brickMin,
			const glm::vec3& brickMax,
			uint32_t subdivision)
			{
				GIProbeBrick brick;
				brick.m_min = brickMin;
				brick.m_max = brickMax;
				brick.m_subdivisionLevel = subdivision;
				brick.m_firstProbeIndex = static_cast<uint32_t>(
					adaptiveNeighbors.m_probes.Num());
				brick.m_probeCount = 8u;
				brick.m_probeCounts = glm::uvec3(2u);
				adaptiveNeighbors.m_bricks.Add(brick);
				for (uint32_t z = 0u; z < 2u; ++z)
				{
					for (uint32_t y = 0u; y < 2u; ++y)
					{
						for (uint32_t x = 0u; x < 2u; ++x)
						{
							GIProbe probe;
							probe.m_position = glm::vec3(
								x != 0u ? brickMax.x : brickMin.x,
								y != 0u ? brickMax.y : brickMin.y,
								z != 0u ? brickMax.z : brickMin.z);
							probe.m_irradiance[0] = glm::vec3(1.0f);
							adaptiveNeighbors.m_probes.Add(std::move(probe));
						}
					}
				}
			};
		appendBrick(glm::vec3(0.0f), glm::vec3(1.0f), 0u);
		appendBrick(
			glm::vec3(1.0f, 0.0f, 0.0f),
			glm::vec3(2.0f, 0.4f, 0.4f),
			1u);
		adaptiveNeighbors.m_layoutHash =
			ComputeGIProbesLayoutHash(adaptiveNeighbors);
		RHI::RHIGlobalIlluminationGpuLayout adaptiveLayout;
		Require(RHI::BuildGlobalIlluminationGpuLayout(
				adaptiveNeighbors,
				adaptiveLayout,
				diagnostic) &&
			adaptiveLayout.m_bricks.Num() == 2u,
			"adaptive neighbor metadata should pack: " + diagnostic);
		const auto adaptiveFaceMask = [&](size_t brickIndex)
			{
				const uint32_t metadata = std::bit_cast<uint32_t>(
					adaptiveLayout.m_bricks[brickIndex]
						.m_minAndSubdivision.w);
				return (metadata &
					RHI::GlobalIlluminationBrickAdaptiveFaceMask) >>
					RHI::GlobalIlluminationBrickAdaptiveFaceShift;
			};
		Require(
			adaptiveFaceMask(0u) == (1u << 1u) &&
			adaptiveFaceMask(1u) == (1u << 0u),
			"GPU brick metadata must mark both sides of a partial adaptive "
			"X-face even when the neighbor does not cover the face center");
		const float visibilityMaxDistance =
			CalculateGIProbeVisibilityMaxDistance(
				*day,
				day->m_bricks[0]);
		const glm::vec2 packedVisibilityMoments = glm::unpackHalf2x16(
			layout.m_probes[0].m_visibilityMoments0123.x);
		Require(
			layout.m_probes[0].m_environmentVisibility0123 ==
				glm::vec4(0.1f, 0.2f, 0.3f, 0.4f) &&
			layout.m_probes[0].m_environmentVisibility45.x == 0.5f &&
			layout.m_probes[0].m_environmentVisibility45.y == 0.6f &&
			IsNear(
				layout.m_probes[0].m_environmentVisibility45.z,
				visibilityMaxDistance) &&
			std::bit_cast<uint32_t>(
				layout.m_probes[0].m_environmentVisibility45.w) ==
				blockedDirection &&
			IsNear(packedVisibilityMoments.x, 1.0f, 0.001f) &&
			IsNear(packedVisibilityMoments.y, 1.0f, 0.001f),
			"GPU probe layout must preserve environment lobes, local support, "
				"blocker bits, and normalized distance moments");

		TVector<RHI::RHIGlobalIlluminationGpuCoefficients> coefficients;
		Require(RHI::BuildGlobalIlluminationGpuCoefficients(
			snapshot,
			coefficients,
			diagnostic),
			"resident baked states should pack SH for GPU: " + diagnostic);
		Require(coefficients.Num() == 16u,
			"GPU SH storage must contain stateCount times probeCount records");
		const glm::vec2 firstTwo = glm::unpackHalf2x16(
			coefficients[0].m_packed[0].x);
		const glm::vec2 nextTwo = glm::unpackHalf2x16(
			coefficients[0].m_packed[0].y);
		Require(IsNear(firstTwo.x, 1.0f, 0.001f) &&
			IsNear(firstTwo.y, 1.0f, 0.001f) &&
			IsNear(nextTwo.x, 1.0f, 0.001f),
			"signed RGB SH components must retain their sequential FP16 representation");

		GIProbesDataPtr hdr = GIProbesDataPtr::Make();
		*hdr = MakeVolume(0.0f, 44u);
		hdr->m_probes[0].m_irradiance[0] =
			glm::vec3(180000.0f, -90000.0f, 45000.0f);
		hdr->m_probes[0].m_irradiance[8].z = -120000.0f;
		RHI::RHIGlobalIlluminationSnapshot hdrSnapshot;
		hdrSnapshot.m_layout = hdr;
		hdrSnapshot.m_qualityBudget = 1u;
		RHI::RHIGlobalIlluminationState hdrState;
		hdrState.m_name = "HDR";
		hdrState.m_data = hdr;
		hdrState.m_effectiveWeight = 1.0f;
		hdrSnapshot.m_states.Add(std::move(hdrState));
		TVector<RHI::RHIGlobalIlluminationGpuCoefficients> hdrCoefficients;
		Require(RHI::BuildGlobalIlluminationGpuCoefficients(
				hdrSnapshot,
				hdrCoefficients,
				diagnostic) &&
			hdrCoefficients.Num() == hdr->m_probes.Num(),
			"physical HDR SH coefficients should pack without FP16 clipping: " +
				diagnostic);
		const glm::vec2 hdrFirstTwo = glm::unpackHalf2x16(
			hdrCoefficients[0].m_packed[0].x);
		const glm::vec2 hdrNextTwo = glm::unpackHalf2x16(
			hdrCoefficients[0].m_packed[0].y);
		const glm::vec2 hdrLastPair = glm::unpackHalf2x16(
			hdrCoefficients[0].m_packed[3].y);
		const float hdrScale = hdrLastPair.y;
		Require(hdrScale > 1.0f &&
			IsNear(hdrFirstTwo.x * hdrScale, 180000.0f, 100.0f) &&
			IsNear(hdrFirstTwo.y * hdrScale, -90000.0f, 100.0f) &&
			IsNear(hdrNextTwo.x * hdrScale, 45000.0f, 100.0f) &&
			IsNear(hdrLastPair.x * hdrScale, -120000.0f, 100.0f),
			"the shared FP16 HDR scale must preserve bright signed SH values");

		TVector<RHI::RHIGlobalIlluminationGpuState> states;
		Require(RHI::BuildGlobalIlluminationGpuStates(
			snapshot,
			states,
			diagnostic) &&
			states.Num() == 2u &&
			IsNear(states[0].m_parameters.x, 0.75f) &&
			IsNear(states[1].m_parameters.x, 0.25f),
			"GPU state metadata must retain effective snapshot weights");

		const uint64_t layoutSignature =
			RHI::ComputeGlobalIlluminationLayoutSignature(snapshot);
		const uint64_t coefficientSignature =
			RHI::ComputeGlobalIlluminationCoefficientSignature(snapshot);
		const uint64_t stateSignature =
			RHI::ComputeGlobalIlluminationStateSignature(snapshot);
		snapshot.m_generation += 1u;
		snapshot.m_states[0].m_effectiveWeight = 0.5f;
		snapshot.m_states[1].m_effectiveWeight = 0.5f;
		Require(
			RHI::ComputeGlobalIlluminationLayoutSignature(snapshot) ==
				layoutSignature &&
			RHI::ComputeGlobalIlluminationCoefficientSignature(snapshot) ==
				coefficientSignature &&
			RHI::ComputeGlobalIlluminationStateSignature(snapshot) !=
				stateSignature,
			"weight-only interpolation must upload state metadata without repacking layout or SH");

		const RHI::RHIGlobalIlluminationGpuHeader header =
			RHI::BuildGlobalIlluminationGpuHeader(
				&snapshot,
				RHI::EGlobalIlluminationDebugVisualization::IndirectOnly,
				EGlobalIlluminationMode::Baked,
				false);
		Require(header.m_counts == glm::uvec4(1u, 1u, 1u, 8u) &&
			header.m_stateAndDebug.x == 2u &&
			header.m_settings.x == 0u &&
			IsNear(
				std::bit_cast<float>(header.m_settings.z),
				day->m_bakeSettings.m_minProbeSpacing) &&
			IsNear(header.m_volumeMin.w, day->m_bakeSettings.m_normalBias) &&
			IsNear(header.m_volumeMax.w, day->m_bakeSettings.m_viewBias) &&
			header.m_settings.y == static_cast<uint32_t>(
				EGlobalIlluminationMode::Baked) &&
			header.m_stateAndDebug.z == static_cast<uint32_t>(
				RHI::EGlobalIlluminationDebugVisualization::IndirectOnly),
			"GPU header must expose resident counts and the selected GI debug mode");
	}

	void TestAdaptiveBakerAndLayoutReuse()
	{
		GIProbesBakeRequest request;
		request.m_stateName = "Day";
		request.m_volumeMin = glm::vec3(0.0f);
		request.m_volumeMax = glm::vec3(4.0f);
		request.m_settings.m_raysPerProbe = 16u;
		request.m_settings.m_bounceCount = 2u;
		request.m_settings.m_maxSubdivisionLevel = 2u;
		request.m_settings.m_minProbeSpacing = 1.0f;
		request.m_sourceWorldHash = 101u;
		Math::AABB geometry;
		geometry.Extend(glm::vec3(0.1f));
		geometry.Extend(glm::vec3(0.5f));
		request.m_sceneGeometryBounds.Add(geometry);
		float finalProgress = 0.0f;
		request.m_progress = [&](const GIProbesBakeProgress& progress)
		{
			finalProgress = progress.m_fraction;
		};

		const ConstantBakeRaySampler daylight(glm::vec3(1.0f));
		const GIProbesBakeResult day = GIProbesBaker::Bake(
			request,
			daylight);
		Require(day.IsSuccess(),
			"adaptive constant-radiance bake should succeed: " +
			day.m_diagnostic);
		Require(day.m_data->m_bricks.Num() == 15u &&
			day.m_data->m_probes.Num() == 120u &&
			IsNear(finalProgress, 1.0f),
			"geometry-local refinement must replace one level-one brick with eight level-two bricks");
		Require(IsNear(
				daylight.GetLastMaxDistance(),
				request.m_settings.m_maxRayDistance),
			"radiance rays must retain the scene-scale maxRayDistance");
		float smallestVisibilitySupport =
			(std::numeric_limits<float>::max)();
		float largestVisibilitySupport = 0.0f;
		for (const GIProbeBrick& brick : day.m_data->m_bricks)
		{
			const glm::uvec3 cellCounts = glm::max(
				brick.m_probeCounts,
				glm::uvec3(2u)) - glm::uvec3(1u);
			const float expectedVisibilityMaxDistance = glm::length(
				(brick.m_max - brick.m_min) / glm::vec3(cellCounts)) +
				request.m_settings.m_minProbeSpacing * 0.45f +
				request.m_settings.m_normalBias +
				request.m_settings.m_viewBias;
			smallestVisibilitySupport = (std::min)(
				smallestVisibilitySupport,
				expectedVisibilityMaxDistance);
			largestVisibilitySupport = (std::max)(
				largestVisibilitySupport,
				expectedVisibilityMaxDistance);
			for (uint32_t probeOffset = 0u;
				probeOffset < brick.m_probeCount;
				++probeOffset)
			{
				const GIProbe& probe = day.m_data->m_probes[
					brick.m_firstProbeIndex + probeOffset];
				for (const glm::vec2& visibility : probe.m_visibility)
				{
					Require(
						IsNear(
							visibility.x,
							expectedVisibilityMaxDistance,
							0.001f) &&
						IsNear(
							visibility.y,
							expectedVisibilityMaxDistance *
								expectedVisibilityMaxDistance,
							0.001f),
						"visibility misses must be clamped to their owning "
						"brick interpolation support");
				}
				for (const float environmentVisibility :
					probe.m_environmentVisibility)
				{
					Require(IsNear(environmentVisibility, 1.0f),
						"transport rays that miss geometry must preserve the full sky-specular path");
				}
			}
		}
		Require(largestVisibilitySupport > smallestVisibilitySupport * 1.5f,
			"coarse adaptive bricks must retain a larger visibility support "
			"than fine bricks");
		const auto findSubdivisionLevel = [&day](size_t probeIndex)
		{
			for (const GIProbeBrick& brick : day.m_data->m_bricks)
			{
				if (probeIndex >= brick.m_firstProbeIndex &&
					probeIndex < brick.m_firstProbeIndex + brick.m_probeCount)
				{
					return brick.m_subdivisionLevel;
				}
			}
			return (std::numeric_limits<uint32_t>::max)();
		};
		bool bFoundSharedProbe = false;
		bool bFoundCrossLevelSharedProbe = false;
		for (size_t lhsIndex = 0u;
			lhsIndex < day.m_data->m_probes.Num();
			++lhsIndex)
		{
			for (size_t rhsIndex = lhsIndex + 1u;
				rhsIndex < day.m_data->m_probes.Num();
				++rhsIndex)
			{
				if (HasSameVectorBits(
						day.m_data->m_probes[lhsIndex].m_position,
						day.m_data->m_probes[rhsIndex].m_position))
				{
					bFoundSharedProbe = true;
					const uint32_t lhsLevel = findSubdivisionLevel(lhsIndex);
					const uint32_t rhsLevel = findSubdivisionLevel(rhsIndex);
					Require(HasSameIrradianceBits(
							day.m_data->m_probes[lhsIndex],
							day.m_data->m_probes[rhsIndex]),
						"bricks sharing a corner must use one canonical radiance sample");
					if (lhsLevel == rhsLevel)
					{
						Require(HasSameProbeBits(
								day.m_data->m_probes[lhsIndex],
								day.m_data->m_probes[rhsIndex]),
							"same-level bricks sharing a corner must use one "
							"canonical transport sample");
					}
					else
					{
						bFoundCrossLevelSharedProbe = true;
						Require(!HasSameVectorBits(
								day.m_data->m_probes[lhsIndex].m_visibility[0u],
								day.m_data->m_probes[rhsIndex].m_visibility[0u]),
							"cross-level shared corners must preserve their "
							"different local visibility support");
					}
				}
			}
		}
		Require(bFoundSharedProbe && bFoundCrossLevelSharedProbe,
			"adaptive fixture must contain same-position brick corners across "
			"adaptive levels");
		Require(IsNear(
			day.m_data->m_probes[0].m_irradiance[0].x,
			4.0f * 3.14159265358979323846f *
				0.2820947918f,
			0.001f),
			"baker must project radiance and include the white Lambertian 1 / PI normalization");

		GIProbesBakeRequest reused = request;
		reused.m_stateName = "Night";
		reused.m_layoutSource = day.m_data.GetRawPtr();
		reused.m_progress = {};
		const ConstantBakeRaySampler moonlight(glm::vec3(0.2f, 0.3f, 0.5f));
		const GIProbesBakeResult night = GIProbesBaker::Bake(
			reused,
			moonlight);
		Require(night.IsSuccess(),
			"lighting-only bake with reused layout should succeed: " +
			night.m_diagnostic);
		std::string compatibilityDiagnostic;
		Require(day.m_data->IsCompositionCompatibleWith(
				*night.m_data,
				compatibilityDiagnostic) &&
			day.m_data->m_lightingHash != night.m_data->m_lightingHash,
			"reused layout/transport must stay Blend-compatible while lighting changes");

		GIProbesBakeRequest dimSky = request;
		dimSky.m_stateName = "Dim Sky";
		dimSky.m_layoutSource = day.m_data.GetRawPtr();
		dimSky.m_settings.m_skyIndirectIntensity = 0.25f;
		const GIProbesBakeResult dimSkyResult = GIProbesBaker::Bake(
			dimSky,
			daylight);
		Require(dimSkyResult.IsSuccess() &&
			dimSkyResult.m_data->m_layoutHash == day.m_data->m_layoutHash &&
			dimSkyResult.m_data->m_transportHash == day.m_data->m_transportHash &&
			dimSkyResult.m_data->m_lightingHash != day.m_data->m_lightingHash,
			"Sky GI indirect intensity must change lighting identity without invalidating reusable geometry transport");

		std::atomic<bool> cancel{ true };
		GIProbesBakeRequest cancelled = request;
		cancelled.m_stateName = "Cancelled";
		cancelled.m_cancel = &cancel;
		const GIProbesBakeResult cancelledResult = GIProbesBaker::Bake(
			cancelled,
			daylight);
		Require(cancelledResult.m_status == EGIProbesBakeStatus::Cancelled &&
			!cancelledResult.m_data,
			"cancelled bakes must never publish partial .probes data");
	}

	void TestAnisotropicAdaptiveSubdivisionHonorsSpacing()
	{
		GIProbesBakeRequest request;
		request.m_stateName = "Anisotropic";
		request.m_volumeMin = glm::vec3(0.0f);
		request.m_volumeMax = glm::vec3(16.0f, 1.0f, 16.0f);
		request.m_settings.m_raysPerProbe = 1u;
		request.m_settings.m_bounceCount = 1u;
		request.m_settings.m_maxSubdivisionLevel = 4u;
		request.m_settings.m_minProbeSpacing = 1.0f;
		Math::AABB geometry;
		geometry.Extend(glm::vec3(2.1f, 0.2f, 2.1f));
		geometry.Extend(glm::vec3(2.2f, 0.8f, 2.2f));
		request.m_sceneGeometryBounds.Add(geometry);

		GIProbesBakeRequest tooCoarse = request;
		tooCoarse.m_settings.m_maxSubdivisionLevel = 3u;
		const ConstantBakeRaySampler daylight(glm::vec3(1.0f));
		const GIProbesBakeResult rejected = GIProbesBaker::Bake(
			tooCoarse,
			daylight);
		Require(
			rejected.m_status == EGIProbesBakeStatus::InvalidRequest &&
				rejected.m_diagnostic.find("use at least level 4") !=
					std::string::npos,
			"a subdivision cap must not silently turn one-metre spacing into "
			"multi-metre probes");

		const GIProbesBakeResult baked = GIProbesBaker::Bake(
			request,
			daylight);
		Require(baked.IsSuccess(),
			"anisotropic adaptive bake should succeed: " + baked.m_diagnostic);
		bool bFoundFinestBrick = false;
		for (const GIProbeBrick& brick : baked.m_data->m_bricks)
		{
			const glm::vec3 extent = brick.m_max - brick.m_min;
			Require(IsNear(extent.y, 1.0f),
				"an unsplit short axis must retain the complete volume extent");
			if (brick.m_subdivisionLevel == 4u)
			{
				bFoundFinestBrick = true;
				Require(
					extent.x <= 1.0001f && extent.z <= 1.0001f,
					"a short Y axis must not stop X/Z refinement at eight metres");
			}
		}
		Require(bFoundFinestBrick,
			"geometry-local anisotropic refinement should reach requested spacing");
	}

	void TestGeometryNeighborhoodRefinementAndWallRepulsion()
	{
		GIProbesBakeRequest adaptiveRequest;
		adaptiveRequest.m_stateName = "Geometry Neighborhood";
		adaptiveRequest.m_volumeMin = glm::vec3(0.0f);
		adaptiveRequest.m_volumeMax = glm::vec3(4.0f);
		adaptiveRequest.m_settings.m_raysPerProbe = 1u;
		adaptiveRequest.m_settings.m_bounceCount = 1u;
		adaptiveRequest.m_settings.m_maxSubdivisionLevel = 2u;
		adaptiveRequest.m_settings.m_minProbeSpacing = 1.0f;
		Math::AABB nearbyGeometry;
		nearbyGeometry.Extend(glm::vec3(-0.75f, 1.8f, 1.8f));
		nearbyGeometry.Extend(glm::vec3(-0.5f, 2.2f, 2.2f));
		adaptiveRequest.m_sceneGeometryBounds.Add(nearbyGeometry);

		const ConstantBakeRaySampler daylight(glm::vec3(1.0f));
		const GIProbesBakeResult adaptive = GIProbesBaker::Bake(
			adaptiveRequest,
			daylight);
		Require(adaptive.IsSuccess(),
			"geometry-neighborhood bake should succeed: " +
				adaptive.m_diagnostic);
		bool bFoundFinestBrick = false;
		for (const GIProbeBrick& brick : adaptive.m_data->m_bricks)
		{
			bFoundFinestBrick |= brick.m_subdivisionLevel == 2u;
		}
		Require(
			bFoundFinestBrick &&
			adaptive.m_data->m_bricks.Num() > 1u &&
			adaptive.m_data->m_bricks.Num() < 64u,
			"adaptive layout must refine the probe shell next to geometry without "
			"uniformly refining the whole volume");

		GIProbesBakeRequest relocationRequest;
		relocationRequest.m_stateName = "Oblique Wall";
		relocationRequest.m_volumeMin = glm::vec3(0.0f);
		relocationRequest.m_volumeMax = glm::vec3(1.0f);
		relocationRequest.m_settings.m_raysPerProbe = 1u;
		relocationRequest.m_settings.m_bounceCount = 1u;
		relocationRequest.m_settings.m_maxSubdivisionLevel = 0u;
		relocationRequest.m_settings.m_minProbeSpacing = 1.0f;
		const ObliqueNearWallBakeRaySampler wallSampler;
		const GIProbesBakeResult relocated = GIProbesBaker::Bake(
			relocationRequest,
			wallSampler);
		Require(relocated.IsSuccess(),
			"oblique-wall relocation bake should succeed: " +
				relocated.m_diagnostic);

		const uint32_t relocatedFlag = static_cast<uint32_t>(
			EGIProbeFlag::Relocated);
		bool bMovedAwayFromObliqueWall = false;
		for (const GIProbe& probe : relocated.m_data->m_probes)
		{
			const glm::vec3 nominalPosition =
				probe.m_position - probe.m_relocationOffset;
			if (IsNear(nominalPosition.x, 0.0f) &&
				IsNear(nominalPosition.z, 0.0f) &&
				probe.m_position.x > 0.05f &&
				probe.m_position.z > 0.05f &&
				(probe.m_flags & relocatedFlag) != 0u)
			{
				bMovedAwayFromObliqueWall = true;
			}
			Require(glm::length(probe.m_relocationOffset) <= 0.4501f,
				"geometry-aware wall repulsion must preserve the relocation cap");
		}
		Require(bMovedAwayFromObliqueWall,
			"a nearby oblique wall missed by signed-axis rays must push its probes "
			"into free space");
	}

	void TestPrimaryDirectionPdfWeighting()
	{
		GIProbesBakeRequest request;
		request.m_stateName = "Primary Direction PDF";
		request.m_volumeMin = glm::vec3(0.0f);
		request.m_volumeMax = glm::vec3(1.0f);
		request.m_settings.m_raysPerProbe = 8u;
		request.m_settings.m_bounceCount = 1u;
		request.m_settings.m_maxSubdivisionLevel = 0u;
		request.m_settings.m_minProbeSpacing = 1.0f;

		const PdfWeightedPrimaryDirectionSampler sampler;
		const GIProbesBakeResult result = GIProbesBaker::Bake(
			request,
			sampler);
		Require(result.IsSuccess(),
			"PDF-weighted primary-direction bake should succeed: " +
			result.m_diagnostic);
		const float expectedL0 =
			PdfWeightedPrimaryDirectionSampler::RadianceOverPdf *
			0.2820947918f;
		for (const GIProbe& probe : result.m_data->m_probes)
		{
			Require(IsNear(
					probe.m_irradiance[0].x,
					expectedL0,
					0.0001f),
				"primary SH projection must divide each radiance sample by "
				"its direction PDF");
		}
	}

	GIProbe TraceIrradiancePrefix(const GIProbeTraceRequest& request,
		const IGIProbeBakeRaySampler& sampler, uint32_t sampleCount, uint32_t targetCount)
	{
		GIProbeIrradianceAccumulator accumulator;
		GIProbe probe;
		std::string diagnostic;
		Require(AccumulateGIProbeIrradianceRange(request, sampler, glm::vec3(0.0f),
				91u, 0u, sampleCount, targetCount, accumulator, diagnostic),
			"irradiance prefix should accumulate: " + diagnostic);
		Require(ResolveGIProbeIrradiance(accumulator, probe, diagnostic),
			"irradiance prefix should resolve: " + diagnostic);
		return probe;
	}

	float AnalyticSphereIrradianceError(const GIProbe& probe)
	{
		float maximumError = 0;
		for (uint32_t axis = 0u; axis < 3u; ++axis)
		{
			for (float sign : { -1.0f, 1.0f })
			{
				glm::vec3 normal(0.0f);
				normal[axis] = sign;
				const glm::vec3 actual = EvaluateProbeIrradianceSH(probe.m_irradiance, normal);
				// The engine stores irradiance / pi: one for a unit sphere,
				// (1 +/- normal.y) / 2 for either unit-radiance hemisphere.
				const glm::vec3 expected(1.0f, (1.0f + normal.y) * 0.5f,
					(1.0f - normal.y) * 0.5f);
				for (uint32_t channel = 0u; channel < 3u; ++channel)
				{
					Require(std::isfinite(actual[channel]), "analytic sphere irradiance must remain finite");
					maximumError = std::max(maximumError, std::abs(actual[channel] - expected[channel]));
				}
			}
		}
		return maximumError;
	}

	void RequireAnalyticSphereIrradiance(const GIProbe& probe, float tolerance)
	{
		const float error = AnalyticSphereIrradianceError(probe);
		Require(error <= tolerance, "progressive irradiance must cover both hemispheres; error " + std::to_string(error));
	}

	void RequireSamePrimarySamples(const ProgressiveDirectionProbe& lhs,
		const ProgressiveDirectionProbe& rhs)
	{
		Require(lhs.m_samples.Num() == rhs.m_samples.Num(),
			"primary sample prefixes must have equal lengths");
		for (size_t index = 0u; index < lhs.m_samples.Num(); ++index)
		{
			const auto& a = lhs.m_samples[index];
			const auto& b = rhs.m_samples[index];
			Require(HasSameVectorBits(a.m_uniformDirection, b.m_uniformDirection) &&
				HasSameVectorBits(a.m_direction, b.m_direction) &&
				HasSameFloatBits(a.m_pdf, b.m_pdf) && a.m_randomSeed == b.m_randomSeed,
				"primary directions, seeds and PDFs must not depend on target or chunk size");
		}
	}

	void TestProgressiveIrradianceSphereCoverage()
	{
		GIProbeTraceRequest request;
		for (uint32_t seed : { 0u, 1729u, 9187u })
		{
			request.m_settings.m_randomSeed = seed;
			for (uint32_t count : { 16u, 17u, 32u, 33u, 64u, 65u })
			{
				ProgressiveDirectionProbe partialSampler;
				const GIProbe partial = TraceIrradiancePrefix(request, partialSampler, count, 129u);
				const float tolerance = count <= 17u ? 0.30f : count <= 33u ? 0.20f : 0.12f;
				RequireAnalyticSphereIrradiance(partial, tolerance);
				Require(IsNear(partial.m_irradiance[0].x, std::sqrt(4.0f * glm::pi<float>()), 0.00001f),
					"each uniform prefix must preserve constant radiance energy");

				ProgressiveDirectionProbe completeSampler;
				const GIProbe complete = TraceIrradiancePrefix(request, completeSampler, count, count);
				RequireSamePrimarySamples(partialSampler, completeSampler);
				for (uint32_t coefficient = 0u; coefficient < GIProbeSphericalHarmonicsCoefficientCount;
					++coefficient)
				{
					Require(glm::length(partial.m_irradiance[coefficient] - complete.m_irradiance[coefficient]) < 0.00001f,
						"normalizing a prefix must not change with the final sample budget");
				}

				glm::vec3 minimum(1.0f);
				glm::vec3 maximum(-1.0f);
				for (size_t index = 0u; index < partialSampler.m_samples.Num(); index += 2u)
				{
					const glm::vec3& direction = partialSampler.m_samples[index].m_direction;
					Require(IsNear(glm::length(direction), 1.0f, 0.00001f),
						"progressive sphere samples must be unit vectors");
					minimum = glm::min(minimum, direction);
					maximum = glm::max(maximum, direction);
				}
				Require(minimum.x < 0.0f && minimum.y < -0.5f && minimum.z < 0.0f &&
					maximum.x > 0.0f && maximum.y > 0.5f && maximum.z > 0.0f,
					"even-index uniform samples must span both hemispheres, not one parity band");
			}
		}
	}

	void TestProgressiveHdrMixture()
	{
		constexpr uint32_t Width = 32u;
		constexpr uint32_t Height = 16u;
		TVector<glm::vec4> environment;
		environment.Resize(Width * Height);
		for (glm::vec4& pixel : environment)
		{
			pixel = glm::vec4(1.0f);
		}
		environment[Width * 4u + Width / 2u] = glm::vec4(65504.0f, 65504.0f, 65504.0f, 1.0f);
		Raytracing::GIProbesPathTracer pathTracer;
		pathTracer.SetEnvironmentLinear(environment, glm::uvec2(Width, Height));
		InspectablePathTracer reference;
		reference.SetRuntimeEnvironmentLinear(environment, glm::uvec2(Width, Height));
		Require(reference.UsesEnvironmentImportance(), "the HDR fixture must enable importance sampling");

		GIProbeTraceRequest request;
		request.m_settings.m_randomSeed = 1729u;
		for (uint32_t count : { 1u, 16u, 17u, 32u, 33u, 64u, 65u })
		{
			ProgressiveDirectionProbe partialSampler(&pathTracer);
			const GIProbe partial = TraceIrradiancePrefix(request, partialSampler, count, 129u);
			ProgressiveDirectionProbe completeSampler(&pathTracer);
			const GIProbe complete = TraceIrradiancePrefix(request, completeSampler, count, count);
			RequireSamePrimarySamples(partialSampler, completeSampler);
			uint32_t uniformSamples = 0u;
			for (const auto& sample : partialSampler.m_samples)
			{
				// Facing away makes the direct-light hemisphere term zero, leaving
				// half the environment PDF through the existing exported query.
				const float expectedPdf = 0.5f / (4.0f * glm::pi<float>()) +
					reference.EnvironmentPdf(-sample.m_direction, sample.m_direction);
				Require(IsNear(sample.m_pdf, expectedPdf, 0.00001f * (std::max)(1.0f, expectedPdf)) &&
					IsNear(glm::length(sample.m_direction), 1.0f, 0.00001f),
					"every HDR sample must use the same equal-weight sphere/environment mixture PDF");
				uniformSamples += HasSameVectorBits(sample.m_uniformDirection, sample.m_direction) ? 1u : 0u;
			}
			for (uint32_t coefficient = 0u; coefficient < GIProbeSphericalHarmonicsCoefficientCount;
				++coefficient)
			{
				Require(glm::length(partial.m_irradiance[coefficient] - complete.m_irradiance[coefficient]) < 0.00001f,
					"HDR prefix energy must not depend on whether its budget is final");
			}
			if (count == 65u)
			{
				Require(uniformSamples > 0u && uniformSamples < count,
					"the seeded HDR prefix must exercise both sampling techniques");
				ProgressiveDirectionProbe chunkedSampler(&pathTracer);
				GIProbeIrradianceAccumulator accumulator;
				std::string diagnostic;
				uint32_t begin = 0u;
				for (uint32_t chunk : { 17u, 16u, 32u })
				{
					Require(AccumulateGIProbeIrradianceRange(request, chunkedSampler, glm::vec3(0.0f),
							91u, begin, chunk, 129u, accumulator, diagnostic),
						"odd HDR chunks must accumulate: " + diagnostic);
					begin += chunk;
				}
				GIProbe chunked;
				Require(ResolveGIProbeIrradiance(accumulator, chunked, diagnostic) &&
					HasSameIrradianceBits(partial, chunked),
					"chunking must preserve HDR irradiance bit for bit");
				RequireSamePrimarySamples(partialSampler, chunkedSampler);
			}
		}

		// Technique counts fluctuate at low budgets. Check energy over a fixed seed
		// ensemble rather than requiring exactly half of every odd prefix from each technique.
		for (uint32_t count : { 16u, 17u, 65u })
		{
			GIProbe average;
			for (uint32_t seed = 0u; seed < 128u; ++seed)
			{
				request.m_settings.m_randomSeed = seed;
				ProgressiveDirectionProbe sampler(&pathTracer);
				const GIProbe probe = TraceIrradiancePrefix(request, sampler, count, 129u);
				for (uint32_t coefficient = 0u; coefficient < GIProbeSphericalHarmonicsCoefficientCount;
					++coefficient)
				{
					average.m_irradiance[coefficient] += probe.m_irradiance[coefficient] / 128.0f;
				}
			}
			RequireAnalyticSphereIrradiance(average, count <= 17u ? 0.35f : 0.15f);
		}
	}

	void TestIncrementalProbeIrradianceAccumulation()
	{
		GIProbeTraceRequest request;
		request.m_settings.m_raysPerProbe = 64u;
		request.m_settings.m_bounceCount = 1u;
		request.m_settings.m_randomSeed = 1729u;
		request.m_settings.m_maxRayDistance = 100.0f;
		const SeedDrivenBakeRaySampler sampler;
		const glm::vec3 position(2.0f, 3.0f, 4.0f);
		constexpr uint32_t ProbeSeed = 91u;
		constexpr uint32_t SequenceSamples = 64u;
		std::string diagnostic;

		GIProbeIrradianceAccumulator oneShot;
		Require(AccumulateGIProbeIrradianceRange(
				request,
				sampler,
				position,
				ProbeSeed,
				0u,
				SequenceSamples,
				SequenceSamples,
				oneShot,
				diagnostic),
			"one-shot probe irradiance accumulation should succeed: " +
				diagnostic);
		GIProbe oneShotProbe;
		Require(ResolveGIProbeIrradiance(
				oneShot,
				oneShotProbe,
				diagnostic),
			"one-shot probe irradiance should resolve: " + diagnostic);

		GIProbeIrradianceAccumulator progressive;
		Require(AccumulateGIProbeIrradianceRange(
				request,
				sampler,
				position,
				ProbeSeed,
				0u,
				16u,
				SequenceSamples,
				progressive,
				diagnostic),
			"the first runtime probe sample range should succeed: " +
				diagnostic);
		GIProbe warmProbe;
		Require(ResolveGIProbeIrradiance(
				progressive,
				warmProbe,
				diagnostic) &&
			progressive.m_sampleCount == 16u &&
			std::isfinite(warmProbe.m_irradiance[0].x),
			"a partially warmed runtime probe must resolve finite energy");

		Require(AccumulateGIProbeIrradianceRange(
				request,
				sampler,
				position,
				ProbeSeed,
				16u,
				16u,
				SequenceSamples,
				progressive,
				diagnostic) &&
			AccumulateGIProbeIrradianceRange(
				request,
				sampler,
				position,
				ProbeSeed,
				32u,
				32u,
				SequenceSamples,
				progressive,
				diagnostic),
			"sequential runtime probe ranges should refine without restarting: " +
				diagnostic);
		GIProbe progressiveProbe;
		Require(ResolveGIProbeIrradiance(
				progressive,
				progressiveProbe,
				diagnostic),
			"fully refined runtime probe irradiance should resolve: " +
				diagnostic);
		for (uint32_t coefficientIndex = 0u;
			coefficientIndex < GIProbeSphericalHarmonicsCoefficientCount;
			++coefficientIndex)
		{
			for (uint32_t component = 0u; component < 3u; ++component)
			{
				Require(IsNear(
						progressiveProbe.m_irradiance[coefficientIndex][component],
						oneShotProbe.m_irradiance[coefficientIndex][component],
						0.000001f),
					"incremental probe ranges must match one-shot irradiance");
			}
		}

		const uint32_t completedSamples = progressive.m_sampleCount;
		Require(!AccumulateGIProbeIrradianceRange(
				request,
				sampler,
				position,
				ProbeSeed,
				16u,
				1u,
				SequenceSamples,
				progressive,
				diagnostic) &&
			progressive.m_sampleCount == completedSamples,
			"overlapping or repeated sample ranges must be rejected without mutation");

		std::atomic<bool> cancel{ true };
		request.m_cancel = &cancel;
		GIProbeIrradianceAccumulator cancelled;
		Require(!AccumulateGIProbeIrradianceRange(
				request,
				sampler,
				position,
				ProbeSeed,
				0u,
				16u,
				SequenceSamples,
				cancelled,
				diagnostic) &&
			cancelled.m_sampleCount == 0u,
			"cancelled runtime probe tracing must not publish samples");

		cancel.store(false, std::memory_order_release);
		const CancellingBakeRaySampler cancellingSampler(cancel);
		GIProbeIrradianceAccumulator interrupted;
		Require(!AccumulateGIProbeIrradianceRange(
				request,
				cancellingSampler,
				position,
				ProbeSeed,
				0u,
				16u,
				SequenceSamples,
				interrupted,
				diagnostic) &&
			interrupted.m_sampleCount == 0u &&
			interrupted.m_sequenceSampleCount == 0u,
			"cancellation during a runtime batch must discard the entire batch");
	}

	void TestReusableProbeTransportTracing()
	{
		GIProbesBakeRequest bakeRequest;
		bakeRequest.m_stateName = "Reusable Transport";
		bakeRequest.m_volumeMin = glm::vec3(0.0f);
		bakeRequest.m_volumeMax = glm::vec3(1.0f);
		bakeRequest.m_settings.m_raysPerProbe = 8u;
		bakeRequest.m_settings.m_bounceCount = 1u;
		bakeRequest.m_settings.m_maxSubdivisionLevel = 0u;
		bakeRequest.m_settings.m_minProbeSpacing = 1.0f;
		bakeRequest.m_settings.m_maxRayDistance = 10.0f;

		const DirectionalDistanceBakeRaySampler sampler;
		const GIProbesBakeResult baked = GIProbesBaker::Bake(
			bakeRequest,
			sampler);
		Require(baked.IsSuccess(),
			"reference transport bake should succeed: " + baked.m_diagnostic);
		const GIProbe& bakedProbe = baked.m_data->m_probes[0];
		GIProbe tracedProbe;
		tracedProbe.m_position =
			bakedProbe.m_position - bakedProbe.m_relocationOffset;

		GIProbeTraceRequest traceRequest;
		traceRequest.m_settings = bakeRequest.m_settings;
		traceRequest.m_volumeMin = bakeRequest.m_volumeMin;
		traceRequest.m_volumeMax = bakeRequest.m_volumeMax;
		const float visibilityMaxDistance =
			CalculateGIProbeVisibilityMaxDistance(
				*baked.m_data,
				baked.m_data->m_bricks[0]);
		std::string diagnostic;
		Require(TraceGIProbeTransport(
				traceRequest,
				sampler,
				0u,
				visibilityMaxDistance,
				tracedProbe,
				diagnostic),
			"standalone runtime transport tracing should succeed: " +
				diagnostic);
		Require(HasSameTransportBits(tracedProbe, bakedProbe),
			"standalone runtime transport must match the established bake path");

		std::atomic<bool> cancel{ true };
		traceRequest.m_cancel = &cancel;
		GIProbe untouched = tracedProbe;
		Require(!TraceGIProbeTransport(
				traceRequest,
				sampler,
				0u,
				visibilityMaxDistance,
				untouched,
				diagnostic) &&
			HasSameProbeBits(untouched, tracedProbe),
			"cancelled standalone transport must preserve the last probe state");
	}

	RuntimeGIProbesStartRequest MakeRuntimeGIProbesRequest(
		const TSharedPtr<IGIProbeBakeRaySampler>& sampler,
		uint64_t geometryGeneration,
		uint64_t lightingGeneration)
	{
		RuntimeGIProbesStartRequest request;
		request.m_sampler = sampler;
		request.m_priorityPosition = glm::vec3(0.0f);
		request.m_geometryBounds.m_min = glm::vec3(-0.1f, -0.1f, -2.1f);
		request.m_geometryBounds.m_max = glm::vec3(0.1f, 0.1f, -1.9f);
		request.m_geometryGeneration = geometryGeneration;
		request.m_lightingGeneration = lightingGeneration;
		request.m_randomSeed = 9187u;
		request.m_worldSettings.m_bounceCount = 1u;
		request.m_worldSettings.m_minProbeSpacing = 1.0f;
		request.m_worldSettings.m_maxRayDistance = 10.0f;
		request.m_qualitySettings.m_bEnabled = true;
		request.m_qualitySettings.m_maxActiveProbes = 8u;
		request.m_qualitySettings.m_initialSamplesPerProbe = 16u;
		request.m_qualitySettings.m_targetSamplesPerProbe = 32u;
		request.m_qualitySettings.m_workerCount = 1u;
		request.m_qualitySettings.m_cpuDutyFraction = 1.0f;
		request.m_qualitySettings.m_cpuBudgetMilliseconds = 4.0f;
		request.m_qualitySettings.m_maxPublicationsPerSecond = 60.0f;
		request.m_qualitySettings.m_initialPublicationCoverage = 0.125f;
		return request;
	}

	template<typename TPredicate>
	bool WaitForRuntimeGIProbes(
		RuntimeGIProbesService& service,
		TPredicate&& predicate,
		std::chrono::milliseconds timeout = std::chrono::seconds(2))
	{
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		do
		{
			service.Tick();
			if (predicate(service.GetStatus()))
			{
				return true;
			}
			std::this_thread::yield();
		}
		while (std::chrono::steady_clock::now() < deadline);
		service.Tick();
		return predicate(service.GetStatus());
	}

	void TestRuntimeGIProbesServiceLifecycleAndPublication()
	{
		RuntimeGIProbesService service;
		service.SetWorkAllowed(false);
		auto constantSampler =
			TSharedPtr<ConstantBakeRaySampler>::Make(glm::vec3(0.5f));
		TSharedPtr<IGIProbeBakeRaySampler> sampler = constantSampler;
		RuntimeGIProbesStartRequest request = MakeRuntimeGIProbesRequest(
			sampler,
			11u,
			21u);
		std::string diagnostic;
		RuntimeGIProbesQualitySettings workerLimit =
			request.m_qualitySettings;
		workerLimit.m_workerCount = 16u;
		Require(workerLimit.Validate(diagnostic),
			"runtime GI must accept up to sixteen low-priority workers: " +
				diagnostic);
		workerLimit.m_workerCount = 17u;
		Require(!workerLimit.Validate(diagnostic),
			"runtime GI must reject worker counts above sixteen");
		RuntimeGIProbesStartRequest missingGeometryRequest = request;
		missingGeometryRequest.m_geometryBounds = {};
		Require(!service.Start(missingGeometryRequest, diagnostic) &&
			diagnostic.find("prepared-scene geometry bounds") !=
				std::string::npos,
			"runtime placement must reject a request without prepared geometry bounds");
		Require(service.Start(request, diagnostic),
			"the bounded runtime GI service should accept a prepared sampler: " +
				diagnostic);
		Require(
			service.GetStatus().m_lifecycle ==
				ERuntimeGIProbesLifecycle::Throttled &&
			service.GetStatus().m_readyProbeCount == 0u &&
			!service.GetPublishedData(),
			"runtime tracing must remain idle while frame headroom disallows work");

		service.SetPaused(true);
		service.SetWorkAllowed(true);
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
		Require(
			service.GetStatus().m_lifecycle ==
				ERuntimeGIProbesLifecycle::Paused &&
			service.GetStatus().m_readyProbeCount == 0u &&
			!service.GetPublishedData(),
			"pause must prevent queued probes from entering placement or tracing");

		service.SetPaused(false);
		Require(WaitForRuntimeGIProbes(
				service,
				[&service](const RuntimeGIProbesStatus& status)
				{
					return status.m_readyProbeCount > 0u &&
						service.GetPublishedData();
				}),
			"runtime probes should reach initial coverage and publish within the test budget");

		const RuntimeGIProbesStatus publishedStatus = service.GetStatus();
		GIProbesDataPtr firstPublished = service.GetPublishedData();
		Require(
			firstPublished &&
			publishedStatus.m_activeProbeCount == 8u &&
			publishedStatus.m_activeProbeCount <= publishedStatus.m_capacity &&
			publishedStatus.m_publishedRevision > 0u &&
			publishedStatus.m_publishedBytes > 0u,
			"runtime publication must remain inside the configured capacity and expose telemetry");
		Require(firstPublished->Validate(diagnostic),
			"a runtime publication must satisfy the existing probe payload contract: " +
				diagnostic);
		uint32_t usableProbeCount = 0u;
		for (const GIProbe& probe : firstPublished->m_probes)
		{
			if ((probe.m_flags & static_cast<uint32_t>(EGIProbeFlag::Valid)) == 0u)
			{
				continue;
			}
			++usableProbeCount;
			Require(
				std::isfinite(probe.m_irradiance[0].x) &&
				probe.m_irradiance[0].x > 0.0f,
				"a ready runtime probe must never publish cleared or non-finite irradiance");
		}
		Require(usableProbeCount > 0u,
			"initial runtime coverage must contain at least one usable probe");

		auto failingSampler = TSharedPtr<FailingBakeRaySampler>::Make();
		TSharedPtr<IGIProbeBakeRaySampler> failingSamplerBase = failingSampler;
		RuntimeGIProbesStartRequest failingRequest = MakeRuntimeGIProbesRequest(
			failingSamplerBase,
			12u,
			22u);
		Require(service.Start(failingRequest, diagnostic),
			"a new prepared generation should start before its trace failure is observed");
		Require(
			service.GetPublishedData().GetRawPtr() == firstPublished.GetRawPtr(),
			"starting a replacement generation must retain the last immutable publication");
		Require(WaitForRuntimeGIProbes(
				service,
				[](const RuntimeGIProbesStatus& status)
				{
					return status.m_lifecycle ==
						ERuntimeGIProbesLifecycle::Failed;
				}),
			"the service must expose a failed replacement generation");
		Require(
			service.GetPublishedData().GetRawPtr() == firstPublished.GetRawPtr() &&
			service.GetStatus().m_diagnostic.find("intentional") !=
				std::string::npos,
			"a failed generation must preserve the previous GI snapshot and diagnostic");

		RuntimeGIProbesStartRequest replacementRequest = MakeRuntimeGIProbesRequest(
			sampler,
			13u,
			23u);
		Require(service.Start(replacementRequest, diagnostic),
			"the solver should restart after a failed generation: " + diagnostic);
		const uint64_t firstRevision = publishedStatus.m_publishedRevision;
		Require(WaitForRuntimeGIProbes(
				service,
				[&service, firstRevision](const RuntimeGIProbesStatus& status)
				{
					return status.m_publishedRevision > firstRevision &&
						service.GetPublishedData();
				}),
			"a later valid generation should replace the retained snapshot");
		Require(
			service.GetPublishedData().GetRawPtr() != firstPublished.GetRawPtr() &&
			service.GetStatus().m_sceneGeneration == 13u &&
			service.GetStatus().m_lightingGeneration == 23u,
			"only the current scene and lighting generation may become visible");

		service.Disable();
		Require(
			service.GetStatus().m_lifecycle ==
				ERuntimeGIProbesLifecycle::Disabled &&
			!service.GetPublishedData(),
			"disabling the experimental provider must stop publishing transient data");
	}

	void TestRuntimeGIProbesFixedGridReuseAndBudgets()
	{
		RuntimeGIProbesService service;
		auto constantSampler =
			TSharedPtr<ConstantBakeRaySampler>::Make(glm::vec3(0.25f));
		TSharedPtr<IGIProbeBakeRaySampler> sampler = constantSampler;
		RuntimeGIProbesStartRequest request = MakeRuntimeGIProbesRequest(
			sampler,
			31u,
			41u);
		request.m_qualitySettings.m_maxActiveProbes = 64u;
		request.m_qualitySettings.m_initialSamplesPerProbe = 16u;
		request.m_qualitySettings.m_targetSamplesPerProbe = 32u;
		request.m_qualitySettings.m_maxDirtyUploadBytesPerFrame = 64u * 1024u;
		request.m_geometryBounds.m_min = glm::vec3(-0.1f, -0.1f, -9.0f);
		request.m_geometryBounds.m_max = glm::vec3(0.6f, 0.1f, -2.0f);
		std::string diagnostic;
		Require(service.Start(request, diagnostic),
			"the runtime scene grid should start: " + diagnostic);
		Require(WaitForRuntimeGIProbes(
				service,
				[](const RuntimeGIProbesStatus& status)
				{
					return status.m_lifecycle ==
						ERuntimeGIProbesLifecycle::Ready &&
						status.m_publishedRevision > 0u;
				}),
			"the runtime scene grid should converge within the test budget");

		const GIProbesDataPtr firstPublished = service.GetPublishedData();
		Require(firstPublished && firstPublished->Validate(diagnostic),
			"the converged runtime grid must satisfy the probe payload contract: " +
				diagnostic);
		Require(firstPublished->m_bricks.Num() == 1u &&
			firstPublished->m_bakeSettings.m_maxSubdivisionLevel == 0u &&
			firstPublished->m_bricks[0].m_subdivisionLevel == 0u &&
			firstPublished->m_probes.Num() <=
				request.m_qualitySettings.m_maxActiveProbes,
			"runtime GI must use one fixed scene-wide grid within its capacity");
		const GIProbeBrick& fixedGrid = firstPublished->m_bricks[0];
		Require(glm::all(glm::lessThanEqual(
				fixedGrid.m_min,
				request.m_geometryBounds.m_min)) &&
			glm::all(glm::greaterThanEqual(
				fixedGrid.m_max,
				request.m_geometryBounds.m_max)),
			"the automatically sized runtime grid must cover all prepared geometry bounds");

		const uint64_t visibilityBeforeMove =
			constantSampler->GetVisibilitySampleCount();
		service.SetWorkAllowed(false);
		RuntimeGIProbesStartRequest movedRequest = request;
		movedRequest.m_priorityPosition.x += 12.25f;
		movedRequest.m_qualitySettings.m_cpuBudgetMilliseconds = 0.000001f;
		Require(service.Start(movedRequest, diagnostic),
			"changing the priority camera should start a compatible generation: " +
				diagnostic);
		const RuntimeGIProbesStatus movedStatus = service.GetStatus();
		Require(movedStatus.m_readyProbeCount == movedStatus.m_activeProbeCount &&
			IsNear(movedStatus.m_refinement, 1.0f),
			"camera motion must preserve and reuse every fixed-grid probe");
		service.SetWorkAllowed(true);
		service.Tick(0.0f);
		Require(WaitForRuntimeGIProbes(
				service,
				[](const RuntimeGIProbesStatus& status)
				{
					return status.m_lifecycle ==
						ERuntimeGIProbesLifecycle::Ready;
				}),
			"the camera-independent runtime grid should remain converged");
		const uint64_t visibilityAfterMove =
			constantSampler->GetVisibilitySampleCount();
		Require(visibilityAfterMove == visibilityBeforeMove,
			"camera movement must not retrace a stable geometry-clipped layout");

		service.SetWorkAllowed(false);
		const uint64_t visibilityBeforeLightingChange =
			constantSampler->GetVisibilitySampleCount();
		const uint64_t irradianceBeforeLightingChange =
			constantSampler->GetIrradianceSampleCount();
		RuntimeGIProbesStartRequest relitRequest = movedRequest;
		++relitRequest.m_lightingGeneration;
		relitRequest.m_qualitySettings.m_cpuBudgetMilliseconds =
			request.m_qualitySettings.m_cpuBudgetMilliseconds;
		Require(service.Start(relitRequest, diagnostic),
			"a lighting-only generation should restart irradiance: " + diagnostic);
		Require(service.GetStatus().m_readyProbeCount == 0u,
			"valid probes must warm new irradiance before a lighting generation publishes");
		service.SetWorkAllowed(true);
		Require(WaitForRuntimeGIProbes(
				service,
				[](const RuntimeGIProbesStatus& status)
				{
					return status.m_lifecycle ==
						ERuntimeGIProbesLifecycle::Ready;
				}),
			"the lighting-only generation should converge");
		Require(constantSampler->GetVisibilitySampleCount() ==
				visibilityBeforeLightingChange &&
			constantSampler->GetIrradianceSampleCount() >
				irradianceBeforeLightingChange,
			"lighting-only invalidation must reuse placement and visibility while retracing irradiance");

		service.Disable();
		RuntimeGIProbesStartRequest boundedRequest = request;
		boundedRequest.m_qualitySettings.m_maxActiveProbes =
			RuntimeGIProbesHardMaxActiveProbes;
		boundedRequest.m_qualitySettings.m_maxDirtyUploadBytesPerFrame =
			16u * 1024u;
		Require(service.Start(boundedRequest, diagnostic),
			"a small publication budget should reduce effective runtime capacity: " +
				diagnostic);
		Require(service.GetStatus().m_capacity <
				RuntimeGIProbesHardMaxActiveProbes &&
			service.GetStatus().m_activeProbeCount <=
				service.GetStatus().m_capacity,
			"the automatically sized grid must remain inside both probe and publication limits");
		Require(WaitForRuntimeGIProbes(
				service,
				[](const RuntimeGIProbesStatus& status)
				{
					return status.m_lifecycle ==
						ERuntimeGIProbesLifecycle::Ready &&
						status.m_publishedRevision > 0u;
				}),
			"the publication-limited grid should still converge");
		Require(service.GetStatus().m_publishedBytes <=
				boundedRequest.m_qualitySettings.m_maxDirtyUploadBytesPerFrame,
			"a runtime snapshot must never exceed its configured publication budget");

		service.Disable();
		boundedRequest.m_qualitySettings.m_maxDirtyUploadBytesPerFrame = 1u;
		Require(!service.Start(boundedRequest, diagnostic) &&
			diagnostic.find("minimum eight-probe grid") != std::string::npos,
			"an impossible publication budget must be rejected before workers start");
	}

	void TestRuntimeGIProbesCameraIndependence()
	{
		struct CameraCase
		{
			const char* m_name;
			glm::vec3 m_firstPosition;
			glm::vec3 m_step;
			uint32_t m_viewCount;
			glm::vec3 m_boundsMin;
			glm::vec3 m_boundsMax;
			uint32_t m_maxActiveProbes;
			uint64_t m_geometryGeneration;
			uint64_t m_lightingGeneration;
		};
		const CameraCase cases[] =
		{
			{ "RuntimeGIProbesNearCamera", { 0, 0, 0 }, { 0, 0, 1 }, 2,
				{ -0.1f, -0.1f, -64 }, { 0.1f, 0.1f, 576 }, 64, 51, 61 },
			{ "RuntimeGIProbesFarCamera", { 0, 0, 0 }, { 0, 0, 512 }, 2,
				{ -0.1f, -0.1f, -64 }, { 0.1f, 0.1f, 576 }, 64, 51, 61 },
			{ "RuntimeGIProbesManyViews", { 4096, 0, 0 }, { 4096, 0, 0 }, 16,
				{ 4000, -0.1f, -64 }, { 66000, 0.1f, -1 }, 8, 71, 81 }
		};
		for (const auto& cameraCase : cases)
		{
			RunTest(cameraCase.m_name, [&]
				{
					RuntimeGIProbesService service;
					auto sampler = TSharedPtr<ConstantBakeRaySampler>::Make(glm::vec3(0.25f));
					auto request = MakeRuntimeGIProbesRequest(sampler,
						cameraCase.m_geometryGeneration, cameraCase.m_lightingGeneration);
					request.m_priorityPosition = cameraCase.m_firstPosition;
					request.m_geometryBounds.m_min = cameraCase.m_boundsMin;
					request.m_geometryBounds.m_max = cameraCase.m_boundsMax;
					request.m_qualitySettings.m_maxActiveProbes = cameraCase.m_maxActiveProbes;
					request.m_qualitySettings.m_initialSamplesPerProbe = 16;
					request.m_qualitySettings.m_targetSamplesPerProbe = 16;
					request.m_qualitySettings.m_maxDirtyUploadBytesPerFrame = 64 * 1024;
					std::string diagnostic;
					Require(service.Start(request, diagnostic), "camera fixture must start: " + diagnostic);
					Require(WaitForRuntimeGIProbes(service, [](const auto& status)
						{ return status.m_lifecycle == ERuntimeGIProbesLifecycle::Ready; }),
						"scene-wide grid must converge before camera motion");
					const auto initialData = service.GetPublishedData();
					Require(initialData && initialData->m_bricks.Num() == 1,
						"camera fixture must publish one fixed scene-wide brick");
					const auto visibilitySamples = sampler->GetVisibilitySampleCount();
					const auto irradianceSamples = sampler->GetIrradianceSampleCount();
					const auto requireNoRetrace = [&]
					{
						const auto status = service.GetStatus();
						Require(status.m_readyProbeCount == status.m_activeProbeCount && IsNear(status.m_refinement, 1) &&
							sampler->GetVisibilitySampleCount() == visibilitySamples &&
							sampler->GetIrradianceSampleCount() == irradianceSamples,
							"camera motion must retain every converged probe without tracing visibility or irradiance again");
					};
					requireNoRetrace();
					for (uint32_t view = 1; view < cameraCase.m_viewCount; ++view)
					{
						request.m_priorityPosition = cameraCase.m_firstPosition + cameraCase.m_step * float(view);
						Require(service.Start(request, diagnostic), "moved camera must reuse the grid: " + diagnostic);
						requireNoRetrace();
						Require(WaitForRuntimeGIProbes(service, [](const auto& status)
							{ return status.m_lifecycle == ERuntimeGIProbesLifecycle::Ready; }),
							"moved camera must leave the fixed grid ready");
						requireNoRetrace();
					}
					service.SetWorkAllowed(false);
					request.m_priorityPosition = cameraCase.m_firstPosition;
					Require(service.Start(request, diagnostic), "original camera must reuse the grid while throttled: " + diagnostic);
					requireNoRetrace();
					service.Disable();
				});
		}
	}

	void TestRuntimeGIProbesContentIdentity()
	{
		std::array<GIProbesDataPtr, 3> publications;
		const std::array radiance{ 0.25f, 0.5f, 0.25f };
		for (size_t i = 0; i < publications.size(); ++i)
		{
			RuntimeGIProbesService service;
			auto request = MakeRuntimeGIProbesRequest(
				TSharedPtr<ConstantBakeRaySampler>::Make(glm::vec3(radiance[i])), 11, 21);
			request.m_qualitySettings.m_targetSamplesPerProbe = 16;
			request.m_qualitySettings.m_initialPublicationCoverage = 1.0f;
			std::string diagnostic;
			Require(service.Start(request, diagnostic), diagnostic);
			Require(WaitForRuntimeGIProbes(service, [](const RuntimeGIProbesStatus& status)
				{ return status.m_lifecycle == ERuntimeGIProbesLifecycle::Ready; }),
				"independent GI services must finish their publications");
			publications[i] = service.GetPublishedData();
			Require(publications[i] && service.GetStatus().m_publishedRevision == 1,
				"each independent service must produce its first complete publication");
		}
		Require(publications[0]->m_probes[0].m_irradiance[0] != publications[1]->m_probes[0].m_irradiance[0],
			"different radiance must produce different coefficients");
		Require(publications[0]->m_lightingHash != publications[1]->m_lightingHash,
			"lighting identity must distinguish different content with equal service revision and generation");
		Require(publications[0] != publications[2] && publications[0]->m_lightingHash == publications[2]->m_lightingHash,
			"identical lighting must retain its identity across independent services and allocations");
	}

	void TestRuntimeGIProbesProgressiveSamplingPublication()
	{
		RuntimeGIProbesService service;
		auto constantSampler =
			TSharedPtr<ConstantBakeRaySampler>::Make(glm::vec3(0.25f));
		TSharedPtr<IGIProbeBakeRaySampler> sampler = constantSampler;
		RuntimeGIProbesStartRequest request = MakeRuntimeGIProbesRequest(
			sampler,
			111u,
			121u);
		request.m_qualitySettings.m_maxActiveProbes = 64u;
		request.m_qualitySettings.m_initialSamplesPerProbe = 16u;
		request.m_qualitySettings.m_targetSamplesPerProbe = 32u;
		request.m_qualitySettings.m_workerCount = 1u;
		request.m_qualitySettings.m_cpuBudgetMilliseconds = 4.0f;
		request.m_qualitySettings.m_maxPublicationsPerSecond = 60.0f;
		request.m_qualitySettings.m_initialPublicationCoverage = 0.125f;
		request.m_qualitySettings.m_maxDirtyUploadBytesPerFrame = 64u * 1024u;
		request.m_geometryBounds.m_min = glm::vec3(-0.1f, -0.1f, -9.0f);
		request.m_geometryBounds.m_max = glm::vec3(0.6f, 0.1f, -2.0f);
		std::string diagnostic;
		Require(service.Start(request, diagnostic),
			"the progressive runtime GI fixture should start: " + diagnostic);
		Require(WaitForRuntimeGIProbes(
				service,
				[](const RuntimeGIProbesStatus& status)
				{
					return status.m_publishedRevision > 0u;
				}),
			"runtime GI should publish probes after their initial sample pass");

		const RuntimeGIProbesStatus initialStatus = service.GetStatus();
		const GIProbesDataPtr initialPublication = service.GetPublishedData();
		Require(initialPublication && initialPublication->m_bricks.Num() == 1u &&
			initialStatus.m_readyProbeCount < initialStatus.m_activeProbeCount,
			"the fixed grid may publish completed 16-sample probes before all probes warm");
		bool bHasReadyProbe = false;
		bool bHasPendingProbe = false;
		for (const GIProbe& probe : initialPublication->m_probes)
		{
			const bool bValid = (probe.m_flags &
				static_cast<uint32_t>(EGIProbeFlag::Valid)) != 0u;
			bHasReadyProbe |= bValid;
			bHasPendingProbe |= !bValid;
			if (bValid)
			{
				for (const auto normal : { glm::vec3(1, 0, 0), glm::vec3(-1, 0, 0),
					glm::vec3(0, 1, 0), glm::vec3(0, -1, 0), glm::vec3(0, 0, 1), glm::vec3(0, 0, -1) })
				{
					const auto irradiance = EvaluateProbeIrradianceSH(probe.m_irradiance, normal);
					Require(glm::all(glm::lessThanEqual(glm::abs(irradiance - glm::vec3(0.25f)), glm::vec3(0.075f))),
						"ready probes in a partial publication must already approximate constant irradiance in all directions");
				}
			}
		}
		Require(bHasReadyProbe && bHasPendingProbe,
			"initial publication must preserve both completed probes and fallback cells");

		const uint64_t initialRevision = initialStatus.m_publishedRevision;
		Require(WaitForRuntimeGIProbes(
				service,
				[initialRevision](const RuntimeGIProbesStatus& status)
				{
					return status.m_lifecycle ==
						ERuntimeGIProbesLifecycle::Ready &&
						status.m_publishedRevision > initialRevision;
				}),
			"runtime probes should refine from 16 samples to the target without changing layout");
		service.Disable();
	}

	void TestRuntimeGIProbesInitialSphereCoverage()
	{
		struct SampleBudget
		{
			uint32_t m_initial;
			uint32_t m_target;
			float m_initialTolerance;
			float m_finalTolerance;
		};
		const SampleBudget budgets[] = { { 16, 65, 0.30f, 0.12f },
			{ 17, 65, 0.30f, 0.12f }, { 64, 256, 0.12f, 0.06f } };
		for (const auto& budget : budgets)
		{
			float initialErrorSum = 0;
			float finalErrorSum = 0;
			for (uint32_t seed : { 0u, 1729u, 9187u })
			{
				RuntimeGIProbesService service;
				auto analyticSampler = TSharedPtr<AnalyticSphereSampler>::Make();
				TSharedPtr<IGIProbeBakeRaySampler> sampler = analyticSampler;
				RuntimeGIProbesStartRequest request = MakeRuntimeGIProbesRequest(sampler, 141u, 151u);
				request.m_randomSeed = seed;
				request.m_qualitySettings.m_initialSamplesPerProbe = budget.m_initial;
				request.m_qualitySettings.m_targetSamplesPerProbe = budget.m_target;
				std::string diagnostic;
				Require(service.Start(request, diagnostic),
					"the analytic runtime GI fixture should start: " + diagnostic);
				Require(WaitForRuntimeGIProbes(service, [](const RuntimeGIProbesStatus& status)
					{
						return status.m_publishedRevision > 0u;
					}), "the runtime worker must publish its initial sphere samples");

				const RuntimeGIProbesStatus initial = service.GetStatus();
				const GIProbesDataPtr initialData = service.GetPublishedData();
				// Headless execution runs one real worker job per Tick, so this observes
				// the initial milestone before any probe starts its refinement pass.
				Require(initialData && initial.m_activeProbeCount == 8u &&
					initial.m_readyProbeCount == initial.m_activeProbeCount && initial.m_refinement < 1.0f &&
					analyticSampler->GetSampleCount() == static_cast<uint64_t>(initial.m_activeProbeCount) * budget.m_initial,
					"first publication must contain only the configured initial sample prefixes");
				float initialError = 0;
				for (const GIProbe& probe : initialData->m_probes)
				{
					Require((probe.m_flags & static_cast<uint32_t>(EGIProbeFlag::Valid)) != 0u,
						"unoccluded analytic probes must be ready in the initial publication");
					initialError = std::max(initialError, AnalyticSphereIrradianceError(probe));
				}
				Require(initialError <= budget.m_initialTolerance,
					"initial published probes must reproduce constant/hemisphere irradiance in opposite directions");
				const GIProbe retainedInitialProbe = initialData->m_probes[0];

				GIProbeTraceRequest traceRequest;
				traceRequest.m_settings.m_randomSeed = request.m_randomSeed;
				const AnalyticSphereSampler referenceSampler;
				const GIProbe complete = TraceIrradiancePrefix(traceRequest, referenceSampler, budget.m_target, budget.m_target);
				Require(WaitForRuntimeGIProbes(service, [&](const RuntimeGIProbesStatus& status)
					{
						const GIProbesDataPtr data = service.GetPublishedData();
						return status.m_lifecycle == ERuntimeGIProbesLifecycle::Ready &&
							status.m_publishedRevision > initial.m_publishedRevision && data &&
							!data->m_probes.IsEmpty() && HasSameIrradianceBits(data->m_probes[0], complete);
					}), "the runtime worker must publish the completed sample budget");
				Require(analyticSampler->GetSampleCount() == static_cast<uint64_t>(initial.m_activeProbeCount) * budget.m_target,
					"refinement must extend each prefix without retracing its earlier irradiance samples");
				const GIProbesDataPtr finalData = service.GetPublishedData();
				uint64_t transportHash = 0;
				Require(ComputeGIProbesTransportHash(*finalData, transportHash) &&
					finalData->m_transportHash == transportHash && finalData != initialData,
					"the real runtime publisher must use complete transport content identity");
				RHI::RHIGlobalIlluminationSnapshot initialSnapshot;
				initialSnapshot.m_layout = initialData;
				RHI::RHIGlobalIlluminationSnapshot finalSnapshot;
				finalSnapshot.m_layout = finalData;
				Require(RHI::ComputeGlobalIlluminationLayoutSignature(initialSnapshot) ==
					RHI::ComputeGlobalIlluminationLayoutSignature(finalSnapshot),
					"fully covered runtime SH refinement must not invalidate the GPU layout");
				float finalError = 0;
				for (const GIProbe& probe : finalData->m_probes)
				{
					Require(HasSameIrradianceBits(probe, complete),
						"published runtime irradiance must match the completed production accumulator");
					finalError = std::max(finalError, AnalyticSphereIrradianceError(probe));
				}
				Require(finalError <= budget.m_finalTolerance,
					"refined published irradiance must meet the tighter analytic error bound");
				Require(HasSameProbeBits(initialData->m_probes[0], retainedInitialProbe),
					"refining a later publication must not mutate a retained initial probe");
				initialErrorSum += initialError;
				finalErrorSum += finalError;
				std::cout << "ProbeRadiometry initial=" << budget.m_initial << " target=" << budget.m_target
					<< " seed=" << seed << " error=" << initialError << " -> " << finalError << '\n';
				service.Disable();
			}
			// A single noisy prefix need not improve monotonically. The fixed seed
			// ensemble must improve, and every publication has its own error bound.
			Require(finalErrorSum < initialErrorSum,
				"refinement must reduce analytic irradiance error across the fixed seed ensemble");
		}
	}

	void TestRuntimeGIProbesRetainRelocationAcrossCameraMotion()
	{
		RuntimeGIProbesService service;
		auto boundarySampler = TSharedPtr<BoundaryRelocationSampler>::Make();
		TSharedPtr<IGIProbeBakeRaySampler> sampler = boundarySampler;
		RuntimeGIProbesStartRequest request = MakeRuntimeGIProbesRequest(
			sampler,
			91u,
			101u);
		request.m_geometryBounds.m_min = glm::vec3(-10.0f, -0.1f, -8.0f);
		request.m_geometryBounds.m_max = glm::vec3(10.0f, 0.1f, -1.0f);
		request.m_qualitySettings.m_maxActiveProbes = 256u;
		request.m_qualitySettings.m_initialSamplesPerProbe = 16u;
		request.m_qualitySettings.m_targetSamplesPerProbe = 16u;
		request.m_qualitySettings.m_maxDirtyUploadBytesPerFrame =
			128u * 1024u;
		std::string diagnostic;
		Require(service.Start(request, diagnostic),
			"the relocation-boundary runtime view should start: " + diagnostic);
		Require(WaitForRuntimeGIProbes(
				service,
				[](const RuntimeGIProbesStatus& status)
				{
					return status.m_lifecycle ==
						ERuntimeGIProbesLifecycle::Ready &&
						status.m_publishedRevision > 0u;
				}),
			"the relocation-boundary runtime view should publish");

		const GIProbesDataPtr firstPublished = service.GetPublishedData();
		Require(firstPublished && firstPublished->m_bricks.Num() == 1u,
			"the relocation-boundary fixture should publish one runtime brick");
		bool bFoundRelocation = false;
		for (const GIProbe& probe : firstPublished->m_probes)
		{
			bFoundRelocation |= (probe.m_flags & static_cast<uint32_t>(
				EGIProbeFlag::Relocated)) != 0u;
			Require(glm::all(glm::greaterThanEqual(
					probe.m_position,
					firstPublished->m_volumeMin)) &&
				glm::all(glm::lessThanEqual(
					probe.m_position,
					firstPublished->m_volumeMax)),
				"relocated runtime probes must stay inside the fixed grid");
		}
		Require(bFoundRelocation,
			"the fixture must produce at least one relocated runtime probe");

		const uint64_t firstRevision =
			service.GetStatus().m_publishedRevision;
		const uint64_t samplesBeforeMove = boundarySampler->GetSampleCount();
		RuntimeGIProbesStartRequest movedRequest = request;
		movedRequest.m_priorityPosition.x += 1.0f;
		Require(service.Start(movedRequest, diagnostic),
			"the moved relocation-boundary view should start: " + diagnostic);
		Require(WaitForRuntimeGIProbes(
				service,
				[firstRevision](const RuntimeGIProbesStatus& status)
				{
					return status.m_lifecycle ==
						ERuntimeGIProbesLifecycle::Failed ||
						status.m_publishedRevision > firstRevision;
				}),
			"the moved relocation-boundary view should finish its replacement");
		const RuntimeGIProbesStatus movedStatus = service.GetStatus();
		const GIProbesDataPtr movedPublished = service.GetPublishedData();
		Require(movedStatus.m_lifecycle !=
				ERuntimeGIProbesLifecycle::Failed &&
			movedStatus.m_publishedRevision > firstRevision &&
			movedPublished && movedPublished->Validate(diagnostic) &&
			boundarySampler->GetSampleCount() == samplesBeforeMove,
			"camera motion must retain relocated probes without retracing: " +
				movedStatus.m_diagnostic + " " + diagnostic);
		service.Disable();
	}

	void TestBakeWorkerFailureDiagnostics()
	{
		GIProbesBakeRequest request;
		request.m_stateName = "Worker Failure";
		request.m_volumeMin = glm::vec3(0.0f);
		request.m_volumeMax = glm::vec3(1.0f);
		request.m_settings.m_raysPerProbe = 8u;
		request.m_settings.m_bounceCount = 1u;
		request.m_settings.m_maxSubdivisionLevel = 0u;
		request.m_settings.m_minProbeSpacing = 1.0f;

		using Failure = ConcurrentFailureSampler::Failure;
		struct FailureCase
		{
			Failure m_failure;
			EGIProbesBakeStatus m_status;
			const char* m_diagnostic;
		};
		const FailureCase cases[] =
		{
			{ Failure::ReturnFalse, EGIProbesBakeStatus::SamplingFailed, "intentional sampler failure 0" },
			{ Failure::StandardException, EGIProbesBakeStatus::InvalidResult,
				"GI probe bake worker failed: intentional sampler exception 0" },
			{ Failure::UnknownException, EGIProbesBakeStatus::InvalidResult,
				"GI probe bake worker failed with an unknown error" }
		};
		for (const auto& failure : cases)
		{
			const ConcurrentFailureSampler sampler(failure.m_failure, 1u);
			const auto result = GIProbesBaker::Bake(request, sampler);
			Require(sampler.HasCompletedAllWorkers() && result.m_status == failure.m_status &&
				result.m_diagnostic == failure.m_diagnostic && !result.m_data,
				"the inline bake worker must preserve each failure's exact status and diagnostic; mode=" +
				std::to_string(static_cast<uint32_t>(failure.m_failure)) + ", status=" +
				std::to_string(static_cast<uint32_t>(result.m_status)) + ", diagnostic=" + result.m_diagnostic);
		}

		request.m_threadCount = 4u;
		for (uint32_t iteration = 0u; iteration < 8u; ++iteration)
		{
			const ConcurrentFailureSampler sampler(Failure::Mixed, request.m_threadCount);
			const auto result = GIProbesBaker::Bake(request, sampler);
			const bool bSamplingFailure = result.m_status == EGIProbesBakeStatus::SamplingFailed &&
				(result.m_diagnostic == "intentional sampler failure 0" ||
					result.m_diagnostic == "intentional sampler failure 3");
			const bool bException = result.m_status == EGIProbesBakeStatus::InvalidResult &&
				(result.m_diagnostic == "GI probe bake worker failed: intentional sampler exception 1" ||
					result.m_diagnostic == "GI probe bake worker failed with an unknown error");
			Require(sampler.HasCompletedAllWorkers() && (bSamplingFailure || bException) && !result.m_data,
				"four competing failing workers must finish and return one matching status/diagnostic pair");
		}
	}

	void TestBakeProgressCallbackThrows()
	{
		GIProbesBakeRequest request;
		request.m_stateName = "Progress Failure";
		request.m_volumeMin = glm::vec3(0.0f);
		request.m_volumeMax = glm::vec3(1.0f);
		request.m_settings.m_raysPerProbe = 8u;
		request.m_settings.m_bounceCount = 1u;
		request.m_settings.m_maxSubdivisionLevel = 0u;
		request.m_settings.m_minProbeSpacing = 1.0f;
		request.m_threadCount = 4u;
		std::atomic<uint32_t> activeCallbacks{ 0u };
		std::atomic<uint32_t> callbackCount{ 0u };
		std::atomic<uint32_t> lastCompletedProbe{ 0u };
		std::atomic<bool> bOverlappingCallbacks{ false };
		std::atomic<bool> bOutOfOrderProgress{ false };
		request.m_progress = [&](const GIProbesBakeProgress& progress)
		{
			if (progress.m_completedProbes == 0u)
			{
				return;
			}
			if (activeCallbacks.fetch_add(1u) != 0u)
			{
				bOverlappingCallbacks.store(true);
			}
			callbackCount.fetch_add(1u);
			if (lastCompletedProbe.exchange(progress.m_completedProbes) + 1u != progress.m_completedProbes)
			{
				bOutOfOrderProgress.store(true);
			}
			std::this_thread::yield();
			activeCallbacks.fetch_sub(1u);
			throw std::runtime_error("intentional progress failure");
		};
		const ConcurrentSeedDrivenBakeRaySampler sampler(request.m_threadCount);
		const auto result = GIProbesBaker::Bake(request, sampler);
		Require(result.m_status == EGIProbesBakeStatus::InvalidResult && !result.m_data &&
			result.m_diagnostic == "GI probe bake worker failed: intentional progress failure" &&
			sampler.GetObservedThreadCount() == request.m_threadCount,
			"a worker progress exception must unwind its lock and finish the parallel bake without publication");
		Require(callbackCount.load() > 0u && callbackCount.load() <= request.m_threadCount &&
			activeCallbacks.load() == 0u && !bOverlappingCallbacks.load() && !bOutOfOrderProgress.load() &&
			lastCompletedProbe.load() == callbackCount.load(),
			"in-flight worker progress must remain serialized and ordered when callbacks throw");
		request.m_progress = {};
		const ConstantBakeRaySampler retry(glm::vec3(1.0f));
		Require(GIProbesBaker::Bake(request, retry).IsSuccess(),
			"a progress failure must not prevent a later successful bake");
	}

	void TestBakeCancellationBetweenPhases()
	{
		GIProbesBakeRequest request;
		request.m_stateName = "Cancellation";
		request.m_volumeMin = glm::vec3(0.0f);
		request.m_volumeMax = glm::vec3(4.0f);
		request.m_settings.m_raysPerProbe = 8u;
		request.m_settings.m_bounceCount = 1u;
		request.m_settings.m_maxSubdivisionLevel = 2u;
		request.m_settings.m_minProbeSpacing = 1.0f;
		Math::AABB geometry;
		geometry.Extend(request.m_volumeMin);
		geometry.Extend(request.m_volumeMax);
		request.m_sceneGeometryBounds.Add(geometry);
		const ConstantBakeRaySampler baselineSampler(glm::vec3(1.0f));
		const auto baseline = GIProbesBaker::Bake(request, baselineSampler);
		Require(baseline.IsSuccess() && baseline.m_data->m_bricks.Num() == 64u &&
			baseline.m_data->m_probes.Num() == 512u,
			"the cancellation fixture must reach multiple layout and canonicalization batches");
		const GIProbesData retained = *baseline.m_data;

		struct CancellationPoint
		{
			const char* m_stage;
			uint32_t m_occurrence;
			bool m_bAfterSampling;
			bool m_bReuseLayout;
		};
		const CancellationPoint points[] =
		{
			{ "Building adaptive probe layout", 2u, false, false },
			{ "Copying reusable probe layout", 2u, false, true },
			{ "Collecting shared probe samples", 2u, true, false },
			{ "Canonicalizing shared probe samples", 2u, true, false },
			{ "Canonicalizing shared probe samples", 2u, true, true },
			{ "Hashing baked probes", 5u, true, false },
			{ "Validating baked probes", 5u, true, false },
			{ "Validating reusable probe layout", 4u, false, true },
			{ "Hashing probe layout", 4u, false, false },
			{ "Finalizing baked probes", 1u, true, false }
		};
		for (const auto& point : points)
		{
			std::atomic<bool> cancel{ false };
			uint32_t occurrences = 0u;
			float previousFraction = 0.0f;
			bool bValidProgress = true;
			GIProbesBakeRequest cancelled = request;
			cancelled.m_cancel = &cancel;
			cancelled.m_layoutSource = point.m_bReuseLayout ? baseline.m_data.GetRawPtr() : nullptr;
			cancelled.m_progress = [&](const GIProbesBakeProgress& progress)
			{
				bValidProgress &= progress.m_fraction >= previousFraction &&
					progress.m_fraction <= 1.0f && progress.m_completedProbes <= progress.m_totalProbes;
				previousFraction = progress.m_fraction;
				if (progress.m_stage == point.m_stage && ++occurrences == point.m_occurrence)
				{
					cancel.store(true, std::memory_order_release);
				}
			};
			const ConstantBakeRaySampler sampler(glm::vec3(1.0f));
			const auto result = GIProbesBaker::Bake(cancelled, sampler);
			Require(occurrences == point.m_occurrence && bValidProgress &&
				result.m_status == EGIProbesBakeStatus::Cancelled && !result.m_data,
				std::string("cancellation must discard the result during ") + point.m_stage);
			Require((sampler.GetIrradianceSampleCount() > 0u) == point.m_bAfterSampling,
				"layout cancellation must stop before tracing, while finalization cancellation must follow it");
			Require(baseline.m_data->m_layoutHash == retained.m_layoutHash &&
				baseline.m_data->m_transportHash == retained.m_transportHash &&
				baseline.m_data->m_lightingHash == retained.m_lightingHash,
				"cancellation must leave the reusable source identity untouched");
			for (size_t i = 0u; i < retained.m_probes.Num(); ++i)
			{
				Require(HasSameProbeBits(baseline.m_data->m_probes[i], retained.m_probes[i]),
					"discarding a partially copied or canonicalized bake must not modify retained source probes");
			}
		}

		const auto retry = GIProbesBaker::Bake(request, baselineSampler);
		Require(retry.IsSuccess() && retry.m_data->m_layoutHash == retained.m_layoutHash &&
			retry.m_data->m_transportHash == retained.m_transportHash &&
			retry.m_data->m_lightingHash == retained.m_lightingHash,
			"retrying after cancellation must preserve deterministic layout, transport and lighting hashes");
		for (size_t i = 0u; i < retained.m_probes.Num(); ++i)
		{
			Require(HasSameProbeBits(retry.m_data->m_probes[i], retained.m_probes[i]),
				"checkpoints must not change successful probe values or their canonical order");
		}
	}

	void TestProbeDataCancellationAndHashCompatibility()
	{
		GIProbesData data = MakeVolume(1.0f, 7u);
		Require(data.m_layoutHash == 337087406027552934ull,
			"the existing v1 cube layout hash must not change when cancellation is added");
		const auto cube = data.m_probes;
		data.m_bricks.Clear();
		data.m_probes.Clear();
		data.m_volumeMax = glm::vec3(8.0f);
		data.m_bakeSettings.m_maxSubdivisionLevel = 3u;
		for (uint32_t index = 0u; index < 512u; ++index)
		{
			GIProbeBrick brick;
			brick.m_min = glm::vec3(index % 8u, index / 8u % 8u, index / 64u);
			brick.m_max = brick.m_min + glm::vec3(1.0f);
			brick.m_subdivisionLevel = 3u;
			brick.m_firstProbeIndex = static_cast<uint32_t>(data.m_probes.Num());
			brick.m_probeCounts = glm::uvec3(2u);
			brick.m_probeCount = 8u;
			data.m_bricks.Add(brick);
			for (const auto& source : cube)
			{
				auto probe = source;
				probe.m_position += brick.m_min;
				data.m_probes.Add(probe);
			}
		}
		data.m_layoutHash = ComputeGIProbesLayoutHash(data);
		const GIProbesData retained = data;
		std::string diagnostic;
		Require(data.Validate(diagnostic), "the multi-batch probe data must be valid: " + diagnostic);
		uint32_t hashChecks = 0u, validationChecks = 0u;
		uint64_t hash = 0u;
		Require(ComputeGIProbesLayoutHash(data, hash, [&]() { ++hashChecks; return true; }) &&
			hash == data.m_layoutHash && hashChecks > 16u,
			"cancellable hashing must preserve the existing value and checkpoint both tables");
		Require(data.Validate(diagnostic, [&]() { ++validationChecks; return true; }) &&
			diagnostic.empty() && validationChecks > hashChecks,
			"cancellable validation must include both payload validation and layout hashing");
		for (uint32_t stop = 1u; stop <= hashChecks; ++stop)
		{
			uint32_t seen = 0u;
			hash = 17u;
			Require(!ComputeGIProbesLayoutHash(data, hash, [&]() { return ++seen < stop; }) &&
				seen == stop && hash == 17u,
				"every hash checkpoint must stop without replacing the caller's complete hash");
		}
		for (uint32_t stop = 1u; stop <= validationChecks; ++stop)
		{
			uint32_t seen = 0u;
			Require(!data.Validate(diagnostic, [&]() { return ++seen < stop; }) && seen == stop &&
				diagnostic == "GI probe validation was cancelled",
				"every validation checkpoint must report cancellation rather than invalid probe data");
		}
		Require(data.Validate(diagnostic) && diagnostic.empty() && ComputeGIProbesLayoutHash(data) == retained.m_layoutHash,
			"validation and hashing must succeed unchanged after cancellation");
		for (size_t index = 0u; index < data.m_probes.Num(); ++index)
			Require(HasSameProbeBits(data.m_probes[index], retained.m_probes[index]),
				"cancelled validation and hashing must not change retained probe values");

		uint64_t transport = 0u;
		Require(ComputeGIProbesTransportHash(data, transport), "the reference transport hash must be computed");
		data.m_layoutHash = 0u;
		Require(ComputeGIProbesTransportHash(data, hash) && hash == transport,
			"transport hashing must preserve its result when the layout hash is absent");
		std::atomic<bool> cancel{ true };
		hash = 17u;
		Require(!ComputeGIProbesTransportHash(data, hash, &cancel) && hash == 17u && data.m_layoutHash == 0u,
			"cancelled transport hashing must not publish the fallback layout or a partial transport hash");
		cancel.store(false, std::memory_order_release);
		Require(ComputeGIProbesTransportHash(data, hash, &cancel) && hash == transport,
			"transport hashing with an absent layout hash must support retry");

		data.m_probes.Last()->m_validity = -1.0f;
		std::string ordinaryDiagnostic;
		Require(!data.Validate(ordinaryDiagnostic) &&
			!data.Validate(diagnostic, []() { return true; }) && ordinaryDiagnostic == diagnostic &&
			diagnostic == "a probe has invalid position, relocation, validity, or flags",
			"validation must still detect a bad last probe and retain its existing diagnostic");
	}

	void TestBakeCancellationDuringSorting()
	{
		GIProbesBakeRequest request;
		request.m_stateName = "Sorting cancellation";
		request.m_volumeMin = glm::vec3(0.0f);
		request.m_volumeMax = glm::vec3(8.0f);
		request.m_settings.m_raysPerProbe = 8u;
		request.m_settings.m_bounceCount = 1u;
		request.m_settings.m_maxSubdivisionLevel = 3u;
		request.m_settings.m_minProbeSpacing = 1.0f;
		Math::AABB geometry;
		geometry.Extend(request.m_volumeMin);
		geometry.Extend(request.m_volumeMax);
		request.m_sceneGeometryBounds.Add(geometry);
		const ConstantBakeRaySampler sampler(glm::vec3(1.0f));
		uint32_t sortingReports = 0u;
		request.m_progress = [&](const GIProbesBakeProgress& progress)
		{
			if (progress.m_stage == "Sorting shared probe samples") ++sortingReports;
		};
		const auto baseline = GIProbesBaker::Bake(request, sampler);
		Require(baseline.IsSuccess() && baseline.m_data->m_probes.Num() == 4096u && sortingReports > 16u,
			"the sorting fixture must cover multiple sorted runs and merge batches");
		const GIProbesData retained = *baseline.m_data;
		for (uint32_t stop : { 3u, sortingReports / 2u, sortingReports - 1u })
		{
			std::atomic<bool> cancel{ false };
			uint32_t seen = 0u;
			auto cancelled = request;
			cancelled.m_cancel = &cancel;
			cancelled.m_layoutSource = baseline.m_data.GetRawPtr();
			cancelled.m_progress = [&](const GIProbesBakeProgress& progress)
			{
				if (progress.m_stage == "Sorting shared probe samples" && ++seen == stop)
					cancel.store(true, std::memory_order_release);
			};
			const auto result = GIProbesBaker::Bake(cancelled, sampler);
			Require(result.m_status == EGIProbesBakeStatus::Cancelled && !result.m_data && seen == stop,
				"cancellation within final sorting must discard the new result immediately");
			for (size_t index = 0u; index < retained.m_probes.Num(); ++index)
				Require(HasSameProbeBits(retained.m_probes[index], baseline.m_data->m_probes[index]),
					"cancelling final sorting must not modify the retained source");
		}
		request.m_progress = {};
		const auto retry = GIProbesBaker::Bake(request, sampler);
		Require(retry.IsSuccess() && retry.m_data->m_layoutHash == retained.m_layoutHash &&
			retry.m_data->m_transportHash == retained.m_transportHash && retry.m_data->m_lightingHash == retained.m_lightingHash,
			"sorting cancellation must leave a deterministic retry possible");
		for (size_t index = 0u; index < retained.m_probes.Num(); ++index)
			Require(HasSameProbeBits(retained.m_probes[index], retry.m_data->m_probes[index]),
				"batched sorting must preserve every probe value and canonical order");
	}

	void TestDeterministicBakeSeedsAndReusedLayoutValidation()
	{
		GIProbesBakeRequest request;
		request.m_stateName = "Deterministic";
		request.m_volumeMin = glm::vec3(0.0f);
		request.m_volumeMax = glm::vec3(1.0f);
		request.m_settings.m_raysPerProbe = 8u;
		request.m_settings.m_bounceCount = 1u;
		request.m_settings.m_randomSeed = 1729u;
		request.m_settings.m_maxSubdivisionLevel = 0u;
		request.m_settings.m_minProbeSpacing = 1.0f;

		const SeedDrivenBakeRaySampler sampler;
		const GIProbesBakeResult first = GIProbesBaker::Bake(
			request,
			sampler);
		const GIProbesBakeResult second = GIProbesBaker::Bake(
			request,
			sampler);
		Require(first.IsSuccess() && second.IsSuccess(),
			"seed-driven test bakes should succeed");
		Require(first.m_data->m_lightingHash == second.m_data->m_lightingHash &&
			first.m_data->m_transportHash == second.m_data->m_transportHash &&
			first.m_data->m_probes[0].m_irradiance ==
				second.m_data->m_probes[0].m_irradiance,
			"the same bake randomSeed must reproduce transport and lighting output");

		GIProbesBakeRequest parallel = request;
		parallel.m_threadCount = 4u;
		const ConcurrentSeedDrivenBakeRaySampler parallelSampler(4u);
		const GIProbesBakeResult parallelResult = GIProbesBaker::Bake(
			parallel,
			parallelSampler);
		Require(parallelResult.IsSuccess(),
			"four-thread seed-driven bake should succeed: " +
				parallelResult.m_diagnostic);
		bool bSameProbeBits = first.m_data->m_probes.Num() ==
			parallelResult.m_data->m_probes.Num();
		for (size_t probeIndex = 0u;
			bSameProbeBits && probeIndex < first.m_data->m_probes.Num();
			++probeIndex)
		{
			bSameProbeBits = HasSameProbeBits(
				first.m_data->m_probes[probeIndex],
				parallelResult.m_data->m_probes[probeIndex]);
		}
		Require(
			parallelSampler.GetObservedThreadCount() == 4u &&
			first.m_data->m_layoutHash == parallelResult.m_data->m_layoutHash &&
			first.m_data->m_transportHash ==
				parallelResult.m_data->m_transportHash &&
			first.m_data->m_lightingHash ==
				parallelResult.m_data->m_lightingHash &&
			bSameProbeBits,
			"configured bake threads must execute concurrently without changing deterministic output");

		GIProbesBakeRequest differentSeed = request;
		differentSeed.m_settings.m_randomSeed += 1u;
		const GIProbesBakeResult different = GIProbesBaker::Bake(
			differentSeed,
			sampler);
		Require(different.IsSuccess() &&
			different.m_data->m_lightingHash != first.m_data->m_lightingHash,
			"a different bake randomSeed must select a different sampling stream");

		GIProbesBakeRequest invalidReuse = request;
		invalidReuse.m_layoutSource = first.m_data.GetRawPtr();
		invalidReuse.m_settings.m_raysPerProbe = 0u;
		const GIProbesBakeResult rejected = GIProbesBaker::Bake(
			invalidReuse,
			sampler);
		Require(rejected.m_status == EGIProbesBakeStatus::InvalidRequest,
			"layout reuse must not bypass ray and bounce count validation");

		invalidReuse.m_settings.m_raysPerProbe =
			GIProbesMaxRaysPerProbe + 1u;
		const GIProbesBakeResult excessive = GIProbesBaker::Bake(
			invalidReuse,
			sampler);
		Require(excessive.m_status == EGIProbesBakeStatus::InvalidRequest,
			"layout reuse must not bypass supported sampling limits");

		invalidReuse.m_settings.m_raysPerProbe = request.m_settings.m_raysPerProbe;
		invalidReuse.m_settings.m_skyIndirectIntensity = -1.0f;
		Require(
			GIProbesBaker::Bake(invalidReuse, sampler).m_status ==
				EGIProbesBakeStatus::InvalidRequest,
			"layout reuse must not bypass sky-intensity validation");

		GIProbesBakeRequest invalidThreads = request;
		invalidThreads.m_threadCount = 0u;
		Require(
			GIProbesBaker::Bake(invalidThreads, sampler).m_status ==
				EGIProbesBakeStatus::InvalidRequest,
			"a zero bake thread count must fail closed");
		invalidThreads.m_threadCount = GIProbesMaxBakeThreadCount + 1u;
		Require(
			GIProbesBaker::Bake(invalidThreads, sampler).m_status ==
				EGIProbesBakeStatus::InvalidRequest,
			"a bake thread count above the supported limit must fail closed");
	}

	void TestRelocationClampingPreservesEffectiveOffset()
	{
		GIProbesBakeRequest request;
		request.m_stateName = "Relocation";
		request.m_volumeMin = glm::vec3(0.0f);
		request.m_volumeMax = glm::vec3(1.0f);
		request.m_settings.m_raysPerProbe = 8u;
		request.m_settings.m_bounceCount = 1u;
		request.m_settings.m_maxSubdivisionLevel = 0u;
		request.m_settings.m_minProbeSpacing = 1.0f;

		const BoundaryRelocationSampler sampler;
		const GIProbesBakeResult result = GIProbesBaker::Bake(
			request,
			sampler);
		Require(result.IsSuccess(),
			"boundary-relocation bake should succeed: " + result.m_diagnostic);

		const GIProbe& clamped = result.m_data->m_probes[0];
		const GIProbe& moved = result.m_data->m_probes[1];
		const uint32_t relocatedFlag = static_cast<uint32_t>(
			EGIProbeFlag::Relocated);
		Require(clamped.m_position.x == 0.0f &&
			clamped.m_relocationOffset == glm::vec3(0.0f) &&
			(clamped.m_flags & relocatedFlag) == 0u,
			"a relocation clipped completely by the volume must record zero effective offset");
		Require(IsNear(moved.m_position.x, 0.75f) &&
			IsNear(moved.m_relocationOffset.x, -0.25f) &&
			(moved.m_flags & relocatedFlag) != 0u,
			"a moved probe must store the post-clamp offset used by debug and transport identity");
	}

	void TestEmbeddedProbeClassificationAndStableTransport()
	{
		GIProbesBakeRequest request;
		request.m_stateName = "Half Space";
		request.m_volumeMin = glm::vec3(-0.1f, 0.0f, 0.0f);
		request.m_volumeMax = glm::vec3(0.9f, 1.0f, 1.0f);
		request.m_settings.m_raysPerProbe = 8u;
		request.m_settings.m_bounceCount = 1u;
		request.m_settings.m_maxSubdivisionLevel = 0u;
		request.m_settings.m_minProbeSpacing = 1.0f;
		request.m_settings.m_maxRayDistance = 10.0f;

		const HalfSpaceBakeRaySampler halfSpaceSampler;
		const GIProbesBakeResult halfSpace = GIProbesBaker::Bake(
			request,
			halfSpaceSampler);
		Require(halfSpace.IsSuccess(),
			"half-space relocation bake should succeed: " +
				halfSpace.m_diagnostic);
		const uint32_t relocatedFlag = static_cast<uint32_t>(
			EGIProbeFlag::Relocated);
		for (uint32_t probeIndex = 0u;
			probeIndex < halfSpace.m_data->m_probes.Num();
			++probeIndex)
		{
			const GIProbe& probe =
				halfSpace.m_data->m_probes[probeIndex];
			Require(probe.m_validity > 0.99f,
				"probes that can be moved outside a back-facing half-space must remain valid");
			if ((probeIndex & 1u) == 0u)
			{
				Require(
					probe.m_position.x > 0.0f &&
					probe.m_relocationOffset.x > 0.1f &&
					(probe.m_flags & relocatedFlag) != 0u,
					"an embedded probe must cross its closest back-facing surface "
					"instead of remaining inside geometry");
			}
		}

		GIProbesBakeRequest embeddedRequest = request;
		embeddedRequest.m_stateName = "Embedded";
		embeddedRequest.m_volumeMin = glm::vec3(0.0f);
		embeddedRequest.m_volumeMax = glm::vec3(1.0f);
		const FullyEmbeddedBakeRaySampler embeddedSampler;
		const GIProbesBakeResult embedded = GIProbesBaker::Bake(
			embeddedRequest,
			embeddedSampler);
		Require(embedded.IsSuccess(),
			"fully embedded classification bake should succeed: " +
				embedded.m_diagnostic);
		for (const GIProbe& probe : embedded.m_data->m_probes)
		{
			float irradianceEnergy = 0.0f;
			for (const glm::vec3& coefficient : probe.m_irradiance)
			{
				irradianceEnergy += glm::length(coefficient);
			}
			Require(
				probe.m_validity == 0.0f &&
				(probe.m_flags & static_cast<uint32_t>(
					EGIProbeFlag::Valid)) == 0u &&
				irradianceEnergy <= 0.000001f,
				"a probe still surrounded by back faces must be invalid and must "
				"not publish a black or bright irradiance sample");
		}

		GIProbesBakeRequest stableRequest = embeddedRequest;
		stableRequest.m_stateName = "Stable Transport";
		const DirectionalDistanceBakeRaySampler directionalSampler;
		const GIProbesBakeResult stable = GIProbesBaker::Bake(
			stableRequest,
			directionalSampler);
		Require(stable.IsSuccess(),
			"directional transport bake should succeed: " +
				stable.m_diagnostic);
		for (size_t probeIndex = 1u;
			probeIndex < stable.m_data->m_probes.Num();
			++probeIndex)
		{
			for (uint32_t directionIndex = 0u;
				directionIndex < GIProbeVisibilityDirectionCount;
				++directionIndex)
			{
				Require(HasSameVectorBits(
						stable.m_data->m_probes[0].m_visibility[directionIndex],
						stable.m_data->m_probes[probeIndex].m_visibility[directionIndex]),
					"visibility transport must use the same fixed directional estimator "
					"at neighbouring probes instead of random per-probe lobes");
				Require(
					IsNear(
						stable.m_data->m_probes[0].m_environmentVisibility[directionIndex],
						0.0f) &&
					HasSameFloatBits(
						stable.m_data->m_probes[0].m_environmentVisibility[directionIndex],
						stable.m_data->m_probes[probeIndex].m_environmentVisibility[directionIndex]),
					"geometry hits must close the corresponding deterministic sky-specular transport lobe");
			}
		}
		const float visibilityMaxDistance =
			CalculateGIProbeVisibilityMaxDistance(
				*stable.m_data,
				stable.m_data->m_bricks[0]);
		for (const GIProbe& probe : stable.m_data->m_probes)
		{
			for (uint32_t directionIndex = 0u;
				directionIndex < GIProbeVisibilityDirectionCount;
				++directionIndex)
			{
				const glm::vec2 moments =
					probe.m_visibility[directionIndex];
				Require(
					moments.x > 0.0f &&
					moments.x < visibilityMaxDistance &&
					moments.y >= moments.x * moments.x &&
					moments.y <= visibilityMaxDistance * visibilityMaxDistance,
					"local blocker transport must store bounded first and second "
						"distance moments for every broad signed-axis lobe");
			}
			Require(
				probe.m_visibility[0u].x > probe.m_visibility[1u].x &&
				probe.m_visibility[4u].x > probe.m_visibility[5u].x,
				"broad lobe moments must preserve the sampler's positive X and Z distance gradients");
			Require(
				(probe.m_flags & GIProbeBlockedDirectionMask) ==
					GIProbeBlockedDirectionMask,
				"a deterministic local hit in every signed-axis lobe must bake "
				"all six blocking-direction bits");
		}
	}

	void TestPathTracerBackfacesAndIgnoredTriangleTraversal()
	{
		Memory::ObjectAllocatorPtr allocator =
			Memory::ObjectAllocatorPtr::Make(
				Memory::EAllocationPolicy::SharedMemory_MultiThreaded);
		TVector<MaterialPtr> materials;
		materials.Add(MakeDiffuseFixtureMaterial(
			allocator,
			glm::vec3(0.8f)));

		const auto makeTriangle = [](float height)
		{
			Math::Triangle triangle{};
			triangle.m_vertices[0] = glm::vec3(-1.0f, height, -1.0f);
			triangle.m_vertices[1] = glm::vec3(0.0f, height, 1.0f);
			triangle.m_vertices[2] = glm::vec3(1.0f, height, -1.0f);
			triangle.m_centroid =
				(triangle.m_vertices[0] + triangle.m_vertices[1] +
					triangle.m_vertices[2]) / 3.0f;
			for (uint32_t vertexIndex = 0u; vertexIndex < 3u; ++vertexIndex)
			{
				triangle.m_normals[vertexIndex] = glm::vec3(0.0f, 1.0f, 0.0f);
				triangle.m_tangent[vertexIndex] = glm::vec3(1.0f, 0.0f, 0.0f);
				triangle.m_bitangent[vertexIndex] = glm::vec3(0.0f, 0.0f, -1.0f);
				triangle.m_colors[vertexIndex] = glm::vec4(1.0f);
			}
			return triangle;
		};

		auto triangles = TSharedPtr<TVector<Math::Triangle>>::Make();
		triangles->Add(makeTriangle(1.0f));
		triangles->Add(makeTriangle(0.0f));
		auto blas = TSharedPtr<Raytracing::BVH>::Make(2u);
		GlobalIlluminationLandscapeTestScene::BuildBakeBlas(
			*blas,
			*triangles);
		Math::AABB bounds;
		for (const Math::Triangle& triangle : *triangles)
		{
			for (const glm::vec3& vertex : triangle.m_vertices)
			{
				bounds.Extend(vertex);
			}
		}

		Raytracing::PathTracer::TLASInstance instance;
		instance.m_triangles = triangles;
		instance.m_blas = blas;
		instance.m_worldBounds = bounds;
		instance.m_worldMatrix = glm::mat4(1.0f);
		instance.m_inverseWorldMatrix = glm::mat4(1.0f);
		instance.m_materialBaseOffset = 0;
		TVector<Raytracing::PathTracer::TLASInstance> instances;
		instances.Add(std::move(instance));

		InspectablePathTracer pathTracer;
		Require(pathTracer.InitializeScene(
				instances,
				materials,
				{},
				false),
			"the backface traversal fixture must initialize");
		Raytracing::PathTracer::PreparedRaySample front;
		Raytracing::PathTracer::PreparedRaySample back;
		Require(
			pathTracer.SamplePreparedSceneVisibility(
				glm::vec3(0.0f, 2.0f, 0.0f),
				glm::vec3(0.0f, -1.0f, 0.0f),
				4.0f,
				front) &&
			front.m_bHit &&
			!front.m_bBackFace &&
			pathTracer.SamplePreparedSceneVisibility(
				glm::vec3(0.0f, -1.0f, 0.0f),
				glm::vec3(0.0f, 1.0f, 0.0f),
				4.0f,
				back) &&
			back.m_bHit &&
			back.m_bBackFace,
			"visibility rays must distinguish front-facing geometry from probes "
			"tracing outward through back faces");

		uint32_t triangleIndex = (std::numeric_limits<uint32_t>::max)();
		float distance = 0.0f;
		Require(
			pathTracer.IntersectIgnoring(
				Math::Ray(
					glm::vec3(0.0f, 2.0f, 0.0f),
					glm::vec3(0.0f, -1.0f, 0.0f)),
				0u,
				0u,
				triangleIndex,
				distance) &&
			triangleIndex == 1u &&
			IsNear(distance, 2.0f),
			"ignoring the source triangle must continue through the same BLAS "
			"instead of making its entire mesh transparent");
	}

	void TestThicknessMaterialConversionAndSampling()
	{
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		auto material = fixture.m_materials[0];
		MaterialSamplingPathTracer tracer;
		const auto sampleThickness = [&]
		{
			// GI publishes captured values; pixel-only edits do not change the live material's revision.
			const auto materials = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
			Require(tracer.InitializeSceneSnapshot(fixture.m_instances, materials, {}, false),
				"thickness fixture must run production material conversion");
			return tracer.SamplePreparedMaterial(0).m_thicknessFactor;
		};
		Require(IsNear(sampleThickness(), 0) && !tracer.PreparedMaterial(0).HasThicknessTexture(),
			"a material without thickness must sample zero and have no texture slot");
		material->SetUniform("material.thicknessFactor"_h, 2.0f);
		Require(IsNear(sampleThickness(), 2) && !tracer.PreparedMaterial(0).HasThicknessTexture(),
			"without a texture, production sampling must preserve the authored thickness factor");

		auto texture = TObjectPtr<CpuTextureFixture>::Make(fixture.m_allocator, FileId::Invalid);
		material->SetSampler("thicknessSampler"_h, texture);
		for (const auto pixel : { glm::u8vec4(64, 102, 192, 255),
			glm::u8vec4(230, 102, 192, 255), glm::u8vec4(230, 102, 9, 255) })
		{
			texture->SetPixel(pixel);
			Require(IsNear(sampleThickness(), 0.8f) && tracer.PreparedMaterial(0).HasThicknessTexture(),
				"converted thickness must use linear green; independent red/blue edits must not affect it");
		}
		texture->SetPixel(glm::u8vec4(230, 204, 9, 255));
		Require(IsNear(sampleThickness(), 1.6f),
			"a green-channel edit must update production thickness sampling");
		material->SetUniform("material.thicknessFactor"_h, 0.5f);
		Require(IsNear(sampleThickness(), 0.4f), "thickness factor edits must scale the converted texture sample");
		material->SetUniform("material.thicknessFactor"_h, 0.0f);
		Require(IsNear(sampleThickness(), 0), "a bound texture must not override zero authored thickness");
	}

	void TestGiMaterialSnapshotsOutliveOwnerEdits()
	{
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		GlobalIlluminationMobilityTestWorld world;
		GlobalIlluminationECS runtime;
		runtime.Initialize(&world);
		auto object = world.Instantiate("Captured GI material");
		object->SetMobilityType(EMobilityType::Static);
		auto renderer = object->AddComponent<MeshRendererComponent>();
		renderer->SetModel(TObjectPtr<CapturedGiTestModel>::Make(world.GetAllocator(), fixture));
		auto material = TObjectPtr<CapturedGiTestMaterial>::Make(fixture.m_allocator);
		auto texture = TObjectPtr<CpuTextureFixture>::Make(fixture.m_allocator, FileId::Invalid);
		texture->SetPixel(glm::u8vec4(255u, 0u, 0u, 255u));
		material->SetSampler("baseColorSampler"_h, texture);
		material->SetUniform("material.baseColorFactor"_h, glm::vec4(0.1f));
		material->SetUniform("material.albedo"_h, glm::vec4(0.8f, 0.6f, 0.4f, 1.0f));
		material->SetUniform("material.emissiveFactor"_h, glm::vec4(0.1f));
		material->SetUniform("material.emissive"_h, glm::vec4(0.2f));
		material->SetUniform("material.emission"_h, glm::vec4(1.0f, 2.0f, 3.0f, 1.0f));
		material->SetUniform("material.roughnessFactor"_h, 0.9f);
		material->SetUniform("material.roughness"_h, 0.3f);
		material->SetUniform("material.metallicFactor"_h, 0.9f);
		material->SetUniform("material.metallic"_h, 0.2f);
		material->SetUniform("material.clearcoatFactor"_h, 0.25f);
		material->SetUniform("material.clearcoatRoughnessFactor"_h, 0.45f);
		material->SetUniform("material.sheenColorFactor"_h, glm::vec4(0.2f, 0.3f, 0.4f, 1.0f));
		material->SetUniform("material.sheenRoughnessFactor"_h, 0.6f);
		material->SetUniform("material.transmissionFactor"_h, 0.4f);
		material->SetUniform("material.thicknessFactor"_h, 0.7f);
		material->SetUniform("material.indexOfRefraction"_h, 1.33f);
		material->SetUniform("material.layerUvScale"_h, glm::vec4(2.0f, 3.0f, 4.0f, 5.0f));
		material->SetRenderState(RHI::RenderState(true, false, 0.0f, false,
			RHI::ECullMode::None, RHI::EBlendMode::AlphaBlending));
		renderer->GetMaterials().Add(material);

		const auto request = GlobalIlluminationECSTestAccess::CaptureRequest(runtime);
		GIProbesSceneSnapshot first;
		GIProbesSceneMaterialWatch watch;
		std::string diagnostic;
		Require(CaptureGIProbesScene(&world, request, first, diagnostic, {}, &watch), diagnostic);
		Require(first.m_materials.Num() == 4u && first.m_materials[0] == first.m_materials[3] &&
			watch.m_materials.Num() == 1u && watch.HasUnchangedMaterials(),
			"capture must retain one material value and owner watch for repeated scene slots");

		std::mutex gateMutex;
		std::condition_variable gate;
		bool entered = false;
		bool resume = false;
		bool prepared = false;
		GIProbesPreparedScene preparedFirst;
		std::string preparationDiagnostic;
		std::jthread preparationThread([&]()
			{
				prepared = PrepareGIProbesScene(first, request.m_settings, nullptr,
					preparedFirst, preparationDiagnostic,
					[&](const Raytracing::PathTracer::ScenePreparationProgress& progress)
					{
						if (progress.m_stage != Raytracing::PathTracer::EScenePreparationStage::Materials ||
							progress.m_completed != 0u)
						{
							return true;
						}
						std::unique_lock lock(gateMutex);
						entered = true;
						gate.notify_all();
						return gate.wait_for(lock, std::chrono::seconds(5), [&]() { return resume; });
					});
			});
		{
			std::unique_lock lock(gateMutex);
			Require(gate.wait_for(lock, std::chrono::seconds(5), [&]() { return entered; }),
				"the actual GI preparation must reach material conversion within the bounded wait");
		}

		texture->SetPixel(glm::u8vec4(0u, 0u, 255u, 255u));
		material->SetUniform("material.albedo"_h, glm::vec4(0.2f, 0.4f, 0.9f, 1.0f));
		material->SetUniform("material.emission"_h, glm::vec4(4.0f, 5.0f, 6.0f, 1.0f));
		material->SetUniform("material.roughness"_h, 0.8f);
		material->SetUniform("material.metallic"_h, 0.7f);
		material->SetUniform("material.clearcoatFactor"_h, 0.75f);
		material->SetUniform("material.transmissionFactor"_h, 0.8f);
		material->SetUniform("material.indexOfRefraction"_h, 1.8f);
		material->SetRenderState(RHI::RenderState(true, true, 0.0f, false,
			RHI::ECullMode::Back, RHI::EBlendMode::None));
		GIProbesSceneSnapshot second;
		Require(CaptureGIProbesScene(&world, request, second, diagnostic), diagnostic);
		GIProbesSceneRevision observed;
		Require(!watch.HasUnchangedMaterials() &&
			ObserveGIProbesSceneRevision(&world, request, observed, diagnostic) &&
			observed == first.m_observedRevision && first.m_lightingHash != second.m_lightingHash,
			"owner revision checks must detect edits before mesh publication advances its scene revision");
		{
			std::lock_guard lock(gateMutex);
			resume = true;
		}
		gate.notify_all();
		preparationThread.join();
		Require(prepared && preparedFirst.m_sampler, preparationDiagnostic);
		const auto stats = preparedFirst.m_sampler->GetLastScenePreparationStats();
		Require(stats.m_uniqueMaterialCount == 1u && stats.m_reusedMaterialCount == 3u &&
			stats.m_uniqueTextureCount == 1u && stats.m_decodedTextureCount == 0u,
			"background preparation must reuse captured material and resident pixel values");

		GlobalIlluminationECSTestAccess::StageCompletedScene(runtime, std::move(preparedFirst), std::move(watch));
		Require(GlobalIlluminationECSTestAccess::ConsumeAndRequestsRebuild(runtime) &&
			runtime.GetDiagnostic().find("changed during scene preparation") != std::string::npos,
			"runtime consume must reject same-frame material edits even with an unchanged published scene revision");
		runtime.EndPlay();
		world.Clear();
		material.DestroyObject(fixture.m_allocator);
		texture.DestroyObject(fixture.m_allocator);

		MaterialSamplingPathTracer tracer;
		Require(tracer.InitializeSceneSnapshot(first.m_instances, first.m_materials, {}, false),
			"captured A must remain usable after its world, materials and textures are destroyed");
		const auto a = tracer.SamplePreparedMaterial(0u);
		const auto& parametersA = tracer.PreparedMaterial(0u);
		Require(IsNear(a.m_baseColor.r, 0.8f) && IsNear(a.m_baseColor.g, 0.0f) && IsNear(a.m_baseColor.b, 0.0f) &&
			a.m_emissive == glm::vec3(1.0f, 2.0f, 3.0f) && IsNear(a.m_orm.y, 0.3f) && IsNear(a.m_orm.z, 0.2f) &&
			IsNear(a.m_clearcoatFactor, 0.25f) && IsNear(a.m_clearcoatRoughness, 0.45f) &&
			a.m_sheenColor == glm::vec3(0.2f, 0.3f, 0.4f) && IsNear(a.m_sheenRoughness, 0.6f) &&
			IsNear(a.m_transmission, 0.4f) && IsNear(a.m_ior, 1.33f) && IsNear(a.m_thicknessFactor, 0.7f) &&
			!a.m_bIsOpaque && parametersA.m_faceCullMode == Raytracing::FaceCullMode::None &&
			parametersA.m_layerUvScale == glm::vec4(2.0f, 3.0f, 4.0f, 5.0f),
			"the retained snapshot must contain all of A, including aliases, texture pixels, PBR values and render state");
		Require(tracer.InitializeSceneSnapshot(second.m_instances, second.m_materials, {}, false),
			"a newly captured revision must rebuild the prepared material cache");
		const auto b = tracer.SamplePreparedMaterial(0u);
		Require(IsNear(b.m_baseColor.r, 0.0f) && IsNear(b.m_baseColor.b, 0.9f) &&
			b.m_emissive == glm::vec3(4.0f, 5.0f, 6.0f) && IsNear(b.m_orm.y, 0.8f) &&
			IsNear(b.m_orm.z, 0.7f) && IsNear(b.m_clearcoatFactor, 0.75f) &&
			IsNear(b.m_transmission, 0.8f) && IsNear(b.m_ior, 1.8f) && b.m_bIsOpaque &&
			tracer.PreparedMaterial(0u).m_faceCullMode == Raytracing::FaceCullMode::Back,
			"captured B must contain its complete later state, not a mixture with A");

		GIProbesPreparedScene offline;
		Require(PrepareGIProbesScene(first, request.m_settings, nullptr, offline, diagnostic), diagnostic);
		std::atomic<bool> cancel{ true };
		Require(!PrepareGIProbesScene(first, request.m_settings, &cancel, offline, diagnostic) && !offline.m_sampler,
			"retained offline snapshots stay valid, while cancellation still discards preparation");
	}

	void TestCapturedTextureDecodeUsesSourceRevisions()
	{
		Tests::TempDirectory source("gi-texture");
		const auto imagePath = source.Path(Workspace::PathFromUtf8(
			reinterpret_cast<const char*>(u8"pixel \u042f \u00e9 \u8239 \U0001f6a2.tga")));
		const auto writeImage = [&](const glm::u8vec3& color)
			{
				std::array<uint8_t, 21> bytes{};
				bytes[2] = 2u;
				bytes[12] = bytes[14] = 1u;
				bytes[16] = 24u;
				bytes[18] = color.b;
				bytes[19] = color.g;
				bytes[20] = color.r;
				std::ofstream output(imagePath, std::ios::binary);
				output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
				output.close();
				Require(static_cast<bool>(output), "the temporary texture source must be written");
			};
		writeImage(glm::u8vec3(255u, 0u, 0u));
		TextureAssetInfo info;
		auto metadata = info.Serialize();
		metadata["fileId"] = FileId::CreateNewFileId();
		metadata["filename"] = Workspace::PathToUtf8(imagePath);
		metadata["bShouldGenerateMips"] = false;
		info.Deserialize(metadata);
		TextureImporter::CpuDecodeRequest first;
		Require(TextureImporter::CaptureCpuDecodeRequest(info, first),
			"CPU decoding must capture its source identity and import options without an App");
		metadata["filename"] = source.Path("not-the-captured-source.tga").string();
		info.Deserialize(metadata);
		TextureImporter::ByteCode pixels;
		int32_t width = 0;
		int32_t height = 0;
		uint32_t mipLevels = 0u;
		Require(TextureImporter::DecodeTextureCpu(first, pixels, width, height, mipLevels) &&
			width == 1 && height == 1 && mipLevels == 1u && pixels.Num() == 4u && pixels[0] == 255u && pixels[2] == 0u,
			"background decoding must use captured options/path rather than rereading changed AssetInfo");
		const auto firstTime = std::filesystem::last_write_time(imagePath);
		writeImage(glm::u8vec3(0u, 0u, 255u));
		std::filesystem::last_write_time(imagePath, firstTime + std::chrono::seconds(2));
		Require(!TextureImporter::DecodeTextureCpu(first, pixels, width, height, mipLevels) &&
			pixels.IsEmpty() && width == 0 && height == 0,
			"a captured source must reject replacement pixels instead of mixing revisions");
		metadata["filename"] = Workspace::PathToUtf8(imagePath);
		info.Deserialize(metadata);
		TextureImporter::CpuDecodeRequest second;
		Require(TextureImporter::CaptureCpuDecodeRequest(info, second) &&
			TextureImporter::DecodeTextureCpu(second, pixels, width, height, mipLevels) && pixels[2] == 255u,
			"a fresh capture must decode the edited source");

		const auto gltfPath = source.Path(Workspace::PathFromUtf8(
			reinterpret_cast<const char*>(u8"source \u042f \u00e9 \u8239 \U0001f6a2.gltf")));
		{
			std::ofstream output(gltfPath);
			output << R"({"asset":{"version":"2.0"},"images":[{"uri":"pixel%20%D0%AF%20%C3%A9%20%E8%88%B9%20%F0%9F%9A%A2.tga"}],"textures":[{"source":0}]})";
			output.close();
			Require(static_cast<bool>(output), "the glTF texture source must be written");
		}
		metadata["filename"] = Workspace::PathToUtf8(gltfPath);
		metadata["glbTextureIndex"] = 0;
		info.Deserialize(metadata);
		TextureImporter::CpuDecodeRequest embedded;
		Require(TextureImporter::CaptureCpuDecodeRequest(info, embedded) &&
			TextureImporter::DecodeTextureCpu(embedded, pixels, width, height, mipLevels) && pixels[2] == 255u,
			"captured ASCII glTF extraction must retain its texture index and external image revision");
		const auto documentTime = std::filesystem::last_write_time(gltfPath);
		writeImage(glm::u8vec3(0u, 255u, 0u));
		std::filesystem::last_write_time(imagePath, firstTime + std::chrono::seconds(4));
		Require(std::filesystem::last_write_time(gltfPath) == documentTime &&
			!TextureImporter::DecodeTextureCpu(embedded, pixels, width, height, mipLevels) && pixels.IsEmpty(),
			"changing an external image must invalidate captured decoding even when the glTF document is unchanged");
		Require(TextureImporter::CaptureCpuDecodeRequest(info, embedded) &&
			TextureImporter::DecodeTextureCpu(embedded, pixels, width, height, mipLevels) && pixels[1] == 255u,
			"recapturing the external image dependency must permit a coherent new decode");
		std::filesystem::remove(imagePath);
		Require(!TextureImporter::DecodeTextureCpu(embedded, pixels, width, height, mipLevels),
			"removing a captured dependency must fail without publishing old pixel storage");
	}

	void TestMaterialSnapshotTextureOnlyEdits()
	{
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		auto texture = TObjectPtr<CpuTextureFixture>::Make(fixture.m_allocator, FileId::Invalid);
		texture->SetPixel(glm::u8vec4(255u, 0u, 0u, 255u));
		fixture.m_materials[0]->SetUniform("material.baseColorFactor"_h, glm::vec4(1.0f));
		fixture.m_materials[0]->SetSampler("baseColorSampler"_h, texture);
		const auto first = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		texture->SetPixel(glm::u8vec4(0u, 0u, 255u, 255u));
		const auto second = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		Require(first[0]->m_contentRevision == second[0]->m_contentRevision,
			"this fixture must change only texture pixels, not the material revision");

		MaterialSamplingPathTracer tracer;
		Require(tracer.InitializeSceneSnapshot(fixture.m_instances, first, {}, false) &&
			tracer.SamplePreparedMaterial(0u).m_baseColor == glm::vec4(1.0f, 0.0f, 0.0f, 1.0f),
			"snapshot A must keep its captured red pixels after the texture changes");
		Require(tracer.InitializeSceneSnapshot(fixture.m_instances, second, {}, false) &&
			tracer.SamplePreparedMaterial(0u).m_baseColor == glm::vec4(0.0f, 0.0f, 1.0f, 1.0f),
			"fresh snapshot B must not reuse A through an unchanged material revision cache key");
		Require(tracer.InitializeSceneSnapshot(fixture.m_instances, first, {}, false) &&
			tracer.SamplePreparedMaterial(0u).m_baseColor == glm::vec4(1.0f, 0.0f, 0.0f, 1.0f),
			"explicitly preparing retained A again must restore its own texture values");
		Require(tracer.InitializeScene(fixture.m_instances, fixture.m_materials, {}, false) &&
			tracer.GetLastScenePreparationStats().m_uniqueMaterialCount == fixture.m_materials.Num() &&
			tracer.SamplePreparedMaterial(0u).m_baseColor == glm::vec4(0.0f, 0.0f, 1.0f, 1.0f),
			"returning to the live entry must not reuse an earlier snapshot's prepared values");
		Require(tracer.InitializeScene(fixture.m_instances, fixture.m_materials, {}, false) &&
			tracer.GetLastScenePreparationStats().m_uniqueMaterialCount == 0u,
			"the live entry must resume its existing revision cache after leaving snapshot preparation");
	}

	void TestLivePathTracerMaterialCacheIsPreserved()
	{
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		MaterialSamplingPathTracer tracer;
		Require(tracer.InitializeScene(fixture.m_instances, fixture.m_materials, {}, false),
			"the existing live material entry must prepare its first scene");
		Require(tracer.InitializeScene(fixture.m_instances, fixture.m_materials, {}, false) &&
			tracer.GetLastScenePreparationStats().m_uniqueMaterialCount == 0u,
			"an unchanged live material signature must keep its existing preparation cache hit");
		fixture.m_materials[0]->SetUniform("material.roughness"_h, 0.35f);
		Require(tracer.InitializeScene(fixture.m_instances, fixture.m_materials, {}, false) &&
			tracer.GetLastScenePreparationStats().m_uniqueMaterialCount == fixture.m_materials.Num() &&
			IsNear(tracer.SamplePreparedMaterial(0u).m_orm.y, 0.35f),
			"a live content revision must still rebuild and honor the roughness alias");

		Raytracing::GIProbesPathTracer probeTracer;
		GIProbesBakeSettings settings;
		Require(probeTracer.Initialize(fixture.m_instances, fixture.m_materials, {}, settings) &&
			probeTracer.Initialize(fixture.m_instances, fixture.m_materials, {}, settings) &&
			probeTracer.GetLastScenePreparationStats().m_uniqueMaterialCount == 0u,
			"the existing live GI probe entry must also preserve its material cache hit");
	}

	void TestPathTracerPreparationDeduplicationAndProgress()
	{
		EveningLandscapeRaytracingFixture fixture =
			MakeEveningLandscapeRaytracingFixture();
		fixture.m_instances[0].m_blas.Clear();
		fixture.m_instances.Add(fixture.m_instances[0]);
		auto cpuTextureFixture = TObjectPtr<CpuTextureFixture>::Make(
			fixture.m_allocator,
			FileId::Invalid);
		cpuTextureFixture->SetPixel(glm::u8vec4(64u, 128u, 192u, 255u));
		const TexturePtr sharedTexture = cpuTextureFixture;
		fixture.m_materials[0]->SetSampler(
			"baseColorSampler"_h,
			sharedTexture);
		fixture.m_materials[1]->SetSampler(
			"baseColorSampler"_h,
			sharedTexture);

		TVector<MaterialPtr> duplicatedMaterials;
		for (const MaterialPtr& material : fixture.m_materials)
		{
			duplicatedMaterials.Add(material);
			duplicatedMaterials.Add(material);
		}

		bool bSawGeometryStart = false;
		bool bSawGeometryComplete = false;
		bool bSawMaterialsStart = false;
		bool bSawMaterialsComplete = false;
		GIProbesBakeSettings settings;
		Raytracing::GIProbesPathTracer pathTracer;
		Require(
			pathTracer.Initialize(
				fixture.m_instances,
				duplicatedMaterials,
				fixture.m_lights,
				settings,
				glm::vec3(0.0f),
				[&](
					const Raytracing::PathTracer::ScenePreparationProgress&
						progress)
				{
					if (progress.m_stage == Raytracing::PathTracer::
						EScenePreparationStage::Geometry)
					{
						bSawGeometryStart |= progress.m_completed == 0u;
						bSawGeometryComplete |=
							progress.m_completed == fixture.m_instances.Num() &&
							progress.m_total == fixture.m_instances.Num();
					}
					else
					{
						bSawMaterialsStart |= progress.m_completed == 0u;
						bSawMaterialsComplete |=
							progress.m_completed == duplicatedMaterials.Num() &&
							progress.m_total == duplicatedMaterials.Num();
					}
					return true;
				}),
			"path-tracer preparation must accept immutable geometry without prebuilt BLAS instances");
		Require(
			bSawGeometryStart && bSawGeometryComplete &&
			bSawMaterialsStart && bSawMaterialsComplete,
			"path-tracer preparation must report live geometry and material progress");

		const auto& stats = pathTracer.GetLastScenePreparationStats();
		Require(
			stats.m_instanceCount == 2u &&
			stats.m_geometryInstanceCount == 2u &&
			stats.m_builtBlasCount == 1u &&
			stats.m_reusedBlasCount == 1u,
			"identical vegetation geometry snapshots must build one shared CPU BLAS");
		Require(
			stats.m_materialSlotCount == duplicatedMaterials.Num() &&
			stats.m_uniqueMaterialCount == fixture.m_materials.Num() &&
			stats.m_reusedMaterialCount == fixture.m_materials.Num(),
			"repeated material slots must reuse one prepared material per loaded object");
		Require(
			stats.m_textureReferenceCount == 2u &&
			stats.m_uniqueTextureCount == 1u &&
			stats.m_decodedTextureCount == 0u,
			"distinct materials sharing one resident texture must snapshot its CPU pixels once");

		bool bCancellationRequested = false;
		Raytracing::GIProbesPathTracer cancelledPathTracer;
		Require(
			!cancelledPathTracer.Initialize(
				fixture.m_instances,
				duplicatedMaterials,
				fixture.m_lights,
				settings,
				glm::vec3(0.0f),
				[&](const Raytracing::PathTracer::ScenePreparationProgress&)
				{
					bCancellationRequested = true;
					return false;
				}) &&
			bCancellationRequested,
			"path-tracer preparation must stop when its progress callback requests cancellation");
	}

	void TestBvhCancellationAndRetry()
	{
		for (bool overlapping : { false, true })
		{
			TVector<Math::Triangle> triangles;
			for (uint32_t index = 0u; index < 4099u; ++index)
			{
				const glm::vec3 center = overlapping ? glm::vec3(0.0f) :
					glm::vec3(float(index % 64u) * 8.0f, 0.0f, float(index / 64u) * 8.0f);
				const float scale = overlapping ? 0.5f + float(index % 17u) * 0.0625f : 1.0f;
				Math::Triangle triangle{};
				triangle.m_vertices[0] = center + scale * glm::vec3(-1.0f, 0.0f, -1.0f);
				triangle.m_vertices[1] = center + scale * glm::vec3(0.0f, 0.0f, 2.0f);
				triangle.m_vertices[2] = center + scale * glm::vec3(1.0f, 0.0f, -1.0f);
				triangle.m_centroid = center;
				triangles.Add(triangle);
			}
			Raytracing::BVH baseline(static_cast<uint32_t>(triangles.Num()));
			uint32_t checkpoints = 0u;
			Require(baseline.BuildBVH(triangles, [&]() { ++checkpoints; return true; }) && checkpoints > 32u,
				"both subdivided geometry and one large leaf must offer bounded build checkpoints");
			for (uint32_t stop : { 2u, checkpoints / 3u, checkpoints * 2u / 3u, checkpoints - 1u, checkpoints })
			{
				Raytracing::BVH interrupted(static_cast<uint32_t>(triangles.Num()));
				uint32_t seen = 0u;
				Require(!interrupted.BuildBVH(triangles, [&]() { return ++seen < stop; }) && seen == stop,
					"BVH building must return as soon as cancellation is accepted, including late copy/sort work");
				Require(interrupted.BuildBVH(triangles, []() { return true; }),
					"the same BVH must support rebuilding after an early or late cancellation");
				for (uint32_t index = 0u; index < triangles.Num(); index += 97u)
				{
					const Math::Ray ray(triangles[index].m_centroid + glm::vec3(0.0f, 4.0f, 0.0f),
						glm::vec3(0.0f, -1.0f, 0.0f));
					Math::RaycastHit expected{}, actual{};
					Require(baseline.IntersectBVH(ray, expected, 0u) && interrupted.IntersectBVH(ray, actual, 0u) &&
						actual.m_triangleIndex == expected.m_triangleIndex && actual.m_rayLenght == expected.m_rayLenght &&
						IsNear(actual.m_rayLenght, 4.0f) && (overlapping || actual.m_triangleIndex == index),
						"retries must preserve spatial hits, triangle identities and equal-distance ordering");
				}
			}
		}
	}

	void TestPathTracerCancellationInsideBlasBuild()
	{
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		const auto materials = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		GIProbesBakeSettings settings;
		Raytracing::GIProbesPathTracer previous;
		Require(previous.InitializeSnapshot(fixture.m_instances, materials, fixture.m_lights, settings),
			"the retained generation must prepare before cancellation");
		GIProbeBakeRaySample before;
		std::string diagnostic;
		Require(previous.Sample(glm::vec3(0.0f, 2.0f, 0.0f), glm::vec3(0.0f, -1.0f, 0.0f),
			10.0f, 1u, before, diagnostic), "the retained generation must remain traceable");

		auto triangles = TSharedPtr<TVector<Math::Triangle>>::Make();
		Math::AABB bounds;
		for (uint32_t index = 0u; index < 16384u; ++index)
		{
			Math::Triangle triangle = (*fixture.m_triangles)[0];
			const glm::vec3 offset(float(index % 128u) * 32.0f, 0.0f, float(index / 128u) * 32.0f);
			for (auto& vertex : triangle.m_vertices)
			{
				vertex += offset;
				bounds.Extend(vertex);
			}
			triangle.m_centroid += offset;
			triangles->Add(triangle);
		}
		fixture.m_instances[0].m_triangles = triangles;
		fixture.m_instances[0].m_blas.Clear();
		fixture.m_instances[0].m_worldBounds = bounds;
		Raytracing::GIProbesPathTracer tracer;
		uint32_t buildReports = 0u;
		Require(!tracer.InitializeSnapshot(fixture.m_instances, materials, fixture.m_lights, settings,
			glm::vec3(0.0f), [&](const Raytracing::PathTracer::ScenePreparationProgress& progress)
			{
				return progress.m_stage != Raytracing::PathTracer::EScenePreparationStage::Geometry ||
					progress.m_completed != 0u || ++buildReports < 64u;
			}) && buildReports == 64u && tracer.GetLastScenePreparationStats().m_builtBlasCount == 0u,
			"cancellation must interrupt one large BLAS before it completes, not wait for the next instance");
		Require(!fixture.m_instances[0].m_blas && tracer.GetLastScenePreparationStats().m_uniqueMaterialCount == 0u,
			"cancelled BLAS preparation must not publish into the captured geometry or continue to materials");
		GIProbeBakeRaySample after;
		Require(!tracer.Sample(glm::vec3(0.0f, 2.0f, 0.0f), glm::vec3(0.0f, -1.0f, 0.0f),
			10.0f, 1u, after, diagnostic), "the cancelled generation must not expose a partial BLAS");
		Require(previous.Sample(glm::vec3(0.0f, 2.0f, 0.0f), glm::vec3(0.0f, -1.0f, 0.0f),
			10.0f, 1u, after, diagnostic) && before.m_radiance == after.m_radiance,
			"cancelling a new BLAS must leave the retained generation unchanged");
		Require(tracer.InitializeSnapshot(fixture.m_instances, materials, fixture.m_lights, settings) &&
			tracer.GetLastScenePreparationStats().m_builtBlasCount == 1u &&
			tracer.Sample(glm::vec3(0.0f, 2.0f, 0.0f), glm::vec3(0.0f, -1.0f, 0.0f),
				10.0f, 1u, after, diagnostic), "a cancelled generation must support a complete retry");
	}

	void TestGiCancellationDuringInstancePreparation()
	{
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		auto triangles = TSharedPtr<TVector<Math::Triangle>>::Make();
		triangles->Add((*fixture.m_triangles)[0]);
		auto blas = TSharedPtr<Raytracing::BVH>::Make(1u);
		blas->BuildBVH(*triangles);
		fixture.m_instances[0].m_triangles = triangles;
		fixture.m_instances[0].m_blas = blas;
		const auto materials = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		TVector<Raytracing::PathTracer::TLASInstance> instances;
		for (uint32_t index = 0u; index < 4096u; ++index) instances.Add(fixture.m_instances[0]);
		GIProbesBakeSettings settings;
		settings.m_bIncludeSky = settings.m_bIncludeDirectLighting = false;
		Raytracing::GIProbesPathTracer retained;
		Require(retained.InitializeSnapshot(fixture.m_instances, materials, {}, settings), "prepare retained instance reader");
		const auto& vertices = (*triangles)[0].m_vertices;
		const glm::vec3 origin = (vertices[0] + vertices[1] + vertices[2]) / 3.0f + glm::vec3(0, 20, 0);
		std::string diagnostic;
		const auto sample = [&](const Raytracing::GIProbesPathTracer& tracer)
		{
			GIProbeBakeRaySample result;
			Require(tracer.Sample(origin, { 0, -1, 0 }, 100.0f, 41u, result, diagnostic) && result.m_bHit,
				"prepared instance reader must hit the shared triangle");
			return result;
		};
		const auto original = sample(retained);
		for (bool duringCopy : { false, true })
		{
			Raytracing::GIProbesPathTracer pending;
			uint32_t copyReports = 0u;
			bool cancelled = false;
			Require(!pending.InitializeSnapshot(instances, materials, {}, settings, glm::vec3(0.0f),
				[&](const Raytracing::PathTracer::ScenePreparationProgress& progress)
				{
					const auto count = pending.GetLastScenePreparationStats().m_instanceCount;
					if (progress.m_stage != Raytracing::PathTracer::EScenePreparationStage::Geometry) return true;
					cancelled = duringCopy ? count == instances.Num() && progress.m_completed == 0u && ++copyReports == 2u :
						count > 0u && count < instances.Num();
					return !cancelled;
				}) && cancelled,
				duringCopy ? "cancellation must interrupt direct instance copying before BLAS/material preparation" :
				"cancellation must interrupt the initial instance count, not wait for the complete table");
			const auto& stats = pending.GetLastScenePreparationStats();
			Require(stats.m_builtBlasCount == 0u && stats.m_reusedBlasCount == 0u && stats.m_uniqueMaterialCount == 0u,
				"initial instance cancellation must not advance to geometry or material preparation");
			GIProbeBakeRaySample ray;
			Require(!pending.Sample(origin, { 0, -1, 0 }, 100.0f, 41u, ray, diagnostic) &&
				sample(retained).m_distance == original.m_distance && sample(retained).m_radiance == original.m_radiance,
				"a cancelled instance table must remain private while retained readers stay usable");
			Require(pending.InitializeSnapshot(instances, materials, {}, settings) &&
				pending.GetLastScenePreparationStats().m_geometryInstanceCount == instances.Num() &&
				pending.GetLastScenePreparationStats().m_builtBlasCount == 0u &&
				sample(pending).m_distance == original.m_distance && sample(pending).m_radiance == original.m_radiance,
				"instance preparation must retry completely without changing shared geometry or ray results");
		}
	}

	void TestGiCancellationDuringLightPreparation()
	{
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		const auto materials = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		GIProbesBakeSettings settings;
		settings.m_bIncludeSky = settings.m_bIncludeEmissive = false;
		settings.m_bounceCount = 1u;
		TVector<Raytracing::LightProxy> lights;
		for (uint32_t index = 0u; index < 4096u; ++index)
		{
			auto light = fixture.m_lights[0];
			light.m_indirectLightingIntensity = index % 2u == 0u ? 1.0f : 0.0f;
			light.m_intensity /= 2048.0f;
			lights.Add(light);
		}
		Raytracing::GIProbesPathTracer retained, reference;
		Require(retained.InitializeSnapshot(fixture.m_instances, materials, fixture.m_lights, settings) &&
			reference.InitializeSnapshot(fixture.m_instances, materials, lights, settings), "prepare light cancellation reference readers");
		std::string diagnostic;
		const auto sample = [&](const Raytracing::GIProbesPathTracer& tracer)
		{
			GIProbeBakeRaySample ray;
			Require(tracer.Sample({ -20, 20, -20 }, { 0, -1, 0 }, 100.0f, 41u, ray, diagnostic) && ray.m_bHit,
				"the light preparation fixture must hit its receiver");
			return ray;
		};
		const auto original = sample(retained);
		const auto expected = sample(reference);
		Require(glm::length(expected.m_radiance) > 0.0f &&
			glm::length(expected.m_radiance - original.m_radiance) < 0.001f * glm::length(original.m_radiance),
			"filtered half-strength light batches must preserve the known total illumination");
		for (bool lightingOnly : { false, true })
		{
			Raytracing::GIProbesPathTracer pending;
			Require(pending.InitializeLighting(retained, materials, fixture.m_lights, settings, {}), "prepare a previously usable tracer");
			uint32_t reports = 0u;
			const auto progress = [&](const Raytracing::PathTracer::ScenePreparationProgress& state)
			{
				return state.m_stage != Raytracing::PathTracer::EScenePreparationStage::Geometry ||
					state.m_completed != (lightingOnly ? fixture.m_instances.Num() : 0u) || ++reports < 3u;
			};
			const bool prepared = lightingOnly ?
				pending.InitializeLighting(retained, materials, lights, settings, {}, progress) :
				pending.InitializeSnapshot(fixture.m_instances, materials, lights, settings, {}, progress);
			Require(!prepared && reports == 3u,
				"initial and lighting-only preparation must accept cancellation within the light table");
			GIProbeBakeRaySample ray;
			Require(!pending.Sample({ -20, 20, -20 }, { 0, -1, 0 }, 100.0f, 41u, ray, diagnostic) &&
				sample(retained).m_radiance == original.m_radiance,
				"light preparation cancellation must invalidate the pending tracer, not the retained generation");
			Require(lightingOnly ? pending.InitializeLighting(retained, materials, lights, settings, {}) :
				pending.InitializeSnapshot(fixture.m_instances, materials, lights, settings), "retry the complete light preparation");
			Require(sample(pending).m_radiance == expected.m_radiance && sample(pending).m_distance == expected.m_distance,
				"light retry must reproduce every retained light contribution and visibility result exactly");
		}
	}

	void TestGiCancellationInsideMaterialTables()
	{
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		auto materials = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		auto material = TSharedPtr<Raytracing::PathTracer::MaterialSnapshot>::Make(*materials[0]);
		for (uint32_t index = 0u; index < 4096u; ++index)
			material->m_samplers.Add({ StringHash::Runtime("customSampler" + std::to_string(index)), {} });
		materials[0] = material;
		Raytracing::GIProbesPathTracer tracer;
		uint32_t reports = 0u, warnings = 0u;
		Require(!tracer.InitializeSnapshot(fixture.m_instances, materials, {}, {}, {},
			[&](const Raytracing::PathTracer::ScenePreparationProgress& state)
			{
				return state.m_stage != Raytracing::PathTracer::EScenePreparationStage::Materials ||
					state.m_completed != 0u || ++reports < 3u;
			}, [&](const std::string&) { ++warnings; }) && reports == 3u && warnings == 0u &&
			tracer.GetLastScenePreparationStats().m_uniqueMaterialCount == 0u,
			"cancellation must interrupt a large sampler table even when its bindings are not used by the CPU tracer");
		Require(tracer.InitializeSnapshot(fixture.m_instances, materials, {}, {}) &&
			tracer.GetLastScenePreparationStats().m_uniqueTextureCount == 0u,
			"unused sampler bindings must remain ignored on a complete retry");

		material->m_samplers.Clear();
		materials.Clear();
		auto triangles = TSharedPtr<TVector<Math::Triangle>>::Make();
		for (uint32_t index = 0u; index < 4096u; ++index)
		{
			auto triangle = (*fixture.m_triangles)[0];
			triangle.m_materialIndex = index;
			triangles->Add(triangle);
			materials.Add(material);
		}
		auto blas = TSharedPtr<Raytracing::BVH>::Make(static_cast<uint32_t>(triangles->Num()));
		blas->BuildBVH(*triangles);
		fixture.m_instances[0].m_triangles = triangles;
		fixture.m_instances[0].m_blas = blas;
		reports = 0u;
		Require(!tracer.InitializeSnapshot(fixture.m_instances, materials, {}, {}, {},
			[&](const Raytracing::PathTracer::ScenePreparationProgress& state)
			{
				return state.m_stage != Raytracing::PathTracer::EScenePreparationStage::Materials ||
					state.m_completed != materials.Num() || ++reports < 6u ||
					tracer.GetLastScenePreparationStats().m_geometryInstanceCount != 0u;
			}) && reports == 6u && tracer.GetLastScenePreparationStats().m_geometryInstanceCount == 0u,
			"cancellation must interrupt per-instance material-slot validation before registering geometry");
		Require(tracer.InitializeSnapshot(fixture.m_instances, materials, {}, {}) &&
			tracer.GetLastScenePreparationStats().m_geometryInstanceCount == 1u &&
			tracer.GetLastScenePreparationStats().m_uniqueMaterialCount == 1u &&
			tracer.GetLastScenePreparationStats().m_reusedMaterialCount == 4095u,
			"large slot validation must retry without changing material identity or deduplication");
	}

	void TestPathTracerCancellationBetweenBlasBuilds()
	{
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		fixture.m_instances[0].m_blas.Clear();
		auto second = fixture.m_instances[0];
		second.m_triangles = TSharedPtr<TVector<Math::Triangle>>::Make(*fixture.m_triangles);
		fixture.m_instances.Add(std::move(second));
		const auto materials = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		GIProbesBakeSettings settings;
		Raytracing::GIProbesPathTracer tracer;
		bool bStoppedAfterFirstBlas = false;
		Require(!tracer.InitializeSnapshot(fixture.m_instances, materials, fixture.m_lights, settings,
			glm::vec3(0.0f), [&](const Raytracing::PathTracer::ScenePreparationProgress& progress)
			{
				if (progress.m_stage == Raytracing::PathTracer::EScenePreparationStage::Geometry &&
					tracer.GetLastScenePreparationStats().m_builtBlasCount == 1u)
				{
					bStoppedAfterFirstBlas = progress.m_completed == 1u && progress.m_total == 2u;
					return false;
				}
				return true;
			}) && bStoppedAfterFirstBlas,
			"preparation must observe cancellation after one real BLAS, before building the next");
		Require(tracer.GetLastScenePreparationStats().m_builtBlasCount == 1u &&
			tracer.GetLastScenePreparationStats().m_uniqueMaterialCount == 0u &&
			!fixture.m_instances[0].m_blas && !fixture.m_instances[1].m_blas,
			"cancelled preparation must not continue to materials or write BLAS into the source snapshot");
		GIProbeBakeRaySample sample;
		std::string diagnostic;
		Require(!tracer.Sample(glm::vec3(0.0f, 2.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f),
			10.0f, 1u, sample, diagnostic),
			"a cancelled GI tracer must not expose a partially prepared scene");
		Require(tracer.InitializeSnapshot(fixture.m_instances, materials, fixture.m_lights, settings) &&
			tracer.GetLastScenePreparationStats().m_builtBlasCount == 2u,
			"the same tracer must rebuild both independent geometries when retried");

		uint32_t completedMaterialReports = 0u;
		Require(!tracer.InitializeSnapshot(fixture.m_instances, materials, fixture.m_lights, settings,
			glm::vec3(0.0f), [&](const Raytracing::PathTracer::ScenePreparationProgress& progress)
			{
				if (progress.m_stage == Raytracing::PathTracer::EScenePreparationStage::Materials &&
					progress.m_completed == materials.Num())
				{
					return ++completedMaterialReports < 2u;
				}
				return true;
			}) && completedMaterialReports == 2u,
			"cancellation after materials must still stop the remaining instance preparation");
		Require(!tracer.Sample(glm::vec3(0.0f, 2.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f),
			10.0f, 1u, sample, diagnostic),
			"a late cancellation must invalidate a previously successful tracer initialization");

		TVector<Raytracing::PathTracer::TLASInstance> cheapInstances;
		auto reused = fixture.m_instances[0];
		auto cheapTriangles = TSharedPtr<TVector<Math::Triangle>>::Make();
		cheapTriangles->Add((*fixture.m_triangles)[0]);
		reused.m_triangles = cheapTriangles;
		reused.m_blas = TSharedPtr<Raytracing::BVH>::Make(1u);
		reused.m_blas->BuildBVH(*cheapTriangles);
		for (uint32_t i = 0u; i < 256u; ++i)
		{
			cheapInstances.Add(i < 128u ? reused : Raytracing::PathTracer::TLASInstance{});
		}
		completedMaterialReports = 0u;
		Require(tracer.InitializeSnapshot(cheapInstances, materials, fixture.m_lights, settings,
			glm::vec3(0.0f), [&](const Raytracing::PathTracer::ScenePreparationProgress& progress)
			{
				if (progress.m_stage == Raytracing::PathTracer::EScenePreparationStage::Materials &&
					progress.m_completed == materials.Num())
				{
					++completedMaterialReports;
				}
				return true;
			}, [](const std::string&) {}) && completedMaterialReports > 1u && completedMaterialReports <= 8u,
			"many reused or skipped instances must poll cancellation in batches, not publish progress per instance");
	}
	TSharedPtr<Raytracing::PathTracer::TextureSnapshot> MakeCapturedRedTexture(
		const std::filesystem::path& imagePath)
	{
		std::array<uint8_t, 21> bytes{};
		bytes[2] = 2u;
		bytes[12] = bytes[14] = 1u;
		bytes[16] = 24u;
		bytes[20] = 255u;
		{
			std::ofstream output(imagePath, std::ios::binary);
			output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
			output.close();
			Require(static_cast<bool>(output), "the texture fixture texture must be written");
		}
		TextureAssetInfo info;
		auto metadata = info.Serialize();
		const auto textureId = FileId::CreateNewFileId();
		metadata["fileId"] = textureId;
		metadata["filename"] = imagePath.string();
		metadata["bShouldGenerateMips"] = false;
		info.Deserialize(metadata);
		auto texture = TSharedPtr<Raytracing::PathTracer::TextureSnapshot>::Make();
		texture->m_fileId = textureId;
		texture->m_sourceKey = imagePath.string();
		Require(TextureImporter::CaptureCpuDecodeRequest(info, texture->m_decodeRequest),
			"the texture fixture must capture a real nonresident texture decode request");

		return texture;
	}

	void TestAuthoredEnvironmentWithoutRenderer()
	{
		Require(!App::GetSubmodule<RHI::Renderer>(), "the headless environment fixture must not initialize a renderer");
		Tests::TempDirectory files("headless-environment");
		const auto path = files.Path("environment.hdr");
		const auto writeHdr = [&](std::array<uint8_t, 4> pixel)
		{
			const auto previous = std::filesystem::exists(path) ? std::filesystem::last_write_time(path) :
				std::filesystem::file_time_type{};
			std::ofstream output(path, std::ios::binary);
			output << "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 1 +X 1\n";
			output.write(reinterpret_cast<const char*>(pixel.data()), pixel.size());
			output.close();
			Require(static_cast<bool>(output), "the headless HDR must be written");
			if (std::filesystem::last_write_time(path) <= previous)
				std::filesystem::last_write_time(path, previous + std::chrono::seconds(1));
		};
		writeHdr({ 128, 16, 8, 131 });
		TextureAssetInfo info;
		auto metadata = info.Serialize();
		metadata["fileId"] = FileId::CreateNewFileId();
		metadata["filename"] = path.string();
		metadata["format"] = RHI::ETextureFormat::R32G32B32A32_SFLOAT;
		metadata["bShouldGenerateMips"] = false;
		info.Deserialize(metadata);
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		GIProbesSceneSnapshot scene;
		scene.m_instances = fixture.m_instances;
		scene.m_materials = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		scene.m_geometryHash = 1u;
		scene.m_environment.m_type = EEnvironmentSource::Texture;
		scene.m_environment.m_format = info.GetFormat();
		Require(TextureImporter::CaptureCpuDecodeRequest(info, scene.m_environment.m_texture),
			"headless preparation must capture the HDR source revision");
		scene.m_lightingHash = scene.m_environment.GetRevision();
		GIProbesBakeSettings settings;
		settings.m_bounceCount = 1u;
		settings.m_bIncludeDirectLighting = settings.m_bIncludeEmissive = false;
		GIProbesPreparedScene first, second;
		std::string diagnostic;
		Require(PrepareGIProbesScene(scene, settings, nullptr, first, diagnostic), diagnostic);
		const auto requireColor = [&](const GIProbesPreparedScene& prepared, glm::vec3 expected)
		{
			GIProbeBakeRaySample sample;
			Require(prepared.m_sampler->Sample({ 0, 10000, 0 }, { 0, 1, 0 }, 20.0f, 1u, sample, diagnostic), diagnostic);
			Require(!sample.m_bHit && glm::length(sample.m_radiance - expected) < 0.0001f,
				"headless HDR sampling must preserve linear radiance above one");
			GIProbesBakeRequest request;
			request.m_stateName = "Headless HDR";
			request.m_volumeMin = { 0, 10000, 0 };
			request.m_volumeMax = { 1, 10001, 1 };
			request.m_settings = settings;
			request.m_settings.m_minProbeSpacing = 8.0f;
			request.m_settings.m_maxSubdivisionLevel = 0u;
			const auto baked = GIProbesBaker::Bake(request, *prepared.m_sampler);
			Require(baked.IsSuccess(), baked.m_diagnostic);
			// Probe SH stores irradiance divided by pi, matching the raster diffuse term.
			for (const auto& probe : baked.m_data->m_probes)
				Require(glm::length(EvaluateProbeIrradianceSH(probe.m_irradiance, { 0, 1, 0 }) -
					expected) < 0.03f * glm::length(expected),
					"headless baked probes must integrate the selected HDR energy");
		};
		requireColor(first, { 4, 0.5f, 0.25f });
		writeHdr({ 16, 128, 32, 130 });
		Require(!PrepareGIProbesScene(scene, settings, nullptr, second, diagnostic),
			"an uncached captured revision must not decode newer bytes under the old identity");
		Require(TextureImporter::CaptureCpuDecodeRequest(info, scene.m_environment.m_texture),
			"the next headless capture must observe the new HDR revision");
		scene.m_lightingHash = scene.m_environment.GetRevision();
		Require(scene.m_lightingHash != first.m_lightingHash, "a headless HDR edit must invalidate lighting");
		Require(PrepareGIProbesScene(scene, settings, nullptr, second, diagnostic, {}, {}, &first), diagnostic);
		requireColor(second, { 0.25f, 2, 0.5f });
		requireColor(first, { 4, 0.5f, 0.25f });
		Require(!App::GetSubmodule<RHI::Renderer>(), "headless HDR baking must not create a renderer");
	}

	void TestGiLightingReusesPreparedTransport()
	{
		Tests::TempDirectory files("gi-lighting-reuse");
		const auto imagePath = files.Path("pixel.tga");
		auto texture = MakeCapturedRedTexture(imagePath);
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		fixture.m_instances[0].m_blas.Clear();
		auto materials = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		auto textured = TSharedPtr<Raytracing::PathTracer::MaterialSnapshot>::Make(*materials[0]);
		textured->m_samplers.Add({ "baseColorSampler"_h, { texture } });
		materials[0] = textured;
		GIProbesSceneSnapshot scene;
		scene.m_instances = fixture.m_instances;
		scene.m_materials = materials;
		scene.m_lights = fixture.m_lights;
		scene.m_worldBounds = fixture.m_bounds;
		scene.m_geometryHash = 1;
		scene.m_lightingHash = 1;
		scene.m_environment.m_constant = glm::vec3(0.125f, 0.25f, 0.5f);
		GIProbesBakeSettings settings;
		settings.m_bounceCount = 2;
		settings.m_bIncludeEmissive = false;
		GIProbesPreparedScene first, latest;
		std::string diagnostic;
		Require(PrepareGIProbesScene(scene, settings, nullptr, first, diagnostic), diagnostic);
		const auto& initial = first.m_sampler->GetLastScenePreparationStats();
		Require(initial.m_builtBlasCount == 1 && initial.m_decodedTextureCount == 1,
			"the transport fixture must really build BLAS and decode a nonresident texture");
		Require(std::filesystem::remove(imagePath), "remove only the owned fixture source after decoding");

		const glm::vec3 origin(-20, 20, -20);
		const glm::vec3 direction(0, -1, 0);
		auto sample = [&](const GIProbesPreparedScene& prepared)
		{
			GIProbeBakeRaySample result;
			std::string error;
			Require(prepared.m_sampler->Sample(origin, direction, 100, 41, result, error), error);
			return result;
		};
		const auto original = sample(first);
		Require(original.m_bHit && glm::length(original.m_radiance) > 0,
			"the reference ray must hit a lit textured surface");

		std::atomic<bool> valid{ true };
		std::atomic<uint32_t> reads{ 0 };
		std::jthread reader([&](std::stop_token stop)
		{
			try
			{
				while (!stop.stop_requested())
				{
					const auto value = sample(first);
					if (value.m_radiance != original.m_radiance || value.m_distance != original.m_distance)
					{
						valid.store(false);
					}
					++reads;
				}
			}
			catch (...)
			{
				valid.store(false);
			}
		});
		while (reads.load() == 0 && valid.load())
		{
			std::this_thread::yield();
		}
		for (uint32_t refresh = 0; refresh < 16; ++refresh)
		{
			const float intensity = 1.0f + static_cast<float>(refresh + 1) / 16.0f;
			scene.m_lights[0].m_intensity = fixture.m_lights[0].m_intensity * intensity;
			scene.m_environment.m_constant = glm::vec3(0.125f, 0.25f, 0.5f) * intensity;
			++scene.m_lightingHash;
			Require(PrepareGIProbesScene(scene, settings, nullptr, latest, diagnostic, {}, {}, &first),
				"light refresh must not reopen the removed texture source: " + diagnostic);
			const auto& stats = latest.m_sampler->GetLastScenePreparationStats();
			Require(stats.m_builtBlasCount == 0 && stats.m_decodedTextureCount == 0 &&
				stats.m_uniqueMaterialCount == 0 && stats.m_uniqueTextureCount == 0 &&
				stats.m_textureReferenceCount == 0 && stats.m_reusedBlasCount == 1,
				"light refresh must reuse prepared geometry and materials without rebuilding or decoding");
			const auto value = sample(latest);
			Require(value.m_bHit && value.m_distance == original.m_distance &&
				glm::length(value.m_radiance - original.m_radiance * intensity) <
					0.0001f * (1.0f + glm::length(value.m_radiance)),
				"new light intensity must change ray radiance without changing visibility");
		}
		reader.request_stop();
		reader.join();
		Require(valid.load() && reads.load() > 0 &&
			first.m_sampler->GetLastScenePreparationStats().m_builtBlasCount == 1,
			"concurrent readers and the old preparation statistics must remain unchanged");
		const auto retained = sample(latest);
		Require(!first.m_sampler->InitializeSnapshot({}, {}, {}, settings),
			"reinitializing the original tracer with an empty scene must detach its geometry");
		first = {};
		scene = {};
		fixture = {};
		materials.Clear();
		textured.Clear();
		texture.Clear();
		const auto afterRelease = sample(latest);
		Require(afterRelease.m_radiance == retained.m_radiance && afterRelease.m_distance == retained.m_distance,
			"the light generation must own transport after the original scene, materials and tracer are released");
	}

	void TestGiMaterialSnapshotCache()
	{
		auto allocator = Memory::ObjectAllocatorPtr::Make(Memory::EAllocationPolicy::SharedMemory_MultiThreaded);
		auto material = TObjectPtr<CapturedGiTestMaterial>::Make(allocator);
		auto texture = TObjectPtr<CpuTextureFixture>::Make(allocator, FileId::Invalid);
		texture->SetPixel(glm::u8vec4(255, 0, 0, 255));
		material->SetSampler("baseColorSampler"_h, texture);
		Raytracing::PathTracer::MaterialSnapshotCache cache;
		const TVector<MaterialPtr> slots{ material, material, {} };
		const auto first = Raytracing::PathTracer::CaptureMaterials(slots, &cache);
		Require(first[0] == first[1] && !first[2] && cache.Num() == 1,
			"the owner cache must preserve slot order and deduplicate actual material objects");
		const auto pixels = first[0]->m_samplers[0].m_second.m_texture;
		const auto surfaceRevision = material->GetSurfaceRevision();
		const auto contentRevision = material->GetContentRevision();
		for (const auto name : { "material.emissiveFactor"_h, "material.emissive"_h, "material.emission"_h })
		{
			material->SetUniform(name, glm::vec4(2, 4, 8, 0));
			const auto changed = Raytracing::PathTracer::CaptureMaterials(slots, &cache);
			Require(material->GetSurfaceRevision() == surfaceRevision &&
				material->GetContentRevision() > contentRevision &&
				changed[0] != first[0] && changed[0] == changed[1] &&
				changed[0]->m_parameters.m_emissiveFactor == glm::vec3(2, 4, 8) &&
				changed[0]->m_samplers[0].m_second.m_texture == pixels &&
				first[0]->m_parameters.m_emissiveFactor == glm::vec3(0),
				"all emissive aliases must update immutable values while retaining captured texture pixels");
			const auto unchanged = Raytracing::PathTracer::CaptureMaterials(slots, &cache);
			Require(unchanged[0] == changed[0], "unchanged owner capture must reuse the material value itself");
		}
		material->SetUniform("material.baseColorFactor"_h, glm::vec4(1, 1, 1, 0.25f));
		const auto alpha = Raytracing::PathTracer::CaptureMaterials(slots, &cache);
		Require(material->GetSurfaceRevision() > surfaceRevision &&
			alpha[0]->m_parameters.m_baseColorFactor.a == 0.25f &&
			alpha[0]->m_samplers[0].m_second.m_texture != pixels,
			"alpha changes must invalidate the retained surface capture");
		texture->SetPixel(glm::u8vec4(0, 0, 255, 255));
		material->SetSampler("baseColorSampler"_h, texture);
		const auto rebound = Raytracing::PathTracer::CaptureMaterials(slots, &cache);
		Require((*rebound[0]->m_samplers[0].m_second.m_texture->m_data)[2] == 255 &&
			(*pixels->m_data)[0] == 255 && (*pixels->m_data)[2] == 0,
			"sampler updates must capture fresh pixels without mutating a retained older snapshot");
		auto replacement = TObjectPtr<CapturedGiTestMaterial>::Make(allocator);
		Require(replacement->GetFileId() == material->GetFileId(), "the cache fixture uses two materials with one file id");
		const auto replaced = Raytracing::PathTracer::CaptureMaterials({ replacement }, &cache);
		Require(cache.Num() == 1 && cache.ContainsKey(replacement) && !cache.ContainsKey(material) &&
			replaced[0] != rebound[0] && replaced[0]->m_samplers.IsEmpty(),
			"the cache must follow material object identity and evict materials no longer in the capture");
	}

	void TestGiEmissionReusesPreparedTransport()
	{
		Tests::TempDirectory files("gi-emission-reuse");
		const auto imagePath = files.Path("pixel.tga");
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		fixture.m_instances[0].m_blas.Clear();
		auto materials = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		auto material = TSharedPtr<Raytracing::PathTracer::MaterialSnapshot>::Make(
			*materials[0]);
		material->m_samplers.Add({ "baseColorSampler"_h, { MakeCapturedRedTexture(imagePath) } });
		material->m_parameters.m_emissiveFactor = glm::vec3(0);
		GIProbesSceneSnapshot scene;
		scene.m_instances = fixture.m_instances;
		materials[0] = material;
		scene.m_materials = materials;
		scene.m_worldBounds = fixture.m_bounds;
		scene.m_geometryHash = 1;
		scene.m_lightingHash = 1;
		GIProbesBakeSettings settings;
		settings.m_bounceCount = 1;
		settings.m_bIncludeDirectLighting = false;
		settings.m_bIncludeSky = false;
		GIProbesPreparedScene first, latest;
		std::string diagnostic;
		Require(PrepareGIProbesScene(scene, settings, nullptr, first, diagnostic), diagnostic);
		Require(first.m_sampler->GetLastScenePreparationStats().m_builtBlasCount == 1 &&
			first.m_sampler->GetLastScenePreparationStats().m_decodedTextureCount == 1,
			"emission fixture must build real BLAS and decode a nonresident source");
		Require(std::filesystem::remove(imagePath), "remove only the owned source after its first decode");
		auto sample = [&](const GIProbesPreparedScene& prepared)
		{
			GIProbeBakeRaySample result;
			std::string error;
			Require(prepared.m_sampler->Sample(glm::vec3(-20, 20, -20), glm::vec3(0, -1, 0),
				100, 41, result, error), error);
			Require(result.m_bHit, "emission ray must hit the surface");
			return result;
		};
		const auto original = sample(first);
		Require(original.m_radiance == glm::vec3(0), "unlit nonemissive fixture must start black");
		std::atomic<bool> valid{ true };
		std::atomic<uint32_t> reads{ 0 };
		std::jthread reader([&](std::stop_token stop)
		{
			try
			{
				while (!stop.stop_requested())
				{
					valid.store(valid.load() && sample(first).m_radiance == original.m_radiance);
					++reads;
				}
			}
			catch (...)
			{
				valid.store(false);
			}
		});
		while (reads.load() == 0 && valid.load())
		{
			std::this_thread::yield();
		}
		for (uint32_t update = 0; update < 8; ++update)
		{
			auto changed = TSharedPtr<Raytracing::PathTracer::MaterialSnapshot>::Make(*material);
			changed->m_parameters.m_emissiveFactor = glm::vec3(2, 4, 8) * static_cast<float>(update + 1);
			changed->m_contentRevision += update + 1;
			scene.m_materials[0] = changed;
			++scene.m_lightingHash;
			Require(PrepareGIProbesScene(scene, settings, nullptr, latest, diagnostic, {}, {}, &first), diagnostic);
			const auto value = sample(latest);
			Require(glm::length(value.m_radiance - changed->m_parameters.m_emissiveFactor) < 0.0001f &&
				value.m_distance == original.m_distance,
				"emission-only refresh must update numeric radiance without changing visibility");
			const auto& stats = latest.m_sampler->GetLastScenePreparationStats();
			Require(stats.m_builtBlasCount == 0 && stats.m_decodedTextureCount == 0 &&
				stats.m_emissiveTriangleCount > 0 && stats.m_emissiveSamplingWeight > 0,
				"emission refresh must rebuild emitter sampling, not BLAS or textures");
			Require(sample(first).m_radiance == original.m_radiance &&
				first.m_sampler->GetLastScenePreparationStats().m_emissiveTriangleCount == 0,
				"the previous tracer and emitter distribution must stay unchanged");
		}
		reader.request_stop();
		reader.join();
		Require(valid.load() && reads.load() > 0, "old emission must remain stable under concurrent sampling");
		std::atomic<bool> cancel{ false };
		scene.m_materials[0] = material;
		GIProbesPreparedScene cancelled;
		Require(!PrepareGIProbesScene(scene, settings, &cancel, cancelled, diagnostic,
			[&](const Raytracing::PathTracer::ScenePreparationProgress&)
			{
				cancel.store(true);
				return false;
			}, {}, &latest) && cancel.load() && !cancelled.m_sampler,
			"emitter preparation must honour cancellation without publishing partial state");
		const auto retained = sample(latest);
		first = {};
		scene = {};
		fixture = {};
		material.Clear();
		materials.Clear();
		Require(sample(latest).m_radiance == retained.m_radiance,
			"updated emission must retain decoded textures and geometry after source release");
	}

	void TestPathTracerCancellationDuringTexturePreparation()
	{
		Tests::TempDirectory source("gi-cancel-texture");
		const auto imagePath = source.Path("pixel.tga");
		auto texture = MakeCapturedRedTexture(imagePath);

		auto fixture = MakeEveningLandscapeRaytracingFixture();
		auto materials = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		auto material = TSharedPtr<Raytracing::PathTracer::MaterialSnapshot>::Make(*materials[0]);
		Raytracing::PathTracer::SamplerSnapshot binding;
		binding.m_texture = texture;
		material->m_samplers.Add({ "baseColorSampler"_h, std::move(binding) });
		materials[0] = std::move(material);
		GIProbesBakeSettings settings;
		Raytracing::GIProbesPathTracer tracer;
		uint32_t warnings = 0u;
		bool bCancelledAfterDecode = false;
		const auto warning = [&](const std::string&) { ++warnings; };
		Require(!tracer.InitializeSnapshot(fixture.m_instances, materials, fixture.m_lights, settings,
			glm::vec3(0.0f), [&](const Raytracing::PathTracer::ScenePreparationProgress& progress)
			{
				if (progress.m_stage == Raytracing::PathTracer::EScenePreparationStage::Materials &&
					tracer.GetLastScenePreparationStats().m_decodedTextureCount == 1u)
				{
					bCancelledAfterDecode = progress.m_completed == 0u;
					return false;
				}
				return true;
			}, warning) && bCancelledAfterDecode && warnings == 0u &&
			tracer.GetLastScenePreparationStats().m_uniqueTextureCount == 0u,
			"cancellation after decoding must stop conversion without reporting a missing texture");
		Require(!texture->m_data &&
			tracer.InitializeSnapshot(fixture.m_instances, materials, fixture.m_lights, settings,
				glm::vec3(0.0f), {}, warning) && warnings == 0u &&
			tracer.GetLastScenePreparationStats().m_decodedTextureCount == 1u &&
			tracer.GetLastScenePreparationStats().m_uniqueTextureCount == 1u,
			"retry must decode and convert the untouched captured source without a partial cache hit");

		Require(std::filesystem::remove(imagePath), "the owned texture fixture must be removed");
		GIProbesSceneSnapshot scene;
		scene.m_instances = fixture.m_instances;
		scene.m_materials = materials;
		scene.m_lights = fixture.m_lights;
		std::atomic<bool> cancel{ false };
		GIProbesPreparedScene prepared;
		std::string diagnostic;
		Require(!PrepareGIProbesScene(scene, settings, &cancel, prepared, diagnostic,
			[&](const Raytracing::PathTracer::ScenePreparationProgress& progress)
			{
				if (progress.m_stage == Raytracing::PathTracer::EScenePreparationStage::Materials)
				{
					cancel.store(true, std::memory_order_release);
				}
				return true;
			}, warning) && cancel.load(std::memory_order_acquire) && !prepared.m_sampler &&
			warnings == 0u && diagnostic.find("cancelled") != std::string::npos,
			"Prepare must recheck a callback-set cancellation before attempting the now-missing texture");
	}

	void TestGiCancellationInsideEmitterRefresh()
	{
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		auto triangles = TSharedPtr<TVector<Math::Triangle>>::Make();
		for (uint32_t index = 0u; index < 8192u; ++index)
			triangles->Add((*fixture.m_triangles)[0]);
		auto blas = TSharedPtr<Raytracing::BVH>::Make(static_cast<uint32_t>(triangles->Num()));
		blas->BuildBVH(*triangles);
		fixture.m_instances[0].m_triangles = triangles;
		fixture.m_instances[0].m_blas = blas;
		GIProbesSceneSnapshot scene;
		scene.m_instances = fixture.m_instances;
		scene.m_materials = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		scene.m_geometryHash = 17u;
		GIProbesBakeSettings settings;
		settings.m_bIncludeSky = false;
		settings.m_bIncludeDirectLighting = false;
		GIProbesPreparedScene previous;
		std::string diagnostic;
		Require(PrepareGIProbesScene(scene, settings, nullptr, previous, diagnostic), diagnostic);
		const auto sample = [&](const GIProbesPreparedScene& prepared)
		{
			GIProbeBakeRaySample ray;
			const auto& vertices = (*triangles)[0].m_vertices;
			const glm::vec3 origin = (vertices[0] + vertices[1] + vertices[2]) / 3.0f + glm::vec3(0, 20, 0);
			Require(prepared.m_sampler->Sample(origin, { 0, -1, 0 }, 100.0f, 41u, ray, diagnostic), diagnostic);
			Require(ray.m_bHit, "the emitter cancellation fixture must hit retained geometry");
			return ray;
		};
		const auto original = sample(previous);
		auto emissive = TSharedPtr<Raytracing::PathTracer::MaterialSnapshot>::Make(*scene.m_materials[0]);
		emissive->m_parameters.m_emissiveFactor = glm::vec3(2.0f, 4.0f, 8.0f);
		scene.m_materials[0] = emissive;
		uint32_t reports = 0u;
		std::atomic<bool> cancel{ false };
		GIProbesPreparedScene replacement;
		Require(!PrepareGIProbesScene(scene, settings, &cancel, replacement, diagnostic,
			[&](const Raytracing::PathTracer::ScenePreparationProgress& progress)
			{
				if (progress.m_stage == Raytracing::PathTracer::EScenePreparationStage::Geometry && ++reports == 8u)
					cancel.store(true, std::memory_order_release);
				return true;
			}, {}, &previous) && reports == 8u && !replacement.m_sampler && diagnostic.find("cancelled") != std::string::npos,
			"emission-only refresh must cancel inside one large instance without publishing its partial emitter table");
		Require(previous.m_sampler->GetLastScenePreparationStats().m_emissiveTriangleCount == 0u &&
			sample(previous).m_radiance == original.m_radiance && sample(previous).m_distance == original.m_distance,
			"cancelled emitter refresh must leave the retained distribution unchanged");
		cancel.store(false, std::memory_order_release);
		Require(PrepareGIProbesScene(scene, settings, &cancel, replacement, diagnostic, {}, {}, &previous), diagnostic);
		Require(replacement.m_sampler->GetLastScenePreparationStats().m_builtBlasCount == 0u &&
			replacement.m_sampler->GetLastScenePreparationStats().m_emissiveTriangleCount == triangles->Num() &&
			sample(replacement).m_radiance == emissive->m_parameters.m_emissiveFactor &&
			sample(replacement).m_distance == original.m_distance,
			"emission refresh must retry with the retained BLAS and a complete emitter distribution");
	}

	void TestPathTracerCancellationInsidePixelConversion()
	{
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		auto materials = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		auto pixels = TSharedPtr<TVector<uint8_t>>::Make(256u * 64u * 4u);
		for (size_t index = 0u; index < pixels->Num(); index += 4u)
		{
			(*pixels)[index] = 128u;
			(*pixels)[index + 3u] = 255u;
		}
		auto texture = TSharedPtr<Raytracing::PathTracer::TextureSnapshot>::Make();
		texture->m_sourceKey = "resident-cancellation-pixels";
		texture->m_width = 256;
		texture->m_height = 64;
		texture->m_data = pixels;
		auto material = TSharedPtr<Raytracing::PathTracer::MaterialSnapshot>::Make(*materials[0]);
		Raytracing::PathTracer::SamplerSnapshot binding;
		binding.m_texture = texture;
		material->m_samplers.Add({ "baseColorSampler"_h, binding });
		materials[0] = material;
		Raytracing::GIProbesPathTracer tracer;
		uint32_t reports = 0u, warnings = 0u;
		Require(!tracer.InitializeSnapshot(fixture.m_instances, materials, fixture.m_lights, {}, glm::vec3(0.0f),
			[&](const Raytracing::PathTracer::ScenePreparationProgress& progress)
			{
				return progress.m_stage != Raytracing::PathTracer::EScenePreparationStage::Materials ||
					progress.m_completed != 0u || ++reports < 8u;
			}, [&](const std::string&) { ++warnings; }) && reports == 8u && warnings == 0u &&
			tracer.GetLastScenePreparationStats().m_uniqueMaterialCount == 0u,
			"cancellation must interrupt one resident texture conversion without publishing a material or warning");
		Require(tracer.InitializeSnapshot(fixture.m_instances, materials, fixture.m_lights, {}) &&
			tracer.GetLastScenePreparationStats().m_uniqueTextureCount == 1u &&
			tracer.GetLastScenePreparationStats().m_decodedTextureCount == 0u && (*pixels)[0] == 128u,
			"texture conversion must retry from the unchanged retained pixels without decoding");
	}

	template<typename TOutput, typename TInput>
	void CheckPixelConversionCancellation(const TVector<TInput>& pixels)
	{
		for (bool linear : { false, true })
		for (bool normal : { false, true })
		{
			Raytracing::CombinedSampler2D baseline, converted;
			baseline.Initialize<TOutput>(static_cast<uint32_t>(pixels.Num()), 1u);
			converted.Initialize<TOutput>(static_cast<uint32_t>(pixels.Num()), 1u);
			baseline.Initialize<TOutput, TInput>(pixels.GetData(), linear, normal);
			uint32_t checkpoints = 0u;
			Require(converted.Initialize<TOutput, TInput>(pixels.GetData(), linear, normal,
				[&]() { ++checkpoints; return true; }) && checkpoints > 3u,
				"large pixel conversion must report intermediate cancellation checkpoints");
			for (size_t index = 0u; index < pixels.Num(); ++index)
			{
				const TOutput normalized = std::is_floating_point_v<typename TInput::value_type> ?
					TOutput(pixels[index]) : TOutput(pixels[index]) * (1.0f / 255.0f);
				const TOutput expected = normal ? normalized * 2.0f - 1.0f :
					linear ? TOutput(Utils::SRGBToLinear(normalized)) : normalized;
				Require(reinterpret_cast<const TOutput*>(converted.m_data.GetData())[index] == expected,
					"float, byte, linear and normal-map conversion must retain the established numeric values");
			}
			for (uint32_t cutoff = 1u; cutoff <= checkpoints; ++cutoff)
			{
				uint32_t reports = 0u;
				Require(!converted.Initialize<TOutput, TInput>(pixels.GetData(), linear, normal,
					[&]() { return ++reports < cutoff; }) && reports == cutoff,
					"pixel conversion must stop at every accepted cancellation checkpoint");
				Require(converted.Initialize<TOutput, TInput>(pixels.GetData(), linear, normal, []() { return true; }) &&
					converted.m_data.Num() == baseline.m_data.Num() &&
					std::memcmp(converted.m_data.GetData(), baseline.m_data.GetData(), baseline.m_data.Num()) == 0,
					"a cancelled pixel conversion must retry with bit-identical output");
			}
		}
	}

	void TestPixelConversionCancellationAndParity()
	{
		TVector<glm::u8vec4> bytes;
		TVector<glm::vec4> floats;
		for (uint32_t index = 0u; index < 2049u; ++index)
		{
			bytes.Add(glm::u8vec4(index % 256u, (index * 7u) % 256u, 128u, 255u));
			floats.Add(glm::vec4(float(index % 17u) * 0.125f, 0.5f, 4.0f, 1.0f));
		}
		CheckPixelConversionCancellation<glm::vec3>(bytes);
		CheckPixelConversionCancellation<glm::vec4>(bytes);
		CheckPixelConversionCancellation<glm::vec3>(floats);
		CheckPixelConversionCancellation<glm::vec4>(floats);
	}

	void TestEnvironmentPreparationCancellation()
	{
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		auto materials = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		GIProbesBakeSettings settings;
		settings.m_bIncludeDirectLighting = settings.m_bIncludeEmissive = false;
		const glm::uvec2 extent(256u, 64u);
		for (bool concentrated : { false, true })
		{
			TVector<glm::vec4> image;
			image.Resize(extent.x * extent.y);
			for (auto& pixel : image) pixel = glm::vec4(0.25f, 0.5f, 2.0f, 1.0f);
			if (concentrated) image[extent.x * 16u + 31u] = glm::vec4(65504.0f);
			Raytracing::GIProbesPathTracer baseline, pending;
			Require(baseline.InitializeSnapshot(fixture.m_instances, materials, {}, settings), "prepare reference environment tracer");
			baseline.SetEnvironmentLinear(image, extent);
			Require(pending.InitializeSnapshot(fixture.m_instances, materials, {}, settings), "prepare cancellable environment tracer");
			uint32_t checkpoints = 0u;
			Require(pending.SetEnvironmentLinear(image, extent, [&]() { ++checkpoints; return true; }) && checkpoints > 32u,
				"environment conversion and importance preparation must both poll large maps");
			std::string diagnostic;
			const auto compare = [&]()
			{
				for (uint32_t seed = 0u; seed < 16u; ++seed)
				{
					glm::vec3 expectedDirection, direction;
					float expectedPdf = 0.0f, pdf = 0.0f;
					Require(baseline.SamplePrimaryDirection({ 0, 1, 0 }, 0u, 1u, seed, expectedDirection, expectedPdf, diagnostic) &&
						pending.SamplePrimaryDirection({ 0, 1, 0 }, 0u, 1u, seed, direction, pdf, diagnostic) &&
						direction == expectedDirection && pdf == expectedPdf,
						"retry must preserve environment sample directions and their PDFs exactly");
					GIProbeBakeRaySample expected, actual;
					Require(baseline.Sample({ 0, 10000, 0 }, direction, 20.0f, seed, expected, diagnostic) &&
						pending.Sample({ 0, 10000, 0 }, direction, 20.0f, seed, actual, diagnostic) &&
						!actual.m_bHit && actual.m_radiance == expected.m_radiance,
						"retry and retained environment readers must preserve linear radiance");
				}
			};
			compare();
			for (uint32_t cutoff : { 1u, checkpoints / 3u, checkpoints * 2u / 3u, checkpoints - 1u, checkpoints })
			{
				uint32_t reports = 0u;
				Require(!pending.SetEnvironmentLinear(image, extent, [&]() { return ++reports < cutoff; }) && reports == cutoff,
					"conversion and importance cancellation must not complete a partial environment");
				GIProbeBakeRaySample ray;
				Require(!pending.Sample({ 0, 10000, 0 }, { 0, 1, 0 }, 20.0f, 1u, ray, diagnostic),
					"a cancelled private GI tracer must not accept bake rays");
				Require(pending.InitializeSnapshot(fixture.m_instances, materials, {}, settings) &&
					pending.SetEnvironmentLinear(image, extent, []() { return true; }), "retry environment preparation");
				compare();
			}
		}
	}

	void TestCapturedEnvironmentCancellationAndRetry()
	{
		auto fixture = MakeEveningLandscapeRaytracingFixture();
		GIProbesSceneSnapshot scene;
		scene.m_instances = fixture.m_instances;
		scene.m_materials = Raytracing::PathTracer::CaptureMaterials(fixture.m_materials);
		scene.m_geometryHash = 23u;
		scene.m_environment.m_type = EEnvironmentSource::Texture;
		scene.m_environmentPixels.m_width = 256;
		scene.m_environmentPixels.m_height = 64;
		GIProbesBakeSettings settings;
		settings.m_bIncludeDirectLighting = settings.m_bIncludeEmissive = false;
		for (bool floatingPoint : { false, true })
		{
			scene.m_environment.m_texture.m_bDecodeAsFloat = floatingPoint;
			scene.m_environment.m_format = floatingPoint ? RHI::ETextureFormat::R32G32B32A32_SFLOAT : RHI::ETextureFormat::R8G8B8A8_SRGB;
			auto pixels = TSharedPtr<TextureImporter::ByteCode>::Make();
			pixels->Resize(256u * 64u * (floatingPoint ? sizeof(glm::vec4) : sizeof(glm::u8vec4)));
			const glm::vec4 hdr(0.25f, 0.5f, 2.0f, 1.0f);
			const glm::u8vec4 ldr(128u, 64u, 192u, 255u);
			for (size_t index = 0u; index < 256u * 64u; ++index)
			{
				if (floatingPoint) std::memcpy(pixels->GetData() + index * sizeof(hdr), &hdr, sizeof(hdr));
				else std::memcpy(pixels->GetData() + index * sizeof(ldr), &ldr, sizeof(ldr));
			}
			scene.m_environmentPixels.m_pixels = pixels;
			GIProbesPreparedScene previous, prepared;
			std::string diagnostic;
			Require(PrepareGIProbesScene(scene, settings, nullptr, previous, diagnostic), diagnostic);
			const glm::vec3 expected = floatingPoint ? glm::vec3(hdr) :
				Utils::SRGBToLinear(glm::vec3(ldr) * (1.0f / 255.0f));
			const auto checkRadiance = [&](const GIProbesPreparedScene& value)
			{
				GIProbeBakeRaySample ray;
				Require(value.m_sampler->Sample({ 0, 10000, 0 }, { 0, 1, 0 }, 20.0f, 1u, ray, diagnostic) &&
					!ray.m_bHit && glm::length(ray.m_radiance - expected) < 0.00001f,
					"retained environment pixels and source encoding must preserve known radiance");
			};
			uint32_t checkpoints = 0u;
			Require(PrepareGIProbesScene(scene, settings, nullptr, prepared, diagnostic,
				[&](const Raytracing::PathTracer::ScenePreparationProgress& progress)
				{
					if (progress.m_stage == Raytracing::PathTracer::EScenePreparationStage::Materials) ++checkpoints;
					return true;
				}, {}, &previous) && checkpoints > 40u, "large captured environments need batched cancellation");
			for (bool atomicCancellation : { false, true })
			for (uint32_t cutoff : { 8u, checkpoints / 2u, checkpoints })
			{
				std::atomic<bool> cancel{ false };
				uint32_t reports = 0u, warnings = 0u;
				Require(!PrepareGIProbesScene(scene, settings, &cancel, prepared, diagnostic,
					[&](const Raytracing::PathTracer::ScenePreparationProgress& progress)
					{
						if (progress.m_stage != Raytracing::PathTracer::EScenePreparationStage::Materials || ++reports < cutoff) return true;
						if (atomicCancellation) cancel.store(true, std::memory_order_release);
						return atomicCancellation;
					}, [&](const std::string&) { ++warnings; }, &previous) && reports == cutoff &&
					!prepared.m_sampler && warnings == 0u && diagnostic.find("cancelled") != std::string::npos,
					"captured environment cancellation must neither publish partial state nor report a missing asset");
				checkRadiance(previous);
				cancel.store(false, std::memory_order_release);
				Require(PrepareGIProbesScene(scene, settings, &cancel, prepared, diagnostic, {}, {}, &previous), diagnostic);
				checkRadiance(prepared);
			}
		}

		GIProbesPreparedScene previous, prepared;
		std::string diagnostic;
		Require(PrepareGIProbesScene(scene, settings, nullptr, previous, diagnostic), diagnostic);
		scene.m_environment.m_type = EEnvironmentSource::Sky;
		uint32_t rows = 0u;
		Require(!PrepareGIProbesScene(scene, settings, nullptr, prepared, diagnostic,
			[&](const Raytracing::PathTracer::ScenePreparationProgress& progress)
			{
				return progress.m_stage != Raytracing::PathTracer::EScenePreparationStage::Materials || ++rows < 8u;
			}, {}, &previous) && rows == 8u && !prepared.m_sampler && diagnostic.find("cancelled") != std::string::npos,
			"sky generation must honor callback-only cancellation as well as an atomic flag");
		Require(PrepareGIProbesScene(scene, settings, nullptr, prepared, diagnostic, {}, {}, &previous), diagnostic);

		Tests::TempDirectory files("gi-cancel-environment-decode");
		const auto path = files.Path("environment.tga");
		auto source = MakeCapturedRedTexture(path);
		scene.m_environment.m_type = EEnvironmentSource::Texture;
		scene.m_environment.m_format = RHI::ETextureFormat::R8G8B8A8_UNORM;
		scene.m_environment.m_texture = source->m_decodeRequest;
		scene.m_environmentPixels = {};
		Require(std::filesystem::remove(path), "remove only the owned environment decode fixture");
		uint32_t reports = 0u;
		Require(!PrepareGIProbesScene(scene, settings, nullptr, prepared, diagnostic,
			[&](const Raytracing::PathTracer::ScenePreparationProgress& progress)
			{
				return progress.m_stage != Raytracing::PathTracer::EScenePreparationStage::Materials || ++reports < 2u;
			}, {}, &previous) && reports == 2u && !prepared.m_sampler && diagnostic.find("cancelled") != std::string::npos,
			"cancellation after an opaque decode must take priority over a missing-texture error");
		source = MakeCapturedRedTexture(path);
		scene.m_environment.m_texture = source->m_decodeRequest;
		Require(PrepareGIProbesScene(scene, settings, nullptr, prepared, diagnostic, {}, {}, &previous), diagnostic);
	}

	void TestProbeBakeSkipsUnavailableMeshAndMaterialInstances()
	{
		Memory::ObjectAllocatorPtr allocator =
			Memory::ObjectAllocatorPtr::Make(
				Memory::EAllocationPolicy::SharedMemory_MultiThreaded);
		MaterialPtr validMaterial = MakeDiffuseFixtureMaterial(
			allocator,
			glm::vec3(0.8f));
		MaterialPtr unresolvedMaterial = MakeDiffuseFixtureMaterial(
			allocator,
			glm::vec3(0.8f));
		unresolvedMaterial->SetSampler(
			"baseColorSampler"_h,
			TObjectPtr<CpuTextureFixture>::Make(
				allocator,
				FileId::Invalid));
		TVector<MaterialPtr> materials;
		materials.Add(validMaterial);
		materials.Add(unresolvedMaterial);

		Math::Triangle triangle{};
		triangle.m_vertices[0] = glm::vec3(-0.75f, 0.0f, -0.75f);
		triangle.m_vertices[1] = glm::vec3(0.0f, 0.0f, 0.75f);
		triangle.m_vertices[2] = glm::vec3(0.75f, 0.0f, -0.75f);
		triangle.m_centroid =
			(triangle.m_vertices[0] + triangle.m_vertices[1] +
				triangle.m_vertices[2]) / 3.0f;
		for (uint32_t vertexIndex = 0u; vertexIndex < 3u; ++vertexIndex)
		{
			triangle.m_normals[vertexIndex] = glm::vec3(0.0f, 1.0f, 0.0f);
			triangle.m_tangent[vertexIndex] = glm::vec3(1.0f, 0.0f, 0.0f);
			triangle.m_bitangent[vertexIndex] = glm::vec3(0.0f, 0.0f, -1.0f);
			triangle.m_colors[vertexIndex] = glm::vec4(1.0f);
		}
		auto triangles = TSharedPtr<TVector<Math::Triangle>>::Make();
		triangles->Add(triangle);
		auto blas = TSharedPtr<Raytracing::BVH>::Make(1u);
		GlobalIlluminationLandscapeTestScene::BuildBakeBlas(
			*blas,
			*triangles);
		Math::AABB localBounds;
		for (const glm::vec3& vertex : triangle.m_vertices)
		{
			localBounds.Extend(vertex);
		}

		const auto makeInstance = [&](float x,
			int32_t materialBaseOffset,
			const std::string& debugName)
		{
			Raytracing::PathTracer::TLASInstance instance;
			instance.m_triangles = triangles;
			instance.m_blas = blas;
			instance.m_worldMatrix = glm::translate(
				glm::mat4(1.0f),
				glm::vec3(x, 0.0f, 0.0f));
			instance.m_inverseWorldMatrix = glm::inverse(
				instance.m_worldMatrix);
			instance.m_worldBounds = localBounds;
			instance.m_worldBounds.Apply(instance.m_worldMatrix);
			instance.m_materialBaseOffset = materialBaseOffset;
			instance.m_debugName = debugName;
			return instance;
		};
		TVector<Raytracing::PathTracer::TLASInstance> instances;
		instances.Add(makeInstance(-2.0f, 0, "valid mesh 'Receiver'"));
		instances.Add(makeInstance(2.0f, 1, "static mesh 'Broken Mesh'"));
		auto unavailableMesh = makeInstance(
			6.0f,
			0,
			"static mesh 'Unavailable Mesh'");
		unavailableMesh.m_blas.Clear();
		unavailableMesh.m_triangles.Clear();
		instances.Add(std::move(unavailableMesh));

		Raytracing::LightProxy light;
		light.m_type = ELightType::Directional;
		light.m_direction = glm::vec3(0.0f, -1.0f, 0.0f);
		light.m_intensity = glm::vec3(2.0f);
		TVector<Raytracing::LightProxy> lights;
		lights.Add(light);

		TVector<std::string> warnings;
		GIProbesBakeSettings settings;
		settings.m_bIncludeSky = false;
		settings.m_bIncludeEmissive = false;
		settings.m_bIncludeDirectLighting = true;
		settings.m_bounceCount = 0u;
		Raytracing::GIProbesPathTracer pathTracer;
		Require(pathTracer.Initialize(
				instances,
				materials,
				lights,
				settings,
				glm::vec3(0.0f),
				{},
				[&warnings](const std::string& warning)
				{
					warnings.Add(warning);
				}),
			"probe bake must continue when another mesh has an unresolved material texture");

		const auto& stats = pathTracer.GetLastScenePreparationStats();
		Require(
			stats.m_instanceCount == 3u &&
			stats.m_geometryInstanceCount == 1u &&
			stats.m_skippedInstanceCount == 2u,
			"only valid mesh instances must remain in the bake scene");
		bool bNamedSamplerWarning = false;
		bool bNamedMeshWarning = false;
		bool bNamedUnavailableMeshWarning = false;
		for (const std::string& warning : warnings)
		{
			bNamedSamplerWarning |=
				warning.find("baseColorSampler") != std::string::npos;
			bNamedMeshWarning |=
				warning.find("Broken Mesh") != std::string::npos;
			bNamedUnavailableMeshWarning |=
				warning.find("Unavailable Mesh") != std::string::npos;
		}
		Require(
			bNamedSamplerWarning && bNamedMeshWarning &&
			bNamedUnavailableMeshWarning,
			"warnings must identify failed sampler, material mesh, and unavailable mesh");

		GIProbeBakeRaySample validSample;
		GIProbeBakeRaySample skippedSample;
		std::string diagnostic;
		Require(pathTracer.Sample(
				glm::vec3(-2.0f, 2.0f, 0.0f),
				glm::vec3(0.0f, -1.0f, 0.0f),
				4.0f,
				1u,
				validSample,
				diagnostic) &&
			validSample.m_bHit,
			"valid geometry must remain available to the continuing bake");
		Require(pathTracer.Sample(
				glm::vec3(2.0f, 2.0f, 0.0f),
				glm::vec3(0.0f, -1.0f, 0.0f),
				4.0f,
				2u,
				skippedSample,
				diagnostic) &&
			!skippedSample.m_bHit &&
			glm::length(skippedSample.m_radiance) <= 0.000001f,
			"the mesh using the unresolved material must not leak fallback shading into the bake");
	}

	void TestCombinedSamplerTexelCentres()
	{
		const glm::vec4 pixels[] = {
			{ 4.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 2.0f, 0.0f, 0.5f },
			{ 0.0f, 0.0f, 3.0f, 0.25f }, { 2.0f, 4.0f, 8.0f, 0.0f }
		};
		Raytracing::CombinedSampler2D sampler;
		const auto initialize = [&](Raytracing::SamplerClamping clamping)
		{
			sampler.Initialize<glm::vec4>(2u, 2u, 4u, clamping);
			sampler.Initialize<glm::vec4, glm::vec4>(pixels, false);
		};
		const auto requireSample = [&](glm::vec2 uv, glm::vec4 expected)
		{
			const glm::vec4 actual = sampler.Sample<glm::vec4>(uv);
			Require(glm::length(actual - expected) < 0.00001f,
				"linear texture sample at (" + std::to_string(uv.x) + ", " +
				std::to_string(uv.y) + ") must match texel-centre filtering; red " +
				std::to_string(actual.r) + ", expected " + std::to_string(expected.r));
		};

		initialize(Raytracing::SamplerClamping::Clamp);
		for (uint32_t y = 0u; y < 2u; ++y)
		{
			for (uint32_t x = 0u; x < 2u; ++x)
			{
				requireSample((glm::vec2(x, y) + 0.5f) / 2.0f, pixels[x + y * 2u]);
			}
		}
		requireSample({ 0.0f, 0.5f }, (pixels[0] + pixels[2]) * 0.5f);
		requireSample({ 1.0f, 0.5f }, (pixels[1] + pixels[3]) * 0.5f);
		requireSample({ 0.5f, 0.0f }, (pixels[0] + pixels[1]) * 0.5f);
		requireSample({ 0.5f, 1.0f }, (pixels[2] + pixels[3]) * 0.5f);
		requireSample({ -2.0f, -3.0f }, pixels[0]);
		requireSample({ 3.0f, -2.0f }, pixels[1]);
		requireSample({ -2.0f, 3.0f }, pixels[2]);
		requireSample({ 2.0f, 3.0f }, pixels[3]);
		const glm::vec4 average = (pixels[0] + pixels[1] + pixels[2] + pixels[3]) * 0.25f;
		requireSample({ 0.5f, 0.5f }, average);

		initialize(Raytracing::SamplerClamping::Repeat);
		for (float edge : { 0.0f, 1.0f, -1.0f })
		{
			requireSample({ edge, 0.25f }, (pixels[0] + pixels[1]) * 0.5f);
			requireSample({ edge, 0.75f }, (pixels[2] + pixels[3]) * 0.5f);
			requireSample({ 0.25f, edge }, (pixels[0] + pixels[2]) * 0.5f);
			requireSample({ 0.75f, edge }, (pixels[1] + pixels[3]) * 0.5f);
			requireSample({ edge, edge }, average);
		}
		requireSample({ -0.25f, 0.25f }, pixels[1]);
		requireSample({ 0.25f, -0.25f }, pixels[2]);
		requireSample({ -2.25f, 3.75f }, pixels[3]);
		requireSample({ 0.125f, 0.25f }, pixels[0] * 0.75f + pixels[1] * 0.25f);
		requireSample({ 0.875f, 0.25f }, pixels[1] * 0.75f + pixels[0] * 0.25f);

		sampler.m_clampingV = Raytracing::SamplerClamping::Clamp;
		requireSample({ -0.25f, -2.0f }, pixels[1]);
		requireSample({ 1.25f, 2.0f }, pixels[2]);
		requireSample({ 0.0f, 0.0f }, (pixels[0] + pixels[1]) * 0.5f);
		requireSample({ 1.0f, 1.0f }, (pixels[2] + pixels[3]) * 0.5f);
		sampler.m_clampingU = Raytracing::SamplerClamping::Clamp;
		sampler.m_clampingV = Raytracing::SamplerClamping::Repeat;
		requireSample({ -2.0f, -0.25f }, pixels[2]);
		requireSample({ 2.0f, 1.25f }, pixels[1]);
		requireSample({ 0.0f, 0.0f }, (pixels[0] + pixels[2]) * 0.5f);
		requireSample({ 1.0f, 1.0f }, (pixels[1] + pixels[3]) * 0.5f);

		for (auto mode : { Raytracing::SamplerClamping::Clamp, Raytracing::SamplerClamping::Repeat })
		{
			sampler.Initialize<glm::vec4>(1u, 1u, 4u, mode);
			sampler.SetPixel(0u, 0u, pixels[0]);
			for (glm::vec2 uv : { glm::vec2(0.0f), glm::vec2(0.5f), glm::vec2(1.0f), glm::vec2(-2.5f, 3.0f) })
			{
				requireSample(uv, pixels[0]);
			}
		}
		for (bool horizontal : { false, true })
		{
			sampler.Initialize<glm::vec4>(horizontal ? 3u : 1u, horizontal ? 1u : 3u,
				4u, Raytracing::SamplerClamping::Repeat);
			for (uint32_t i = 0u; i < 3u; ++i)
			{
				sampler.SetPixel(horizontal ? i : 0u, horizontal ? 0u : i, pixels[i]);
			}
			for (uint32_t i = 0u; i < 3u; ++i)
			{
				const float centre = (static_cast<float>(i) + 0.5f) / 3.0f;
				requireSample(horizontal ? glm::vec2(centre, -2.0f) : glm::vec2(3.0f, centre), pixels[i]);
			}
			requireSample(glm::vec2(0.0f), (pixels[0] + pixels[2]) * 0.5f);
		}
	}

	void TestEnvironmentLatitudeClamping()
	{
		const glm::vec3 north(4.0f, 0.5f, 0.25f);
		const glm::vec3 south(0.25f, 2.0f, 0.5f);
		TVector<glm::vec4> image;
		image.Resize(4u);
		image[0] = image[1] = glm::vec4(north, 1.0f);
		image[2] = image[3] = glm::vec4(south, 1.0f);
		InspectablePathTracer pathTracer;
		pathTracer.SetRuntimeEnvironmentLinear(image, glm::uvec2(2u));
		const auto requireRadiance = [](glm::vec3 actual, glm::vec3 expected, const char* source)
		{
			Require(glm::length(actual - expected) < 0.00001f,
				std::string(source) + " must clamp latitude; red " + std::to_string(actual.r) +
				", expected " + std::to_string(expected.r));
		};
		requireRadiance(pathTracer.DirectEnvironmentRadiance({ 0.0f, 1.0f, 0.0f }), north, "raw north pole");
		requireRadiance(pathTracer.DirectEnvironmentRadiance({ 0.0f, -1.0f, 0.0f }), south, "raw south pole");
		requireRadiance(pathTracer.DirectEnvironmentRadiance({ 1.0f, 0.0f, 0.0f }),
			(north + south) * 0.5f, "raw equator");

		std::swap(image[0], image[2]);
		std::swap(image[1], image[3]);
		InspectablePathTracer diffusePathTracer;
		diffusePathTracer.SetRuntimeDiffuseEnvironmentLinear(image, glm::uvec2(2u));
		requireRadiance(diffusePathTracer.DirectEnvironmentRadiance({ 0.0f, 1.0f, 0.0f }), south, "diffuse north pole");
		requireRadiance(diffusePathTracer.DirectEnvironmentRadiance({ 0.0f, -1.0f, 0.0f }), north, "diffuse south pole");
		pathTracer.SetRuntimeDiffuseEnvironmentLinear(image, glm::uvec2(2u));
		requireRadiance(pathTracer.DirectEnvironmentRadiance({ 0.0f, -1.0f, 0.0f }), south,
			"raw lighting after diffuse publication");

		image[0] = glm::vec4(4.0f, 0.0f, 0.0f, 1.0f);
		image[1] = glm::vec4(0.0f, 2.0f, 0.0f, 1.0f);
		image[2] = glm::vec4(0.0f, 0.0f, 3.0f, 1.0f);
		image[3] = glm::vec4(2.0f, 4.0f, 8.0f, 1.0f);
		pathTracer.SetRuntimeEnvironmentLinear(image, glm::uvec2(2u));
		const glm::vec3 average = glm::vec3(image[0] + image[1] + image[2] + image[3]) * 0.25f;
		for (float z : { -0.000001f, -0.0f, 0.0f, 0.000001f })
		{
			requireRadiance(pathTracer.DirectEnvironmentRadiance({ -1.0f, 0.0f, z }), average,
				"raw longitude seam");
		}
		requireRadiance(pathTracer.DirectEnvironmentRadiance({ 0.0f, 0.0f, -1.0f }),
			glm::vec3(image[0] + image[2]) * 0.5f, "negative Z longitude");
		requireRadiance(pathTracer.DirectEnvironmentRadiance({ 0.0f, 0.0f, 1.0f }),
			glm::vec3(image[1] + image[3]) * 0.5f, "positive Z longitude");
	}

	void TestFloatTextureNormalizationAndLandscapeLayerSampling()
	{
		Raytracing::CombinedSampler2D floatTexture;
		floatTexture.m_width = 1;
		floatTexture.m_height = 1;
		const glm::vec4 source(0.25f, 0.5f, 0.75f, 1.0f);
		floatTexture.Initialize<glm::vec4, glm::vec4>(
			&source,
			false);
		Require(floatTexture.Sample<glm::vec4>(glm::vec2(0.5f)) == source,
			"decoded floating-point textures must not be normalized as byte data");
		const glm::u8vec4 bytes(128u, 64u, 32u, 255u);
		floatTexture.Initialize<glm::vec4, glm::u8vec4>(&bytes, false);
		Require(glm::length(floatTexture.Sample<glm::vec4>(glm::vec2(0.5f)) -
			glm::vec4(bytes) / 255.0f) < 0.00001f, "byte textures must be normalized once");
		floatTexture.Initialize<glm::vec4, glm::u8vec4>(&bytes, true);
		Require(glm::length(glm::vec3(floatTexture.Sample<glm::vec4>(glm::vec2(0.5f))) -
			Utils::SRGBToLinear(glm::vec3(bytes) / 255.0f)) < 0.00001f,
			"sRGB bytes must be linearized after normalization");
		floatTexture.Initialize<glm::vec3, glm::u8vec4>(&bytes, false, true);
		Require(glm::length(floatTexture.Sample<glm::vec3>(glm::vec2(0.5f)) -
			(glm::vec3(bytes) * (2.0f / 255.0f) - 1.0f)) < 0.00001f,
			"normal-map components must retain signed decoding");

		MaterialSamplingPathTracer pathTracer;
		const Raytracing::LightingModel::SampledData sampled =
			pathTracer.SampleLayeredMaterial(
				glm::vec4(1.0f, 0.0f, 0.0f, 1.0f),
				glm::vec4(0.0f, 0.0f, 1.0f, 1.0f),
				glm::vec4(1.0f, 3.0f, 0.0f, 0.0f));
		Require(
			IsNear(sampled.m_baseColor.r, 0.125f) &&
			IsNear(sampled.m_baseColor.g, 0.0f) &&
			IsNear(sampled.m_baseColor.b, 0.75f) &&
			IsNear(sampled.m_baseColor.a, 1.0f),
			"the bake path tracer must normalize vertex layer weights and sample landscape layers");

		const glm::vec3 scaledNormal = pathTracer.SampleScaledNormal(
			glm::vec3(0.8f, -0.6f, 0.4f),
			0.25f);
		Require(
			IsNear(scaledNormal.x, 0.2f) &&
			IsNear(scaledNormal.y, -0.15f) &&
			IsNear(scaledNormal.z, 0.4f),
			"the bake path tracer must apply the material normal scale to tangent-space XY");

		const glm::vec4 vertexTinted = pathTracer.SampleVertexTint(
			glm::vec4(0.8f, 0.6f, 0.4f, 0.5f),
			glm::vec4(0.25f, 0.5f, 0.75f, 0.4f));
		Require(
			IsNear(vertexTinted.r, 0.2f) &&
			IsNear(vertexTinted.g, 0.3f) &&
			IsNear(vertexTinted.b, 0.3f) &&
			IsNear(vertexTinted.a, 0.2f),
			"ordinary bake materials must apply vertex color and alpha like the raster shader");

		EveningLandscapeRaytracingFixture fixture =
			MakeEveningLandscapeRaytracingFixture();
		MaterialPtr layeredMaterial = fixture.m_materials[0];
		layeredMaterial->SetUniform("material.clearcoatFactor"_h, 0.8f);
		layeredMaterial->SetUniform(
			"material.clearcoatRoughnessFactor"_h,
			0.6f);
		layeredMaterial->SetUniform(
			"material.clearcoatNormalScale"_h,
			0.5f);
		layeredMaterial->SetUniform(
			"material.sheenColorFactor"_h,
			glm::vec4(0.75f, 0.5f, 0.25f, 0.0f));
		layeredMaterial->SetUniform(
			"material.sheenRoughnessFactor"_h,
			0.9f);
		auto layeredTexture = TObjectPtr<CpuTextureFixture>::Make(
			fixture.m_allocator,
			FileId::Invalid);
		layeredTexture->SetPixel(glm::u8vec4(128u, 64u, 192u, 32u));
		const TexturePtr texture = layeredTexture;
		layeredMaterial->SetSampler("clearcoatSampler"_h, texture);
		layeredMaterial->SetSampler(
			"clearcoatRoughnessSampler"_h,
			texture);
		layeredMaterial->SetSampler("clearcoatNormalSampler"_h, texture);
		layeredMaterial->SetSampler("sheenColorSampler"_h, texture);
		layeredMaterial->SetSampler("sheenRoughnessSampler"_h, texture);

		MaterialSamplingPathTracer preparedPathTracer;
		Require(preparedPathTracer.InitializeScene(
				fixture.m_instances,
				fixture.m_materials,
				fixture.m_lights,
				false),
			"the layered material conversion fixture must initialize");
		const Raytracing::LightingModel::SampledData layeredSample =
			preparedPathTracer.SamplePreparedMaterial(0u);
		const auto srgbToLinear = [](float value)
		{
			return value <= 0.04045f ?
				value / 12.92f :
				std::pow((value + 0.055f) / 1.055f, 2.4f);
		};
		const float red = 128.0f / 255.0f;
		const float green = 64.0f / 255.0f;
		const float blue = 192.0f / 255.0f;
		const float alpha = 32.0f / 255.0f;
		Require(
			IsNear(layeredSample.m_clearcoatFactor, 0.8f * red) &&
			IsNear(
				layeredSample.m_clearcoatRoughness,
				0.6f * green) &&
			IsNear(
				layeredSample.m_clearcoatNormal.x,
				(2.0f * red - 1.0f) * 0.5f) &&
			IsNear(
				layeredSample.m_clearcoatNormal.y,
				(2.0f * green - 1.0f) * 0.5f) &&
			IsNear(
				layeredSample.m_clearcoatNormal.z,
				2.0f * blue - 1.0f),
			"the bake material converter must preserve clearcoat factor, G-channel roughness, and its independently scaled normal map");
		Require(
			IsNear(
				layeredSample.m_sheenColor.r,
				0.75f * srgbToLinear(red)) &&
			IsNear(
				layeredSample.m_sheenColor.g,
				0.5f * srgbToLinear(green)) &&
			IsNear(
				layeredSample.m_sheenColor.b,
				0.25f * srgbToLinear(blue)) &&
			IsNear(layeredSample.m_sheenRoughness, 0.9f * alpha),
			"the bake material converter must linearize sheen color and read sheen roughness from alpha");
	}

	void TestMobilityAndLightModeContributionPolicy()
	{
		Require(
			IsGlobalIlluminationBakeContributor(EMobilityType::Static) &&
			IsGlobalIlluminationBakeContributor(EMobilityType::Stationary),
			"static and stationary scene objects must contribute geometry and lights to baked global illumination");
		Require(
			!IsGlobalIlluminationBakeContributor(EMobilityType::Dynamic),
			"dynamic scene objects must not contribute bake geometry or lights");
		Require(
			ContributesToRealtimeLighting(
				ELightGlobalIlluminationMode::Realtime) &&
			!ContributesToBakedGlobalIllumination(
				ELightGlobalIlluminationMode::Realtime) &&
			ContributesToRealtimeLighting(
				ELightGlobalIlluminationMode::RealtimeAndBaked) &&
			ContributesToBakedGlobalIllumination(
				ELightGlobalIlluminationMode::RealtimeAndBaked) &&
			!ContributesToRealtimeLighting(
				ELightGlobalIlluminationMode::BakedOnly) &&
			ContributesToBakedGlobalIllumination(
				ELightGlobalIlluminationMode::BakedOnly),
			"per-light GI modes must map to the expected realtime and baked paths");

		const auto& properties =
			LightComponent::GetStaticTypeInfo().Properties();
		Require(
			properties.ContainsKey("globalIlluminationMode") &&
			properties["globalIlluminationMode"] ==
				"enum Sailor::ELightGlobalIlluminationMode",
			"the light GI mode must be exported as an Editor-compatible enum");

		GlobalIlluminationMobilityTestWorld world;
		const auto addLight = [&world](
			const char* name,
			EMobilityType mobility,
			float intensity,
			ELightGlobalIlluminationMode mode)
		{
			GameObjectPtr gameObject = world.Instantiate(name);
			gameObject->SetMobilityType(mobility);
			auto light = gameObject->AddComponent<LightComponent>();
			Require(
				light->GetGlobalIlluminationMode() ==
					ELightGlobalIlluminationMode::RealtimeAndBaked,
				"new lights must default to realtime plus baked behavior");
			light->SetIntensity(glm::vec3(intensity));
			light->SetGlobalIlluminationMode(mode);
			return light;
		};
		auto realtimeLight = addLight(
			"RealtimeLight",
			EMobilityType::Stationary,
			1.0f,
			ELightGlobalIlluminationMode::Realtime);
		addLight(
			"RealtimeAndBakedLight",
			EMobilityType::Stationary,
			2.0f,
			ELightGlobalIlluminationMode::RealtimeAndBaked);
		addLight(
			"BakedOnlyLight",
			EMobilityType::Stationary,
			3.0f,
			ELightGlobalIlluminationMode::BakedOnly);
		addLight(
			"DynamicRealtimeAndBakedLight",
			EMobilityType::Dynamic,
			4.0f,
			ELightGlobalIlluminationMode::RealtimeAndBaked);

		const ReflectedData reflectedRealtimeLight =
			realtimeLight->GetReflectedData();
		Require(
			reflectedRealtimeLight.GetProperties().ContainsKey(
				"globalIlluminationMode") &&
			reflectedRealtimeLight.GetProperties()[
				"globalIlluminationMode"].as<std::string>() == "Realtime",
			"the selected per-light GI mode must serialize into the world override");

		LightingECS* lighting = world.GetECS<LightingECS>();
		TVector<Raytracing::LightProxy> realtimeLights;
		TVector<Raytracing::LightProxy> bakeLights;
		lighting->GetLightProxies(realtimeLights);
		lighting->GetGlobalIlluminationBakeLightProxies(bakeLights);
		const auto containsIntensity = [](const auto& lights, float intensity)
		{
			return std::any_of(
				lights.begin(),
				lights.end(),
				[intensity](const Raytracing::LightProxy& light)
				{
					return light.m_intensity == glm::vec3(intensity);
				});
		};
		Require(
			realtimeLights.Num() == 3u &&
				containsIntensity(realtimeLights, 1.0f) &&
				containsIntensity(realtimeLights, 2.0f) &&
				!containsIntensity(realtimeLights, 3.0f) &&
				containsIntensity(realtimeLights, 4.0f),
			"realtime lighting must exclude Baked Only while retaining dynamic realtime lights");
		Require(
			bakeLights.Num() == 2u &&
				containsIntensity(bakeLights, 2.0f) &&
				containsIntensity(bakeLights, 3.0f) &&
				!containsIntensity(bakeLights, 1.0f) &&
				!containsIntensity(bakeLights, 4.0f),
			"GI bake lighting must honor per-light mode and still exclude Dynamic lights");

		realtimeLight->SetGlobalIlluminationMode(
			ELightGlobalIlluminationMode::BakedOnly);
		lighting->GetLightProxies(realtimeLights);
		lighting->GetGlobalIlluminationBakeLightProxies(bakeLights);
		Require(
			realtimeLights.Num() == 2u &&
				!containsIntensity(realtimeLights, 1.0f) &&
				bakeLights.Num() == 3u &&
				containsIntensity(bakeLights, 1.0f),
			"changing a light GI mode in the Editor must affect both paths immediately");
		world.Clear();
	}

	void TestGICaptureUsesCurrentSun()
	{
		GlobalIlluminationMobilityTestWorld world;
		auto sky = world.Instantiate("Sky")->AddComponent<SkyComponent>();
		auto sunObject = world.Instantiate("Sun");
		sunObject->SetMobilityType(EMobilityType::Stationary);
		auto sun = sunObject->AddComponent<LightComponent>();
		sun->SetLightType(ELightType::Directional);
		sky->SetDirectionalLight(sun);
		auto lighting = world.GetECS<LightingECS>();
		for (float angle : { 38.0f, 12.0f, -8.0f, 38.0f, 12.0f })
		{
			sky->SetSunAngle(angle);
			sky->SetSunIlluminance(glm::vec3(angle < 0 ? 50 : 18000));
			TVector<Raytracing::LightProxy> beforeTick, afterTick;
			lighting->GetGlobalIlluminationBakeLightProxies(beforeTick);
			sky->Tick(0.0f);
			world.GetECS<TransformECS>()->Tick(0.0f);
			lighting->GetGlobalIlluminationBakeLightProxies(afterTick);
			Require(beforeTick.Num() == afterTick.Num(),
				"GI must capture the current sun even when the previous tick had a dark sun");
			for (size_t index = 0; index < beforeTick.Num(); ++index)
			{
				Require(glm::length(beforeTick[index].m_direction - afterTick[index].m_direction) < 0.00001f &&
					glm::length(beforeTick[index].m_intensity - afterTick[index].m_intensity) < 0.0001f,
					"GI sun capture must not depend on SkyComponent/TransformECS tick order");
			}
		}
		world.Clear();
	}

	void TestRuntimeGISunAngleThreshold()
	{
		GlobalIlluminationMobilityTestWorld world;
		auto sky = world.Instantiate("Sky")->AddComponent<SkyComponent>();
		auto sunObject = world.Instantiate("Sun");
		sunObject->SetMobilityType(EMobilityType::Stationary);
		auto sun = sunObject->AddComponent<LightComponent>();
		sky->SetDirectionalLight(sun);
		sky->SetGroundAlbedo(glm::vec3(0.3f));
		GIProbesSceneCaptureRequest request;
		const auto observe = [&]()
		{
			sky->Tick(0.0f);
			world.GetECS<TransformECS>()->Tick(0.0f);
			GIProbesSceneRevision revision;
			std::string diagnostic;
			Require(ObserveGIProbesSceneRevision(&world, request, revision, diagnostic), diagnostic);
			return revision;
		};
		RuntimeGIProbesSettings settings;
		Require(settings.m_sunAngleThresholdDegrees == 30.0f, "the default sun refresh threshold is 30 degrees");
		sky->SetSunAngle(10.0f);
		const auto captured = observe();
		for (float angle : { 15.0f, 25.0f, 39.0f })
		{
			sky->SetSunAngle(angle);
			Require(!observe().HasChanges(captured, settings.m_sunAngleThresholdDegrees),
				"sun pose, derived lux and ground radiance must coalesce against the captured angle");
		}
		Require(observe().HasChanges(captured, 5.0f) && observe().HasChanges(captured, 0.0f),
			"a smaller configured threshold must detect the same accumulated motion");
		sky->SetSunAngle(41.0f);
		const auto refreshed = observe();
		Require(refreshed.HasChanges(captured, settings.m_sunAngleThresholdDegrees),
			"small updates must accumulate until they cross the accepted sun threshold");
		sky->SetSunAngle(45.0f);
		sky->SetCloudsDensity(0.9f);
		Require(!observe().HasChanges(refreshed, 30.0f), "a new capture resets the angle baseline; clouds do not affect GI");
		sky->SetGroundAlbedo(glm::vec3(0.6f));
		Require(observe().HasChanges(refreshed, 30.0f), "authored ground albedo must invalidate without waiting for the sun");
		const auto newGround = observe();
		sky->SetSunIlluminance(glm::vec3(60000.0f));
		Require(observe().HasChanges(newGround, 30.0f), "authored sun illuminance must invalidate independently of its angle");
		const auto newSun = observe();
		auto lampObject = world.Instantiate("Lamp");
		lampObject->SetMobilityType(EMobilityType::Stationary);
		lampObject->AddComponent<LightComponent>();
		Require(observe().HasChanges(newSun, 30.0f), "local light changes must bypass the sun threshold");
		std::string diagnostic;
		settings.m_sunAngleThresholdDegrees = 181.0f;
		Require(!settings.Validate(diagnostic), "the configured threshold must fit a direction angle");
		world.Clear();
	}

	void TestPointLightModeChangesBakedRadiance()
	{
		using namespace GlobalIlluminationLandscapeTestScene;

		EveningLandscapeRaytracingFixture fixture =
			MakeEveningLandscapeRaytracingFixture();
		fixture.m_lights.Clear();

		GlobalIlluminationMobilityTestWorld world;
		GameObjectPtr pointLightObject = world.Instantiate("PointLight");
		pointLightObject->SetMobilityType(EMobilityType::Stationary);
		auto pointLight = pointLightObject->AddComponent<LightComponent>();
		pointLight->SetLightType(ELightType::Point);
		pointLight->SetIntensity(glm::vec3(40.0f));
		pointLight->SetIndirectLightingIntensity(1.0f);
		pointLight->SetRadius(20.0f);
		pointLight->SetShadowType(RHI::EShadowType::None);

		const glm::vec3 receiver(
			20.5f,
			SampleLandscapeHeight(20.5f, 20.5f),
			20.5f);
		pointLightObject->GetTransformComponent().SetPosition(
			receiver + glm::vec3(0.0f, 6.0f, 0.0f));
		world.GetECS<TransformECS>()->Tick(0.0f);

		GIProbesBakeSettings settings;
		settings.m_bounceCount = 0u;
		settings.m_normalBias = 0.001f;
		settings.m_viewBias = 0.0f;
		settings.m_bIncludeSky = false;
		settings.m_bIncludeEmissive = false;
		settings.m_bIncludeDirectLighting = true;

		const auto sampleMode = [&](ELightGlobalIlluminationMode mode)
		{
			pointLight->SetGlobalIlluminationMode(mode);
			TVector<Raytracing::LightProxy> bakeLights;
			world.GetECS<LightingECS>()
				->GetGlobalIlluminationBakeLightProxies(bakeLights);
			Require(
				bakeLights.IsEmpty() || !bakeLights[0].m_bCastShadows,
				"GI bake proxies must preserve a light's disabled shadow state");

			Raytracing::GIProbesPathTracer pathTracer;
			Require(pathTracer.Initialize(
					fixture.m_instances,
					fixture.m_materials,
					bakeLights,
					settings,
					glm::vec3(0.0f)),
				"the point-light GI fixture must initialize the CPU path tracer");

			GIProbeBakeRaySample sample;
			std::string diagnostic;
			Require(pathTracer.Sample(
					receiver + glm::vec3(0.0f, 3.0f, 0.0f),
					glm::vec3(0.0f, -1.0f, 0.0f),
					20.0f,
					155u,
					sample,
					diagnostic),
				"the point-light GI fixture must sample the landscape: " +
					diagnostic);
			Require(sample.m_bHit,
				"the point-light GI fixture ray must hit the landscape");
			return std::pair<size_t, glm::vec3>(
				bakeLights.Num(),
				sample.m_radiance);
		};

		const auto [realtimeLightCount, realtimeRadiance] = sampleMode(
			ELightGlobalIlluminationMode::Realtime);
		const auto [bakedLightCount, bakedRadiance] = sampleMode(
			ELightGlobalIlluminationMode::RealtimeAndBaked);
		Require(
			realtimeLightCount == 0u &&
				glm::length(realtimeRadiance) <= 0.000001f,
			"Realtime point lights must not contribute radiance to a GI bake");
		Require(
			bakedLightCount == 1u &&
				std::isfinite(bakedRadiance.x) &&
				std::isfinite(bakedRadiance.y) &&
				std::isfinite(bakedRadiance.z) &&
				glm::length(bakedRadiance) > 0.01f,
			"Realtime + Baked point lights must contribute actual baked radiance");

		world.Clear();
	}

	Math::Triangle MakeLightingTriangle(const glm::vec3& a, const glm::vec3& b,
		const glm::vec3& c, const glm::vec3& normal, const glm::vec3& tangent,
		const glm::vec3& bitangent, const glm::vec4& color = glm::vec4(0.0f))
	{
		Math::Triangle triangle{};
		triangle.m_vertices[0] = a;
		triangle.m_vertices[1] = b;
		triangle.m_vertices[2] = c;
		triangle.m_centroid = (a + b + c) / 3.0f;
		for (uint32_t i = 0; i < 3; ++i)
		{
			triangle.m_normals[i] = normal;
			triangle.m_tangent[i] = tangent;
			triangle.m_bitangent[i] = bitangent;
			triangle.m_colors[i] = color;
		}
		return triangle;
	}

	Math::Triangle MakeLightingFloor()
	{
		return MakeLightingTriangle({ -100, 0, -100 }, { 0, 0, 100 }, { 100, 0, -100 },
			{ 0, 1, 0 }, { 1, 0, 0 }, { 0, 0, -1 }, glm::vec4(1));
	}

	Math::Triangle MakeLightingBlocker(float height)
	{
		return MakeLightingTriangle({ -2, height, -2 }, { 2, height, -2 }, { 0, height, 2 },
			{ 0, -1, 0 }, { 1, 0, 0 }, { 0, 0, 1 });
	}

	struct LocalLightScene
	{
		Memory::ObjectAllocatorPtr m_allocator = Memory::ObjectAllocatorPtr::Make(
			Memory::EAllocationPolicy::SharedMemory_MultiThreaded);
		TVector<MaterialPtr> m_materials;
		TVector<Raytracing::PathTracer::TLASInstance> m_instances;
		Raytracing::PathTracer::Params m_params{};
		glm::vec3 m_offset;

		explicit LocalLightScene(TVector<Math::Triangle> triangles, glm::vec3 offset = glm::vec3(0)) :
			m_offset(offset)
		{
			m_materials.Add(MakeDiffuseFixtureMaterial(m_allocator, glm::vec3(0.8f)));
			auto geometry = TSharedPtr<TVector<Math::Triangle>>::Make(std::move(triangles));
			auto blas = TSharedPtr<Raytracing::BVH>::Make(static_cast<uint32_t>(geometry->Num()));
			GlobalIlluminationLandscapeTestScene::BuildBakeBlas(*blas, *geometry);
			Raytracing::PathTracer::TLASInstance instance;
			instance.m_triangles = geometry;
			instance.m_blas = blas;
			for (const auto& triangle : *geometry)
				for (const auto& vertex : triangle.m_vertices) instance.m_worldBounds.Extend(vertex + offset);
			instance.m_worldMatrix = glm::translate(glm::mat4(1), offset);
			instance.m_inverseWorldMatrix = glm::translate(glm::mat4(1), -offset);
			instance.m_materialBaseOffset = 0;
			m_instances.Add(std::move(instance));
			m_params.m_numSamples = m_params.m_numAmbientSamples = m_params.m_msaa = 1;
			m_params.m_maxBounces = 0;
			m_params.m_ambient = glm::vec3(0);
			m_params.m_bIncludeDirectLighting = true;
			m_params.m_bIncludeEnvironment = m_params.m_bIncludeEmissive = false;
		}

		glm::vec3 SampleReceiver(const Raytracing::LightProxy& light, uint32_t seed) const
		{
			Raytracing::PathTracer tracer;
			Require(tracer.InitializeScene(m_instances, m_materials, { light }, false),
				"local-light scene must initialize");
			Raytracing::PathTracer::PreparedRaySample sample;
			Require(tracer.SamplePreparedSceneRay(m_offset + glm::vec3(0, 2, 0),
				glm::vec3(0, -1, 0), 4, m_params, seed, sample) && sample.m_bHit,
				"local-light ray must hit the floor receiver");
			return sample.m_radiance;
		}
	};

	Raytracing::LightProxy MakePointLight(glm::vec3 position = glm::vec3(0, 5, 0), float radius = 10)
	{
		Raytracing::LightProxy light;
		light.m_type = ELightType::Point;
		light.m_intensity = glm::vec3(7, 5, 3);
		light.m_worldPosition = position;
		light.m_bounds = glm::vec3(radius);
		return light;
	}

	glm::vec3 ExpectedPointRadiance(float distance, float radius)
	{
		// Closed-form BRDF for an aligned view/light on the rough, non-metallic
		// 0.8-gray receiver. Keep the oracle independent of LightingModel.
		constexpr float Pi = 3.14159265358979323846f;
		const float brdf = 0.96f * 0.8f / Pi + 0.04f / (Pi * 4.001f);
		const float normalizedDistance = glm::clamp(distance / radius, 0.0f, 1.0f);
		const float squared = normalizedDistance * normalizedDistance;
		const float window = glm::clamp(1.0f - squared * squared, 0.0f, 1.0f);
		const float safeDistance = std::max(distance, 0.01f);
		return glm::vec3(7, 5, 3) * brdf * (window * window / (safeDistance * safeDistance));
	}

	void RequireRadianceNear(const glm::vec3& actual, const glm::vec3& expected, std::string_view message)
	{
		Require(glm::length(actual - expected) <= 0.0001f * std::max(1.0f, glm::length(expected)), message);
	}

	void TestPointLightRadiusAttenuation()
	{
		LocalLightScene scene({ MakeLightingFloor() });
		for (const auto sample : { glm::vec2(5, 10), glm::vec2(8, 10), glm::vec2(9.5f, 10), glm::vec2(5, 6) })
		{
			const float distance = sample.x;
			const float radius = sample.y;
			const auto actual = scene.SampleReceiver(MakePointLight({ 0, distance, 0 }, radius), 11);
			RequireRadianceNear(actual, ExpectedPointRadiance(distance, radius),
				"point attenuation must use surface distance, inverse square and the smooth KHR range window");
		}
		Require(glm::length(scene.SampleReceiver(MakePointLight({ 0, 5, 0 }, 6), 11)) <
			glm::length(scene.SampleReceiver(MakePointLight(), 11)),
			"narrowing a point light's range must reduce radiance at a fixed distance");
		for (float radius : { 5.0f, 4.0f })
			Require(glm::length(scene.SampleReceiver(MakePointLight({ 0, 5, 0 }, radius), 11)) <= 0.000001f,
				"point radiance must be zero at and beyond its authored radius");
	}

	void TestSpotLightAngularAttenuation()
	{
		LocalLightScene scene({ MakeLightingFloor() });
		auto light = MakePointLight();
		light.m_type = ELightType::Spot;
		light.m_cutOff = glm::vec2(0.9f, 0.5f);
		const float cosine = (light.m_cutOff.x + light.m_cutOff.y) * 0.5f;
		light.m_direction = glm::normalize(glm::vec3(sqrt(1.0f - cosine * cosine), -cosine, 0));
		RequireRadianceNear(scene.SampleReceiver(light, 11), ExpectedPointRadiance(5, 10) * 0.25f,
			"spot angular falloff must square the normalized cone weight");
	}

	void TestPointLightShadowAndLargeWorldTranslation()
	{
		for (const auto offset : { glm::vec3(0), glm::vec3(8000, 0, -8000) })
		{
			LocalLightScene scene({ MakeLightingFloor(), MakeLightingBlocker(3) }, offset);
			if (offset != glm::vec3(0))
				scene.m_params.m_rayBiasBase = scene.m_params.m_rayBiasScale = 0.05f;
			auto light = MakePointLight(offset + glm::vec3(0, 5, 0));
			light.m_bCastShadows = true;
			Require(glm::length(scene.SampleReceiver(light, 13)) <= 0.000001f,
				"point shadows must survive translation without world-coordinate bias jumping across blockers");
			light.m_bCastShadows = false;
			RequireRadianceNear(scene.SampleReceiver(light, 13), ExpectedPointRadiance(5, 10),
				"disabling shadows must restore radiance at both world positions");
		}
	}

	void TestPointLightShadowEndpoint()
	{
		LocalLightScene scene({ MakeLightingFloor(), MakeLightingBlocker(5.05f) });
		scene.m_params.m_rayBiasBase = scene.m_params.m_rayBiasScale = 0.05f;
		RequireRadianceNear(scene.SampleReceiver(MakePointLight(), 19), ExpectedPointRadiance(5, 10),
			"geometry behind a local light must not shadow its GI contribution");
	}

	void TestProbeBiasDoesNotSkipThinShadowBlocker()
	{
		const auto direction = glm::normalize(glm::vec3(1, 1, 0));
		const auto tangent = glm::normalize(glm::vec3(-1, 1, 0));
		const auto center = direction * 0.06f;
		const auto blocker = MakeLightingTriangle(
			center + tangent * 0.012f + glm::vec3(0, 0, 0.012f),
			center - tangent * 0.012f + glm::vec3(0, 0, 0.012f),
			center - glm::vec3(0, 0, 0.024f), -direction, tangent, { 0, 0, 1 });
		LocalLightScene scene({ MakeLightingFloor(), blocker });
		GIProbesBakeSettings settings;
		settings.m_bounceCount = 1;
		settings.m_normalBias = settings.m_viewBias = 0.05f;
		settings.m_bIncludeSky = settings.m_bIncludeEmissive = false;
		settings.m_bIncludeDirectLighting = true;
		Raytracing::GIProbesPathTracer tracer;
		Require(tracer.Initialize(scene.m_instances, scene.m_materials,
			{ MakePointLight({ 1, 1, 0 }, 3) }, settings, glm::vec3(0)),
			"thin GI shadow blocker fixture must initialize");
		GIProbeBakeRaySample sample;
		std::string diagnostic;
		Require(tracer.Sample({ 0, 2, 0 }, { 0, -1, 0 }, 4, 17, sample, diagnostic) && sample.m_bHit,
			"thin GI shadow blocker ray must hit its receiver: " + diagnostic);
		Require(glm::length(sample.m_radiance) <= 0.000001f,
			"probe interpolation biases must not make bake rays jump across thin shadow blockers");
	}

	void TestPointLightRangeDoesNotEmitInVacuum()
	{
		LocalLightScene scene({ MakeLightingFloor() });
		Raytracing::PathTracer tracer;
		Require(tracer.InitializeScene(scene.m_instances, scene.m_materials,
			{ MakePointLight({ 12, 5, 0 }) }, false), "point-light vacuum fixture must initialize");
		Raytracing::PathTracer::PreparedRaySample sample;
		Require(tracer.SamplePreparedSceneRay({ -8, 5, 0 }, { 1, 0, 0 }, 40, scene.m_params, 12, sample),
			"CPU baker must accept a ray crossing a point light's range");
		Require(!sample.m_bHit && glm::length(sample.m_radiance) <= 0.000001f,
			"crossing a light's range in vacuum must not emit volumetric radiance");
	}

	void TestPointLightSecondaryBounce(bool bLowThroughput)
	{
		LocalLightScene scene({ MakeLightingFloor(),
			MakeLightingTriangle({ 4, 0, -12 }, { 4, 12, -12 }, { 4, 12, 12 },
				{ -1, 0, 0 }, { 0, 0, 1 }, { 0, 1, 0 }, glm::vec4(1)),
			MakeLightingTriangle({ 4, 0, -12 }, { 4, 12, 12 }, { 4, 0, 12 },
				{ -1, 0, 0 }, { 0, 0, 1 }, { 0, 1, 0 }, glm::vec4(1)) });
		if (bLowThroughput)
		{
			scene.m_materials[0] = MakeDiffuseFixtureMaterial(scene.m_allocator, glm::vec3(0.005f));
			scene.m_materials[0]->SetUniform("material.indexOfRefraction"_h, 1.0f);
		}
		auto light = MakePointLight({ 3, 4, 0 }, 4.5f);
		light.m_intensity = glm::vec3(4000);
		Raytracing::PathTracer tracer;
		Require(tracer.InitializeScene(scene.m_instances, scene.m_materials, { light }, false),
			"secondary point-light fixture must initialize");
		Raytracing::PathTracer::PreparedRaySample direct;
		Require(tracer.SamplePreparedSceneRay({ 0, 5, 0 }, { 0, -1, 0 }, 10, scene.m_params, 1, direct) && direct.m_bHit,
			"secondary point-light fixture must hit its first receiver");
		Require(glm::length(direct.m_radiance) <= 0.000001f,
			"first receiver outside the light radius must remain dark without a bounce");
		scene.m_params.m_maxBounces = 1;
		scene.m_params.m_rayBiasBase = 0.001f;
		const float threshold = bLowThroughput ? 0.000001f : 0.01f;
		float strongest = 0;
		for (uint32_t seed = 1; seed <= 2048; ++seed)
		{
			Raytracing::PathTracer::PreparedRaySample sample;
			Require(tracer.SamplePreparedSceneRay({ 0, 5, 0 }, { 0, -1, 0 }, 10, scene.m_params, seed, sample) && sample.m_bHit,
				"secondary point-light ray must sample the floor");
			const float contribution = glm::length(sample.m_radiance);
			Require(std::isfinite(contribution), "secondary radiance must remain finite");
			strongest = std::max(strongest, contribution);
			if (strongest > threshold) break;
		}
		Require(strongest > threshold,
			"finite-bounce GI must preserve indirect paths, including weak throughput");
	}
	void TestHdrEnvironmentImportanceDistribution()
	{
		constexpr uint32_t Width = 64u;
		constexpr uint32_t Height = 32u;
		constexpr uint32_t BrightX = 32u;
		constexpr uint32_t BrightY = 8u;
		TVector<glm::vec4> environment;
		environment.Resize(Width * Height);
		for (glm::vec4& pixel : environment)
		{
			pixel = glm::vec4(1.0f);
		}
		environment[BrightX + BrightY * Width] =
			glm::vec4(65504.0f, 65504.0f, 65504.0f, 1.0f);

		InspectablePathTracer pathTracer;
		pathTracer.SetRuntimeEnvironmentLinear(
			environment,
			glm::uvec2(Width, Height));
		Require(pathTracer.UsesEnvironmentImportance(),
			"a concentrated HDR environment must use a luminance-weighted "
			"direct-light distribution");

		TVector<glm::vec4> diffuseEnvironment;
		diffuseEnvironment.Resize(Width * Height);
		for (glm::vec4& pixel : diffuseEnvironment)
		{
			pixel = glm::vec4(0.0f, 16.0f, 0.0f, 1.0f);
		}
		pathTracer.SetRuntimeDiffuseEnvironmentLinear(
			diffuseEnvironment,
			glm::uvec2(Width, Height));
		Require(pathTracer.UsesEnvironmentImportance(),
			"a preconvolved diffuse environment must not replace the raw HDR "
			"importance distribution");
		const glm::vec3 directEnvironment =
			pathTracer.DirectEnvironmentRadiance(glm::vec3(1.0f, 0.0f, 0.0f));
		Require(glm::length(directEnvironment - glm::vec3(1.0f)) <= 0.0001f,
			"direct environment lighting must evaluate raw radiance instead of "
			"the preconvolved irradiance map");

		const glm::vec3 worldNormal(0.0f, 1.0f, 0.0f);
		double integratedPdf = 0.0;
		for (uint32_t y = 0u; y < Height; ++y)
		{
			const double theta0 = glm::pi<double>() *
				static_cast<double>(y) / static_cast<double>(Height);
			const double theta1 = glm::pi<double>() *
				static_cast<double>(y + 1u) / static_cast<double>(Height);
			const double pixelSolidAngle =
				2.0 * glm::pi<double>() / static_cast<double>(Width) *
				(std::cos(theta0) - std::cos(theta1));
			const float theta = glm::pi<float>() *
				(static_cast<float>(y) + 0.5f) /
				static_cast<float>(Height);
			for (uint32_t x = 0u; x < Width; ++x)
			{
				const float phi = -glm::pi<float>() +
					2.0f * glm::pi<float>() *
					(static_cast<float>(x) + 0.5f) /
					static_cast<float>(Width);
				const glm::vec3 direction(
					std::cos(phi) * std::sin(theta),
					std::cos(theta),
					std::sin(phi) * std::sin(theta));
				integratedPdf += pathTracer.EnvironmentPdf(
					worldNormal,
					direction) * pixelSolidAngle;
			}
		}
		Require(std::abs(integratedPdf - 1.0) <= 0.001,
			"the mixed HDR environment PDF must integrate to one; got " +
				std::to_string(integratedPdf));

		constexpr uint32_t SampleCount = 4096u;
		uint32_t randomState = 0x155155u;
		uint32_t brightSamples = 0u;
		for (uint32_t sampleIndex = 0u;
			sampleIndex < SampleCount;
			++sampleIndex)
		{
			glm::vec3 direction{};
			float pdf = 0.0f;
			Require(pathTracer.SampleEnvironment(
					worldNormal,
					randomState,
					direction,
					pdf) &&
				std::isfinite(pdf) && pdf > 0.0f,
				"HDR environment importance samples must have finite positive PDFs");
			const float queriedPdf = pathTracer.EnvironmentPdf(
				worldNormal,
				direction);
			Require(std::abs(pdf - queriedPdf) <=
					0.00001f * (std::max)(pdf, 1.0f),
				"sampled and queried HDR environment PDFs must agree");

			const float phi = std::atan2(direction.z, direction.x);
			const float theta = std::acos(glm::clamp(
				direction.y,
				-1.0f,
				1.0f));
			const uint32_t x = (std::min)(
				static_cast<uint32_t>(
					(phi + glm::pi<float>()) /
					(2.0f * glm::pi<float>()) * Width),
				Width - 1u);
			const uint32_t y = (std::min)(
				static_cast<uint32_t>(
					theta / glm::pi<float>() * Height),
				Height - 1u);
			brightSamples += x == BrightX && y == BrightY ? 1u : 0u;
		}
		Require(brightSamples > SampleCount / 3u,
			"HDR environment sampling must concentrate work on the bright texel "
			"instead of producing rare uniform-sampling fireflies; got " +
				std::to_string(brightSamples) + " of " +
				std::to_string(SampleCount));
	}

	void TestEnvironmentMissIsCountedOnce()
	{
		Memory::ObjectAllocatorPtr allocator =
			Memory::ObjectAllocatorPtr::Make(
				Memory::EAllocationPolicy::SharedMemory_MultiThreaded);
		const glm::vec3 baseColor(0.8f, 0.6f, 0.4f);
		TVector<MaterialPtr> materials;
		auto mirrorMaterial = MakeDiffuseFixtureMaterial(allocator, baseColor);
		mirrorMaterial->SetUniform("material.metallicFactor"_h, 1.0f);
		mirrorMaterial->SetUniform("material.roughnessFactor"_h, 0.0f);
		materials.Add(mirrorMaterial);

		Math::Triangle floor{};
		floor.m_vertices[0] = glm::vec3(-100.0f, 0.0f, -100.0f);
		floor.m_vertices[1] = glm::vec3(0.0f, 0.0f, 100.0f);
		floor.m_vertices[2] = glm::vec3(100.0f, 0.0f, -100.0f);
		floor.m_centroid =
			(floor.m_vertices[0] + floor.m_vertices[1] +
				floor.m_vertices[2]) / 3.0f;
		for (uint32_t vertexIndex = 0u; vertexIndex < 3u; ++vertexIndex)
		{
			floor.m_normals[vertexIndex] = glm::vec3(0.0f, 1.0f, 0.0f);
			floor.m_tangent[vertexIndex] = glm::vec3(1.0f, 0.0f, 0.0f);
			floor.m_bitangent[vertexIndex] = glm::vec3(0.0f, 0.0f, -1.0f);
			floor.m_colors[vertexIndex] = glm::vec4(1.0f);
		}

		auto triangles = TSharedPtr<TVector<Math::Triangle>>::Make();
		triangles->Add(floor);
		auto blas = TSharedPtr<Raytracing::BVH>::Make(1u);
		GlobalIlluminationLandscapeTestScene::BuildBakeBlas(
			*blas,
			*triangles);
		Math::AABB floorBounds;
		for (const glm::vec3& vertex : floor.m_vertices)
		{
			floorBounds.Extend(vertex);
		}

		Raytracing::PathTracer::TLASInstance floorInstance;
		floorInstance.m_triangles = triangles;
		floorInstance.m_blas = blas;
		floorInstance.m_worldBounds = floorBounds;
		floorInstance.m_worldMatrix = glm::mat4(1.0f);
		floorInstance.m_inverseWorldMatrix = glm::mat4(1.0f);
		floorInstance.m_materialBaseOffset = 0;
		TVector<Raytracing::PathTracer::TLASInstance> instances;
		instances.Add(std::move(floorInstance));

		Raytracing::PathTracer pathTracer;
		Require(
			pathTracer.InitializeScene(
				instances,
				materials,
				{},
				false),
			"the constant-environment fixture should initialize");
		const glm::vec3 environmentRadiance(0.25f, 0.20f, 0.15f);
		TVector<glm::vec4> environment;
		environment.Add(glm::vec4(environmentRadiance, 1.0f));
		pathTracer.SetRuntimeEnvironmentLinear(environment, glm::uvec2(1u));

		Raytracing::PathTracer::Params params{};
		params.m_numSamples = 256u;
		params.m_numAmbientSamples = 4096u;
		params.m_maxBounces = 0u;
		params.m_msaa = 1u;
		params.m_ambient = glm::vec3(0.0f);
		params.m_bRunTasksInline = true;
		params.m_bIncludeDirectLighting = false;
		params.m_bIncludeEnvironment = true;
		params.m_bIncludeEmissive = false;

		Raytracing::PathTracer::PreparedRaySample sample;
		Require(
			pathTracer.SamplePreparedSceneRay(
				glm::vec3(0.0f, 2.0f, 0.0f),
				glm::vec3(0.0f, -1.0f, 0.0f),
				4.0f,
				params,
				155u,
				sample) &&
			sample.m_bHit,
			"the constant-environment fixture ray should hit its receiver");

		Require(
			std::isfinite(sample.m_radiance.x) &&
			std::isfinite(sample.m_radiance.y) &&
			std::isfinite(sample.m_radiance.z) &&
			glm::all(glm::greaterThanEqual(
				sample.m_radiance,
				glm::vec3(0.0f))),
			"a sampled constant environment should stay finite and non-negative");
		Require(
			glm::length(sample.m_radiance) > 0.05f,
			"the mirror receiver should retain a visible environment contribution");

		// A passive perfect conductor under a constant environment cannot return
		// more radiance than that environment. Adding the importance-sampled miss
		// to both the MIS ambient and recursive estimators violates this bound.
		const glm::vec3 energyCeiling = environmentRadiance * 1.05f;
		Require(
			glm::all(glm::lessThanEqual(
				sample.m_radiance,
				energyCeiling)),
			"an environment miss must enter only the MIS estimator; radiance " +
				std::to_string(sample.m_radiance.x) + ", " +
				std::to_string(sample.m_radiance.y) + ", " +
				std::to_string(sample.m_radiance.z) + " exceeds ceiling " +
				std::to_string(energyCeiling.x) + ", " +
				std::to_string(energyCeiling.y) + ", " +
				std::to_string(energyCeiling.z));

		constexpr float HdrScale = 128.0f;
		TVector<glm::vec4> hdrEnvironment;
		hdrEnvironment.Add(glm::vec4(
			environmentRadiance * HdrScale,
			1.0f));
		pathTracer.SetRuntimeEnvironmentLinear(
			hdrEnvironment,
			glm::uvec2(1u));
		Raytracing::PathTracer::PreparedRaySample hdrSample;
		Require(
			pathTracer.SamplePreparedSceneRay(
				glm::vec3(0.0f, 2.0f, 0.0f),
				glm::vec3(0.0f, -1.0f, 0.0f),
				4.0f,
				params,
				155u,
				hdrSample) &&
			hdrSample.m_bHit,
			"the HDR constant-environment fixture ray should hit its receiver");
		const glm::vec3 expectedHdrRadiance = sample.m_radiance * HdrScale;
		Require(
			glm::length(hdrSample.m_radiance - expectedHdrRadiance) <=
				0.001f * (std::max)(
					glm::length(expectedHdrRadiance),
					1.0f) &&
			(std::max)({
				hdrSample.m_radiance.x,
				hdrSample.m_radiance.y,
				hdrSample.m_radiance.z }) > 10.0f,
			"environment transport must stay linear above the legacy LDR clamp; "
			"expected " +
				std::to_string(expectedHdrRadiance.x) + ", " +
				std::to_string(expectedHdrRadiance.y) + ", " +
				std::to_string(expectedHdrRadiance.z) + " but got " +
				std::to_string(hdrSample.m_radiance.x) + ", " +
				std::to_string(hdrSample.m_radiance.y) + ", " +
				std::to_string(hdrSample.m_radiance.z));

		TVector<MaterialPtr> diffuseMaterials;
		diffuseMaterials.Add(MakeDiffuseFixtureMaterial(
			allocator,
			glm::vec3(1.0f)));
		Raytracing::PathTracer openSkyPathTracer;
		Require(
			openSkyPathTracer.InitializeScene(
				instances,
				diffuseMaterials,
				{},
				false),
			"the open-sky diffuse fixture should initialize");
		openSkyPathTracer.SetRuntimeEnvironmentLinear(
			environment,
			glm::uvec2(1u));

		auto coveredTriangles =
			TSharedPtr<TVector<Math::Triangle>>::Make();
		coveredTriangles->Add(floor);
		const glm::vec3 roofVertices[] = {
			glm::vec3(-1000.0f, 1.0f, -1000.0f),
			glm::vec3(1000.0f, 1.0f, -1000.0f),
			glm::vec3(1000.0f, 1.0f, 1000.0f),
			glm::vec3(-1000.0f, 1.0f, 1000.0f)
		};
		for (uint32_t triangleIndex = 0u;
			triangleIndex < 2u;
			++triangleIndex)
		{
			Math::Triangle roof{};
			const uint32_t indices[2][3] = {
				{ 0u, 1u, 2u },
				{ 0u, 2u, 3u }
			};
			for (uint32_t vertexIndex = 0u;
				vertexIndex < 3u;
				++vertexIndex)
			{
				roof.m_vertices[vertexIndex] =
					roofVertices[indices[triangleIndex][vertexIndex]];
				roof.m_normals[vertexIndex] =
					glm::vec3(0.0f, -1.0f, 0.0f);
				roof.m_tangent[vertexIndex] =
					glm::vec3(1.0f, 0.0f, 0.0f);
				roof.m_bitangent[vertexIndex] =
					glm::vec3(0.0f, 0.0f, 1.0f);
			}
			roof.m_centroid =
				(roof.m_vertices[0] + roof.m_vertices[1] +
					roof.m_vertices[2]) / 3.0f;
			coveredTriangles->Add(std::move(roof));
		}
		auto coveredBlas = TSharedPtr<Raytracing::BVH>::Make(
			static_cast<uint32_t>(coveredTriangles->Num()));
		GlobalIlluminationLandscapeTestScene::BuildBakeBlas(
			*coveredBlas,
			*coveredTriangles);
		Math::AABB coveredBounds;
		for (const Math::Triangle& triangle : *coveredTriangles)
		{
			for (const glm::vec3& vertex : triangle.m_vertices)
			{
				coveredBounds.Extend(vertex);
			}
		}
		Raytracing::PathTracer::TLASInstance coveredInstance;
		coveredInstance.m_triangles = coveredTriangles;
		coveredInstance.m_blas = coveredBlas;
		coveredInstance.m_worldBounds = coveredBounds;
		coveredInstance.m_worldMatrix = glm::mat4(1.0f);
		coveredInstance.m_inverseWorldMatrix = glm::mat4(1.0f);
		coveredInstance.m_materialBaseOffset = 0;
		TVector<Raytracing::PathTracer::TLASInstance> coveredInstances;
		coveredInstances.Add(std::move(coveredInstance));
		Raytracing::PathTracer coveredSkyPathTracer;
		Require(
			coveredSkyPathTracer.InitializeScene(
				coveredInstances,
				diffuseMaterials,
				{},
				false),
			"the covered-sky diffuse fixture should initialize");
		coveredSkyPathTracer.SetRuntimeEnvironmentLinear(
			environment,
			glm::uvec2(1u));

		Raytracing::PathTracer::Params skyShadowParams = params;
		skyShadowParams.m_numSamples = 256u;
		skyShadowParams.m_numAmbientSamples = 4096u;
		const auto sampleSkyReceiver = [&skyShadowParams](
			const Raytracing::PathTracer& tracer)
		{
			Raytracing::PathTracer::PreparedRaySample result;
			Require(
				tracer.SamplePreparedSceneRay(
					glm::vec3(0.0f, 0.5f, 0.0f),
					glm::vec3(0.0f, -1.0f, 0.0f),
					2.0f,
					skyShadowParams,
					0x5a17u,
					result) &&
				result.m_bHit,
				"the sky-shadow fixture ray should hit its receiver");
			return result.m_radiance;
		};
		const glm::vec3 openSkyRadiance =
			sampleSkyReceiver(openSkyPathTracer);
		const glm::vec3 coveredSkyRadiance =
			sampleSkyReceiver(coveredSkyPathTracer);
		const glm::vec3 roughDiffuseEnergyCeiling =
			environmentRadiance * 1.05f;
		Require(
			glm::all(glm::lessThanEqual(
				openSkyRadiance,
				roughDiffuseEnergyCeiling)),
			"a passive rough dielectric under a constant environment must not "
			"gain energy from rejected BSDF directions; radiance " +
				std::to_string(openSkyRadiance.x) + ", " +
				std::to_string(openSkyRadiance.y) + ", " +
				std::to_string(openSkyRadiance.z) + " exceeds ceiling " +
				std::to_string(roughDiffuseEnergyCeiling.x) + ", " +
				std::to_string(roughDiffuseEnergyCeiling.y) + ", " +
				std::to_string(roughDiffuseEnergyCeiling.z));
		Require(
			glm::length(openSkyRadiance) > 0.01f &&
			glm::length(coveredSkyRadiance) <=
				glm::length(openSkyRadiance) * 0.001f,
			"bake geometry must occlude the environment instead of leaking "
			"through the sky estimator");

		TVector<MaterialPtr> seededMaterials;
		seededMaterials.Add(MakeDiffuseFixtureMaterial(allocator, baseColor));
		Raytracing::PathTracer seededPathTracer;
		Require(
			seededPathTracer.InitializeScene(
				instances,
				seededMaterials,
				{},
				false),
			"the seeded bake-ray fixture should initialize");
		seededPathTracer.SetRuntimeEnvironmentLinear(
			environment,
			glm::uvec2(1u));
		Raytracing::PathTracer::Params seededParams = params;
		seededParams.m_numSamples = 8u;
		seededParams.m_numAmbientSamples = 8u;
		Raytracing::PathTracer::PreparedRaySample seededReference;
		Require(
			seededPathTracer.SamplePreparedSceneRay(
				glm::vec3(0.0f, 2.0f, 0.0f),
				glm::vec3(0.0f, -1.0f, 0.0f),
				4.0f,
				seededParams,
				0x12345678u,
				seededReference) &&
			seededReference.m_bHit,
			"the seeded bake ray should hit its receiver");
		for (uint32_t repetition = 0u; repetition < 16u; ++repetition)
		{
			Raytracing::PathTracer::PreparedRaySample repeated;
			Require(
				seededPathTracer.SamplePreparedSceneRay(
					glm::vec3(0.0f, 2.0f, 0.0f),
					glm::vec3(0.0f, -1.0f, 0.0f),
					4.0f,
					seededParams,
					0x12345678u,
					repeated) &&
				HasSameVectorBits(
					repeated.m_radiance,
					seededReference.m_radiance),
				"a prepared GI bake ray must derive every material-lobe decision from its explicit random seed");
		}
	}

	void TestEmissiveTrianglesIlluminateProbeReceivers()
	{
		Memory::ObjectAllocatorPtr allocator =
			Memory::ObjectAllocatorPtr::Make(
				Memory::EAllocationPolicy::SharedMemory_MultiThreaded);
		TVector<MaterialPtr> materials;
		materials.Add(MakeDiffuseFixtureMaterial(
			allocator,
			glm::vec3(1.0f)));
		auto emitterMaterial = MakeDiffuseFixtureMaterial(
			allocator,
			glm::vec3(1.0f));
		emitterMaterial->SetUniform(
			"material.emissiveFactor"_h,
			glm::vec4(20.0f, 4.0f, 1.0f, 0.0f));
		materials.Add(std::move(emitterMaterial));

		auto triangles = TSharedPtr<TVector<Math::Triangle>>::Make();
		Math::Triangle receiver{};
		receiver.m_vertices[0] = glm::vec3(-5.0f, 0.0f, -5.0f);
		receiver.m_vertices[1] = glm::vec3(0.0f, 0.0f, 5.0f);
		receiver.m_vertices[2] = glm::vec3(5.0f, 0.0f, -5.0f);
		receiver.m_centroid =
			(receiver.m_vertices[0] + receiver.m_vertices[1] +
				receiver.m_vertices[2]) / 3.0f;
		for (uint32_t vertexIndex = 0u; vertexIndex < 3u; ++vertexIndex)
		{
			receiver.m_normals[vertexIndex] = glm::vec3(0.0f, 1.0f, 0.0f);
			receiver.m_tangent[vertexIndex] = glm::vec3(1.0f, 0.0f, 0.0f);
			receiver.m_bitangent[vertexIndex] = glm::vec3(0.0f, 0.0f, 1.0f);
			receiver.m_colors[vertexIndex] = glm::vec4(1.0f);
		}
		triangles->Add(receiver);

		Math::Triangle emitter{};
		emitter.m_vertices[0] = glm::vec3(0.5f, 2.0f, -0.5f);
		emitter.m_vertices[1] = glm::vec3(1.5f, 2.0f, -0.5f);
		emitter.m_vertices[2] = glm::vec3(1.0f, 2.0f, 0.5f);
		emitter.m_centroid =
			(emitter.m_vertices[0] + emitter.m_vertices[1] +
				emitter.m_vertices[2]) / 3.0f;
		emitter.m_materialIndex = 1u;
		for (uint32_t vertexIndex = 0u; vertexIndex < 3u; ++vertexIndex)
		{
			emitter.m_normals[vertexIndex] = glm::vec3(0.0f, -1.0f, 0.0f);
			emitter.m_tangent[vertexIndex] = glm::vec3(1.0f, 0.0f, 0.0f);
			emitter.m_bitangent[vertexIndex] = glm::vec3(0.0f, 0.0f, -1.0f);
			emitter.m_colors[vertexIndex] = glm::vec4(1.0f);
		}
		triangles->Add(emitter);

		auto blas = TSharedPtr<Raytracing::BVH>::Make(
			static_cast<uint32_t>(triangles->Num()));
		GlobalIlluminationLandscapeTestScene::BuildBakeBlas(
			*blas,
			*triangles);
		Math::AABB bounds;
		for (const Math::Triangle& triangle : *triangles)
		{
			for (const glm::vec3& vertex : triangle.m_vertices)
			{
				bounds.Extend(vertex);
			}
		}
		Raytracing::PathTracer::TLASInstance instance;
		instance.m_triangles = triangles;
		instance.m_blas = blas;
		instance.m_worldBounds = bounds;
		instance.m_worldMatrix = glm::mat4(1.0f);
		instance.m_inverseWorldMatrix = glm::mat4(1.0f);
		instance.m_materialBaseOffset = 0;
		TVector<Raytracing::PathTracer::TLASInstance> instances;
		instances.Add(std::move(instance));

		Raytracing::PathTracer pathTracer;
		Require(pathTracer.InitializeScene(
				instances,
				materials,
				{},
				false),
			"the emissive area-light fixture must initialize");
		const auto& preparationStats =
			pathTracer.GetLastScenePreparationStats();
		Require(
			preparationStats.m_triangleCount == 2u &&
			preparationStats.m_emissiveTriangleCount == 1u &&
			preparationStats.m_emissiveSamplingWeight > 0.0,
			"scene preparation must register the authored emissive triangle "
			"as an importance-sampled area light");

		Raytracing::PathTracer::Params params{};
		params.m_numSamples = 1u;
		params.m_numAmbientSamples = 1u;
		params.m_maxBounces = 0u;
		params.m_msaa = 1u;
		params.m_bRunTasksInline = true;
		params.m_bIncludeDirectLighting = false;
		params.m_bIncludeEnvironment = false;
		params.m_bIncludeEmissive = false;
		Raytracing::PathTracer::PreparedRaySample disabled;
		Require(pathTracer.SamplePreparedSceneRay(
				glm::vec3(0.0f, 1.0f, 0.0f),
				glm::vec3(0.0f, -1.0f, 0.0f),
				10.0f,
				params,
				155u,
				disabled) && disabled.m_bHit,
			"the emissive area-light fixture must hit its receiver");
		Require(glm::length(disabled.m_radiance) <= 0.000001f,
			"disabled emissive baking must leave the receiver dark");

		params.m_bIncludeEmissive = true;
		Raytracing::PathTracer::PreparedRaySample enabled;
		Require(pathTracer.SamplePreparedSceneRay(
				glm::vec3(0.0f, 1.0f, 0.0f),
				glm::vec3(0.0f, -1.0f, 0.0f),
				10.0f,
				params,
				155u,
				enabled) && enabled.m_bHit,
			"the emissive area-light fixture must resample its receiver");
		Require(
			enabled.m_radiance.r > 0.1f &&
				enabled.m_radiance.r > enabled.m_radiance.g &&
				enabled.m_radiance.g > enabled.m_radiance.b,
			"a small emissive triangle must illuminate a diffuse GI receiver with authored HDR color");

		GIProbesSceneSnapshot scene;
		scene.m_instances = instances;
		auto incomplete = instances[0];
		incomplete.m_materialBaseOffset = 1;
		scene.m_instances.Add(std::move(incomplete));
		scene.m_materials = Raytracing::PathTracer::CaptureMaterials(materials);
		scene.m_worldBounds = bounds;
		scene.m_geometryHash = 1;
		scene.m_lightingHash = 1;
		GIProbesBakeSettings settings;
		settings.m_bounceCount = 1;
		settings.m_bIncludeDirectLighting = false;
		settings.m_bIncludeSky = false;
		GIProbesPreparedScene lit, dark;
		std::string diagnostic;
		Require(PrepareGIProbesScene(scene, settings, nullptr, lit, diagnostic), diagnostic);
		auto sampleReceiver = [&](const GIProbesPreparedScene& prepared)
		{
			GIProbeBakeRaySample result;
			Require(prepared.m_sampler->Sample(glm::vec3(0, 1, 0), glm::vec3(0, -1, 0),
				10, 155, result, diagnostic), diagnostic);
			return result.m_radiance;
		};
		const auto litReceiver = sampleReceiver(lit);
		Require(glm::length(litReceiver) > 0.1f, "the GI sampler must receive indirect emitter light");
		Require(lit.m_sampler->GetLastScenePreparationStats().m_skippedInstanceCount == 1,
			"one partially unresolved instance must be excluded from the traced geometry");
		auto intensified = TSharedPtr<Raytracing::PathTracer::MaterialSnapshot>::Make(*scene.m_materials[1]);
		intensified->m_parameters.m_emissiveFactor *= 2;
		++intensified->m_contentRevision;
		scene.m_materials[1] = intensified;
		++scene.m_lightingHash;
		GIProbesPreparedScene brighter;
		Require(PrepareGIProbesScene(scene, settings, nullptr, brighter, diagnostic, {}, {}, &lit), diagnostic);
		Require(brighter.m_sampler->GetLastScenePreparationStats().m_emissiveTriangleCount == 1 &&
			glm::length(sampleReceiver(brighter) - litReceiver * 2.0f) < 0.00001f,
			"emitter refresh must not add light from an instance excluded during geometry preparation");
		auto extinguished = TSharedPtr<Raytracing::PathTracer::MaterialSnapshot>::Make(*scene.m_materials[1]);
		extinguished->m_parameters.m_emissiveFactor = glm::vec3(0);
		++extinguished->m_contentRevision;
		scene.m_materials[1] = extinguished;
		++scene.m_lightingHash;
		Require(PrepareGIProbesScene(scene, settings, nullptr, dark, diagnostic, {}, {}, &brighter), diagnostic);
		Require(glm::length(sampleReceiver(dark)) < 0.000001f && sampleReceiver(lit) == litReceiver &&
			dark.m_sampler->GetLastScenePreparationStats().m_emissiveTriangleCount == 0,
			"extinguishing an emitter must rebuild its distribution without darkening the previous receiver");
	}

	void TestSpatiallyCoherentProbeScattering()
	{
		LocalLightScene scene({ MakeLightingFloor() });
		scene.m_materials[0]->SetUniform("material.metallicFactor"_h, 0.7f);
		scene.m_materials[0]->SetUniform("material.roughnessFactor"_h, 0.25f);
		GIProbeTraceRequest request;
		request.m_settings.m_bounceCount = 1;
		request.m_settings.m_bIncludeEmissive = false;
		request.m_settings.m_bIncludeDirectLighting = false;
		request.m_settings.m_maxRayDistance = 30;
		Raytracing::GIProbesPathTracer sampler;
		Require(sampler.Initialize(scene.m_instances, scene.m_materials, {}, request.m_settings, glm::vec3(1)),
			"uniformly lit floor fixture");
		GIProbe reference;
		std::string diagnostic;
		for (uint32_t index = 0; index < 5; ++index)
		{
			GIProbeIrradianceAccumulator accumulated;
			Require(AccumulateGIProbeIrradianceRange(request, sampler, { index * 0.25f, 1, 0 }, index,
				0, 128, 128, accumulated, diagnostic), diagnostic);
			GIProbe probe;
			Require(ResolveGIProbeIrradiance(accumulated, probe, diagnostic), diagnostic);
			if (index == 0)
			{
				reference = probe;
			}
			for (uint32_t coefficient = 0; coefficient < GIProbeSphericalHarmonicsCoefficientCount; ++coefficient)
			{
				Require(glm::length(probe.m_irradiance[coefficient] - reference.m_irradiance[coefficient]) < 0.00001f,
					"translating a probe over a uniform floor must not create spatial noise in indirect light");
			}
		}
	}

	void TestAlphaCoverageEnvironmentMIS()
	{
		auto cover = MakeLightingTriangle({ -10000, 2, -10000 }, { 10000, 2, -10000 }, { 0, 2, 10000 },
			{ 0, -1, 0 }, { 1, 0, 0 }, { 0, 0, 1 }, glm::vec4(1));
		cover.m_materialIndex = 1;
		LocalLightScene scene({ MakeLightingFloor(), cover });
		scene.m_materials[0]->SetUniform("material.indexOfRefraction"_h, 1.0f);
		auto mask = MakeDiffuseFixtureMaterial(scene.m_allocator, glm::vec3(0));
		mask->SetUniform("material.baseColorFactor"_h, glm::vec4(0, 0, 0, 0.5f));
		mask->SetUniform("material.metallicFactor"_h, 1.0f);
		mask->SetRenderState(RHI::RenderState(true, false, 0.0f, false,
			RHI::ECullMode::None, RHI::EBlendMode::AlphaBlending));
		scene.m_materials.Add(mask);
		scene.m_params.m_ambient = glm::vec3(1);
		scene.m_params.m_bIncludeEnvironment = true;
		scene.m_params.m_bIncludeDirectLighting = false;
		Raytracing::PathTracer tracer;
		Require(tracer.InitializeScene(scene.m_instances, scene.m_materials, {}, false), "covered floor fixture");
		for (uint32_t bounces : { 0u, 1u })
		{
			scene.m_params.m_maxBounces = bounces;
			glm::vec3 mean(0);
			for (uint32_t index = 0; index < 512; ++index)
			{
				Raytracing::PathTracer::PreparedRaySample sample;
				Require(tracer.SamplePreparedSceneRay({ 0, 1, 0 }, { 0, -1, 0 }, 10,
					scene.m_params, index, sample), "covered floor ray");
				mean += sample.m_radiance / 512.0f;
			}
			Require(glm::length(mean - glm::vec3(0.4f)) < 0.025f,
				"a half-covered unit sky must light the 0.8 Lambert receiver once; bounces=" +
				std::to_string(bounces) + ", radiance=" + std::to_string(mean.x));
		}
	}

	void TestGlossyEmissionSampling()
	{
		auto emitter = MakeLightingBlocker(2.0f);
		emitter.m_materialIndex = 1;
		LocalLightScene scene({ MakeLightingFloor(), emitter });
		scene.m_materials[0]->SetUniform("material.baseColorFactor"_h, glm::vec4(1));
		scene.m_materials[0]->SetUniform("material.metallicFactor"_h, 1.0f);
		scene.m_materials[0]->SetUniform("material.roughnessFactor"_h, 0.08f);
		auto light = MakeDiffuseFixtureMaterial(scene.m_allocator, glm::vec3(0));
		light->SetUniform("material.emissiveFactor"_h, glm::vec4(20, 4, 1, 0));
		scene.m_materials.Add(light);
		scene.m_params.m_bIncludeDirectLighting = false;
		scene.m_params.m_bIncludeEmissive = true;
		scene.m_params.m_maxBounces = 1;
		Raytracing::PathTracer tracer;
		Require(tracer.InitializeScene(scene.m_instances, scene.m_materials, {}, false), "glossy emitter fixture");
		for (uint32_t batch = 0; batch < 8; ++batch)
		{
			scene.m_params.m_maxBounces = batch < 4 ? 0 : 1;
			scene.m_params.m_numSamples = batch % 4 < 2 ? 1 : 4;
			glm::vec3 mean(0);
			for (uint32_t index = 0; index < 128; ++index)
			{
				Raytracing::PathTracer::PreparedRaySample sample;
				Require(tracer.SamplePreparedSceneRay({ 0, 1, 0 }, { 0, -1, 0 }, 10,
					scene.m_params, batch * 128 + index, sample), "glossy receiver ray");
				mean += sample.m_radiance / 128.0f;
			}
			// A white near-mirror facing a broad source retains nearly all its radiance.
			Require(glm::length(mean - glm::vec3(20, 4, 1)) < 2.0f,
				"128 glossy samples must preserve broad-source energy without rare emitter spikes");
		}
	}

	void TestPrimaryEmissionProbeSampling()
	{
		const auto emitter = MakeLightingTriangle({ 0.9f, 2, -0.1f }, { 1.1f, 2, -0.1f }, { 1, 2, 0.1f },
			{ 0, -1, 0 }, { 1, 0, 0 }, { 0, 0, 1 }, glm::vec4(1));
		LocalLightScene scene({ emitter });
		const glm::vec3 emission(2000, 400, 100);
		scene.m_materials[0]->SetUniform("material.emissiveFactor"_h, glm::vec4(emission, 0));
		GIProbeTraceRequest request;
		request.m_settings.m_bounceCount = 0;
		request.m_settings.m_bIncludeSky = false;
		request.m_settings.m_bIncludeDirectLighting = false;
		Raytracing::GIProbesPathTracer sampler;
		Require(sampler.Initialize(scene.m_instances, scene.m_materials, {}, request.m_settings),
			"the small primary emitter must initialize");

		// Independent area quadrature for the constant SH coefficient of the emitter.
		const glm::vec3 origin(0, 1, 0);
		const float area = glm::length(glm::cross(emitter.m_vertices[1] - emitter.m_vertices[0],
			emitter.m_vertices[2] - emitter.m_vertices[0])) * 0.5f;
		double solidAngle = 0;
		constexpr uint32_t Resolution = 64;
		for (uint32_t y = 0; y < Resolution; ++y)
		{
			for (uint32_t x = 0; x < Resolution; ++x)
			{
				const float u = std::sqrt((x + 0.5f) / Resolution);
				const float v = (y + 0.5f) / Resolution;
				const glm::vec3 delta = emitter.m_vertices[0] * (1 - u) +
					emitter.m_vertices[1] * (u * (1 - v)) + emitter.m_vertices[2] * (u * v) - origin;
				const float distance = glm::length(delta);
				solidAngle += area * delta.y / (distance * distance * distance);
			}
		}
		const glm::vec3 expected = emission * static_cast<float>(solidAngle / (Resolution * Resolution) * 0.2820947918);
		std::string diagnostic;
		for (uint32_t seed = 0; seed < 8; ++seed)
		{
			request.m_settings.m_randomSeed = seed;
			GIProbeIrradianceAccumulator accumulated;
			Require(AccumulateGIProbeIrradianceRange(request, sampler, origin, seed, 0, 128, 128,
				accumulated, diagnostic), diagnostic);
			GIProbe probe;
			Require(ResolveGIProbeIrradiance(accumulated, probe, diagnostic), diagnostic);
			Require(glm::length(probe.m_irradiance[0] - expected) < glm::length(expected) * 0.03f,
				"128 probe samples must resolve a small emitter without missed light or double counting");
			GIProbeIrradianceAccumulator progressive;
			for (uint32_t begin = 0; begin < 128; begin += 16)
			{
				Require(AccumulateGIProbeIrradianceRange(request, sampler, origin, seed, begin, 16, 128,
					progressive, diagnostic), diagnostic);
			}
			Require(progressive.m_weightedCoefficients == accumulated.m_weightedCoefficients,
				"progressive emitter batches must match the uninterrupted probe integral");
		}

		GIProbeBakeRaySample visible;
		Require(sampler.Sample(origin, glm::normalize(emitter.m_centroid - origin), 10, 1, visible, diagnostic), diagnostic);
		Require(glm::length(visible.m_radiance - emission) < 0.001f,
			"ordinary reflection rays must retain directly visible emission");
		glm::vec3 direction;
		Require(sampler.SampleEmission(origin, 0.5f, 1, direction) == glm::vec3(0),
			"probe emission must respect the maximum trace distance");
		request.m_settings.m_bIncludeEmissive = false;
		Require(sampler.Initialize(scene.m_instances, scene.m_materials, {}, request.m_settings), "disabled emitter setup");
		Require(sampler.SampleEmission(origin, 10, 1, direction) == glm::vec3(0),
			"disabled emission must not enter the explicit probe estimator");

		auto blocker = MakeLightingBlocker(1.5f);
		blocker.m_materialIndex = 1;
		LocalLightScene occluded({ emitter, blocker });
		occluded.m_materials[0]->SetUniform("material.emissiveFactor"_h, glm::vec4(emission, 0));
		occluded.m_materials.Add(MakeDiffuseFixtureMaterial(occluded.m_allocator, glm::vec3(0.8f)));
		request.m_settings.m_bIncludeEmissive = true;
		Require(sampler.Initialize(occluded.m_instances, occluded.m_materials, {}, request.m_settings), "occluded emitter setup");
		for (uint32_t seed = 0; seed < 32; ++seed)
		{
			Require(sampler.SampleEmission(origin, 10, seed, direction) == glm::vec3(0),
				"explicit emitter samples must not leak through an opaque blocker");
		}
	}

	void TestNearbyEmissionProbeSampling()
	{
		const auto emitter = MakeLightingBlocker(0.05f);
		LocalLightScene scene({ emitter });
		const glm::vec3 emission(20, 4, 1);
		scene.m_materials[0]->SetUniform("material.baseColorFactor"_h, glm::vec4(0, 0, 0, 1));
		scene.m_materials[0]->SetUniform("material.metallicFactor"_h, 1.0f);
		scene.m_materials[0]->SetUniform("material.emissiveFactor"_h, glm::vec4(emission, 0));
		GIProbeTraceRequest request;
		request.m_settings.m_bounceCount = 0;
		request.m_settings.m_bIncludeSky = false;
		request.m_settings.m_bIncludeDirectLighting = false;
		Raytracing::GIProbesPathTracer sampler;
		// Analytic solid angle of the triangle as seen from the probe at the origin.
		const glm::dvec3 a(emitter.m_vertices[0]), b(emitter.m_vertices[1]), c(emitter.m_vertices[2]);
		const double solidAngle = 2 * std::atan2(std::abs(glm::dot(a, glm::cross(b, c))),
			glm::length(a) * glm::length(b) * glm::length(c) + glm::dot(a, b) * glm::length(c) +
			glm::dot(b, c) * glm::length(a) + glm::dot(c, a) * glm::length(b));
		std::string diagnostic;
		for (bool bIncludeSky : { false, true })
		{
			request.m_settings.m_bIncludeSky = bIncludeSky;
			Require(sampler.Initialize(scene.m_instances, scene.m_materials, {}, request.m_settings),
				"nearby emitter fixture");
			const glm::vec3 sky = bIncludeSky ? glm::vec3(0.2f, 0.5f, 1.0f) : glm::vec3(0);
			if (bIncludeSky)
			{
				TVector<glm::vec4> pixels;
				for (uint32_t pixel = 0; pixel < 128; ++pixel)
				{
					pixels.Add(glm::vec4(sky, 1));
				}
				sampler.SetEnvironmentLinear(pixels, { 16, 8 });
			}
			const glm::vec3 expected = (emission * static_cast<float>(solidAngle) +
				sky * static_cast<float>(4 * glm::pi<double>() - solidAngle)) * 0.2820947918f;
			for (uint32_t seed = 0; seed < 8; ++seed)
			{
				request.m_settings.m_randomSeed = seed;
				GIProbeIrradianceAccumulator accumulated;
				Require(AccumulateGIProbeIrradianceRange(request, sampler, glm::vec3(0), seed, 0, 128, 128,
					accumulated, diagnostic), diagnostic);
				GIProbe probe;
				Require(ResolveGIProbeIrradiance(accumulated, probe, diagnostic), diagnostic);
				Require(glm::length(probe.m_irradiance[0] - expected) < glm::length(expected) * 0.08f,
					"nearby emission and HDR sky sampling must preserve energy without rare spikes");
			}
		}
	}

	void TestCpuAlphaCutoutTraversal()
	{
		Memory::ObjectAllocatorPtr allocator =
			Memory::ObjectAllocatorPtr::Make(
				Memory::EAllocationPolicy::SharedMemory_MultiThreaded);
		auto cutoutTexture = TObjectPtr<CpuTextureFixture>::Make(
			allocator,
			FileId::Invalid);
		cutoutTexture->SetPixel(glm::u8vec4(255u, 255u, 255u, 0u));

		auto cutoutMaterial = MakeDiffuseFixtureMaterial(
			allocator,
			glm::vec3(1.0f));
		cutoutMaterial->SetSampler("baseColorSampler"_h, cutoutTexture);
		cutoutMaterial->SetUniform("material.alphaCutoff"_h, 0.5f);
		cutoutMaterial->SetRenderState(RHI::RenderState(
			true,
			true,
			0.0f,
			true,
			RHI::ECullMode::Back,
			RHI::EBlendMode::None));

		TVector<MaterialPtr> materials;
		materials.Add(std::move(cutoutMaterial));
		materials.Add(MakeDiffuseFixtureMaterial(
			allocator,
			glm::vec3(1.0f)));

		const auto makeTriangle = [](float y, uint8_t materialIndex)
		{
			Math::Triangle triangle{};
			triangle.m_vertices[0] = glm::vec3(-2.0f, y, -2.0f);
			triangle.m_vertices[1] = glm::vec3(0.0f, y, 2.0f);
			triangle.m_vertices[2] = glm::vec3(2.0f, y, -2.0f);
			triangle.m_centroid =
				(triangle.m_vertices[0] + triangle.m_vertices[1] +
					triangle.m_vertices[2]) / 3.0f;
			triangle.m_materialIndex = materialIndex;
			for (uint32_t vertexIndex = 0u; vertexIndex < 3u;
				++vertexIndex)
			{
				triangle.m_normals[vertexIndex] =
					glm::vec3(0.0f, 1.0f, 0.0f);
				triangle.m_tangent[vertexIndex] =
					glm::vec3(1.0f, 0.0f, 0.0f);
				triangle.m_bitangent[vertexIndex] =
					glm::vec3(0.0f, 0.0f, 1.0f);
				triangle.m_colors[vertexIndex] = glm::vec4(1.0f);
			}
			return triangle;
		};

		auto triangles = TSharedPtr<TVector<Math::Triangle>>::Make();
		triangles->Add(makeTriangle(1.0f, 0u));
		triangles->Add(makeTriangle(0.0f, 1u));
		auto blas = TSharedPtr<Raytracing::BVH>::Make(2u);
		GlobalIlluminationLandscapeTestScene::BuildBakeBlas(
			*blas,
			*triangles);
		Math::AABB bounds;
		for (const Math::Triangle& triangle : *triangles)
		{
			for (const glm::vec3& vertex : triangle.m_vertices)
			{
				bounds.Extend(vertex);
			}
		}

		Raytracing::PathTracer::TLASInstance instance;
		instance.m_triangles = triangles;
		instance.m_blas = blas;
		instance.m_worldBounds = bounds;
		instance.m_worldMatrix = glm::mat4(1.0f);
		instance.m_inverseWorldMatrix = glm::mat4(1.0f);
		instance.m_materialBaseOffset = 0;
		TVector<Raytracing::PathTracer::TLASInstance> instances;
		instances.Add(std::move(instance));

		Raytracing::PathTracer pathTracer;
		Require(pathTracer.InitializeScene(
				instances,
				materials,
				{},
				false),
			"the alpha-cutout traversal fixture must initialize");
		Raytracing::PathTracer::PreparedRaySample visibility;
		Require(
			pathTracer.SamplePreparedSceneVisibility(
				glm::vec3(0.0f, 2.0f, 0.0f),
				glm::vec3(0.0f, -1.0f, 0.0f),
				4.0f,
				visibility) &&
			visibility.m_bHit &&
			IsNear(visibility.m_distance, 2.0f, 0.0002f),
			"a transparent masked texel must not occlude bake, shadow, or "
			"probe-visibility rays before the opaque surface behind it");
	}

	void TestAlphaBlendDirectLightTransmittance()
	{
		Memory::ObjectAllocatorPtr allocator =
			Memory::ObjectAllocatorPtr::Make(
				Memory::EAllocationPolicy::SharedMemory_MultiThreaded);
		TVector<MaterialPtr> materials;
		for (const float alpha : { 0.25f, 0.5f })
		{
			auto material = MakeDiffuseFixtureMaterial(
				allocator,
				glm::vec3(1.0f));
			material->SetUniform(
				"material.baseColorFactor"_h,
				glm::vec4(1.0f, 1.0f, 1.0f, alpha));
			material->SetRenderState(RHI::RenderState(
				true,
				false,
				0.0f,
				false,
				RHI::ECullMode::Back,
				RHI::EBlendMode::AlphaBlending));
			materials.Add(std::move(material));
		}
		materials.Add(MakeDiffuseFixtureMaterial(
			allocator,
			glm::vec3(1.0f)));

		const auto makeTriangle = [](float y, uint8_t materialIndex)
		{
			Math::Triangle triangle{};
			triangle.m_vertices[0] = glm::vec3(-2.0f, y, -2.0f);
			triangle.m_vertices[1] = glm::vec3(0.0f, y, 2.0f);
			triangle.m_vertices[2] = glm::vec3(2.0f, y, -2.0f);
			triangle.m_centroid =
				(triangle.m_vertices[0] + triangle.m_vertices[1] +
					triangle.m_vertices[2]) / 3.0f;
			triangle.m_materialIndex = materialIndex;
			for (uint32_t vertexIndex = 0u; vertexIndex < 3u;
				++vertexIndex)
			{
				triangle.m_normals[vertexIndex] =
					glm::vec3(0.0f, 1.0f, 0.0f);
				triangle.m_tangent[vertexIndex] =
					glm::vec3(1.0f, 0.0f, 0.0f);
				triangle.m_bitangent[vertexIndex] =
					glm::vec3(0.0f, 0.0f, 1.0f);
				triangle.m_colors[vertexIndex] = glm::vec4(1.0f);
			}
			return triangle;
		};

		auto triangles = TSharedPtr<TVector<Math::Triangle>>::Make();
		triangles->Add(makeTriangle(1.0f, 0u));
		triangles->Add(makeTriangle(0.5f, 1u));
		triangles->Add(makeTriangle(0.0f, 2u));
		auto blas = TSharedPtr<Raytracing::BVH>::Make(
			static_cast<uint32_t>(triangles->Num()));
		GlobalIlluminationLandscapeTestScene::BuildBakeBlas(
			*blas,
			*triangles);
		Math::AABB bounds;
		for (const Math::Triangle& triangle : *triangles)
		{
			for (const glm::vec3& vertex : triangle.m_vertices)
			{
				bounds.Extend(vertex);
			}
		}

		Raytracing::PathTracer::TLASInstance instance;
		instance.m_triangles = triangles;
		instance.m_blas = blas;
		instance.m_worldBounds = bounds;
		instance.m_worldMatrix = glm::mat4(1.0f);
		instance.m_inverseWorldMatrix = glm::mat4(1.0f);
		instance.m_materialBaseOffset = 0;
		TVector<Raytracing::PathTracer::TLASInstance> instances;
		instances.Add(std::move(instance));

		InspectablePathTracer pathTracer;
		Require(pathTracer.InitializeScene(
				instances,
				materials,
				{},
				false),
			"the alpha-blend shadow fixture must initialize");
		const Math::Ray ray(
			glm::vec3(0.0f, 2.0f, 0.0f),
			glm::vec3(0.0f, -1.0f, 0.0f));
		Require(IsNear(
				pathTracer.TraceDirectTransmittance(ray, 1.75f),
				0.375f,
				0.0001f),
			"two alpha-blended layers must attenuate direct light by the "
			"product of their uncovered fractions");
		Require(IsNear(
				pathTracer.TraceDirectTransmittance(ray, 3.0f),
				0.0f),
			"an opaque surface behind alpha-blended layers must still block "
			"the remaining direct light");

		// Coverage transmits a ray without scattering; the bounce limit must not
		// discard the source behind these layers or leave their emission unscaled.
		for (size_t index = 0; index < materials.Num(); ++index)
		{
			const float alpha = index == 0 ? 0.25f : (index == 1 ? 0.5f : 1.0f);
			materials[index]->SetUniform("material.baseColorFactor"_h, glm::vec4(0, 0, 0, alpha));
			materials[index]->SetUniform("material.metallicFactor"_h, 1.0f);
		}
		materials[0]->SetUniform("material.emissiveFactor"_h, glm::vec4(4, 0, 0, 0));
		materials[2]->SetUniform("material.emissiveFactor"_h, glm::vec4(20, 4, 1, 0));
		Require(pathTracer.InitializeScene(instances, materials, {}, false), "alpha-emission fixture");
		Raytracing::PathTracer::Params params;
		params.m_maxBounces = 0;
		params.m_bIncludeEnvironment = params.m_bIncludeDirectLighting = false;
		params.m_bIncludeEmissive = true;
		Raytracing::PathTracer::PreparedRaySample sample;
		Require(pathTracer.SamplePreparedSceneRay({ 0, 2, 0 }, { 0, -1, 0 }, 4, params, 11, sample),
			"alpha-emission ray must hit the layers");
		RequireRadianceNear(sample.m_radiance, glm::vec3(20, 4, 1) * 0.375f + glm::vec3(1, 0, 0),
			"emission through coverage must match visibility even with zero scattering bounces");
		Require(pathTracer.SamplePreparedSceneRay({ 0, 2, 0 }, { 0, -1, 0 }, 1.2f, params, 11, sample),
			"short alpha-emission ray must hit the first layer");
		RequireRadianceNear(sample.m_radiance, glm::vec3(1, 0, 0),
			"alpha continuation must respect the remaining trace distance");
	}
}

int main(int argc, char** argv)
{
	std::set_terminate(ReportTermination);
	if (argc == 3 && std::string(argv[1]) == "--generate-visual-assets")
	{
		return GenerateVisualAssets(argv[2]);
	}
	try
	{
		RunTest(
			"GlobalIlluminationFrameGraphProbeCellContract",
			TestGlobalIlluminationFrameGraphProbeCellContract);
		RunTest(
			"PhysicalHdrFrameGraphContract",
			TestPhysicalHdrFrameGraphContract);
		RunTest("BinaryRoundTripDeterminismAndCorruption", TestBinaryRoundTripDeterminismAndCorruption);
		RunTest("AtomicFileAndPortableIdentityBoundary", TestAtomicFileAndPortableIdentityBoundary);
		RunTest("ProbeFixtureCleanupAfterFailure", TestProbeFixtureCleanupAfterFailure);
		RunTest("BlendAndAdditiveComposition", TestBlendAndAdditiveComposition);
		RunTest("SphericalHarmonicsAndSpatialSampling", TestSphericalHarmonicsAndSpatialSampling);
		RunTest("ConstantIrradianceReceiverSelection", TestConstantIrradianceReceiverSelection);
		RunTest(
			"ReceiverPlaneProbeRejection",
			TestReceiverPlaneProbeRejection);
		RunTest("WorldBindingRoundTripAndModes", TestWorldBindingRoundTripAndModes);
		RunTest("WorldRuntimeProbeDefaults", TestWorldRuntimeProbeDefaults);
		RunTest("GICaptureUsesCurrentSun", TestGICaptureUsesCurrentSun);
		RunTest("RuntimeGISunAngleThreshold", TestRuntimeGISunAngleThreshold);
		RunTest(
			"ProbeBakeSavedWorldComparisonIgnoresEditorOnlyPrefabs",
			TestProbeBakeSavedWorldComparisonIgnoresEditorOnlyPrefabs);
		RunTest("ProbeBakeComparisonIgnoresMapOrder", TestProbeBakeComparisonIgnoresMapOrder);
		RunTest("ProbeBakeComparisonUsesComponentDefaults", TestProbeBakeComparisonUsesComponentDefaults);
		RunTest("ProbeBakeComparisonPreservesNestedRecords", TestProbeBakeComparisonPreservesNestedRecords);
		RunTest("ProbeBakeComparisonPreservesContributorEdits", TestProbeBakeComparisonPreservesContributorEdits);
		RunTest(
			"BakeControllerRejectsInvalidThreadCountBeforeSceneCapture",
			TestBakeControllerRejectsInvalidThreadCountBeforeSceneCapture);
		RunTest("EditorWaitsForTerminalBakeTask", TestEditorWaitsForTerminalBakeTask);
		RunTest("BakeControllerCancelsQueuedPreparation", TestBakeControllerCancelsQueuedPreparation);
		RunTest("EditorWaitsForBakeAtomicSave", TestEditorWaitsForBakeAtomicSave);
		RunTest(
			"EveningLandscapeVisualWorldIsSavedBakeableLevel",
			TestEveningLandscapeVisualWorldIsSavedBakeableLevel);
		RunTest(
			"GIBakeQualityLabCoversCanonicalCases",
			TestGIBakeQualityLabCoversCanonicalCases);
		RunTest("GpuLayoutContentIdentity", TestGpuLayoutContentIdentity);
		RunTest("RuntimeGIProbesContentIdentity", TestRuntimeGIProbesContentIdentity);
		RunTest("GpuPackingAndWeightOnlyUpdates", TestGpuPackingAndWeightOnlyUpdates);
		RunTest("AdaptiveBakerAndLayoutReuse", TestAdaptiveBakerAndLayoutReuse);
		RunTest("BakeWorkerFailureDiagnostics", TestBakeWorkerFailureDiagnostics);
		RunTest("BakeProgressCallbackThrows", TestBakeProgressCallbackThrows);
		RunTest("BakeCancellationBetweenPhases", TestBakeCancellationBetweenPhases);
		RunTest("ProbeDataCancellationAndHashCompatibility", TestProbeDataCancellationAndHashCompatibility);
		RunTest("BakeCancellationDuringSorting", TestBakeCancellationDuringSorting);
		RunTest(
			"PrimaryDirectionPdfWeighting",
			TestPrimaryDirectionPdfWeighting);
		RunTest(
			"ProgressiveIrradianceSphereCoverage",
			TestProgressiveIrradianceSphereCoverage);
		RunTest(
			"ProgressiveHdrMixture",
			TestProgressiveHdrMixture);
		RunTest(
			"IncrementalProbeIrradianceAccumulation",
			TestIncrementalProbeIrradianceAccumulation);
		RunTest(
			"ReusableProbeTransportTracing",
			TestReusableProbeTransportTracing);
		RunTest(
			"RuntimeGIProbesServiceLifecycleAndPublication",
			TestRuntimeGIProbesServiceLifecycleAndPublication);
		RunTest(
			"RuntimeGIProbesFixedGridReuseAndBudgets",
			TestRuntimeGIProbesFixedGridReuseAndBudgets);
		RunTest("RuntimeGIProbesCameraIndependence", TestRuntimeGIProbesCameraIndependence);
		RunTest(
			"RuntimeGIProbesProgressiveSamplingPublication",
			TestRuntimeGIProbesProgressiveSamplingPublication);
		RunTest(
			"RuntimeGIProbesInitialSphereCoverage",
			TestRuntimeGIProbesInitialSphereCoverage);
		RunTest(
			"RuntimeGIProbesRetainRelocationAcrossCameraMotion",
			TestRuntimeGIProbesRetainRelocationAcrossCameraMotion);
		RunTest(
			"AnisotropicAdaptiveSubdivisionHonorsSpacing",
			TestAnisotropicAdaptiveSubdivisionHonorsSpacing);
		RunTest(
			"GeometryNeighborhoodRefinementAndWallRepulsion",
			TestGeometryNeighborhoodRefinementAndWallRepulsion);
		RunTest("DeterministicBakeSeedsAndReusedLayoutValidation", TestDeterministicBakeSeedsAndReusedLayoutValidation);
		RunTest("RelocationClampingPreservesEffectiveOffset", TestRelocationClampingPreservesEffectiveOffset);
		RunTest(
			"EmbeddedProbeClassificationAndStableTransport",
			TestEmbeddedProbeClassificationAndStableTransport);
		RunTest(
			"PathTracerBackfacesAndIgnoredTriangleTraversal",
			TestPathTracerBackfacesAndIgnoredTriangleTraversal);
		RunTest(
			"PhysicalDielectricTransport",
			TestPhysicalDielectricTransport);
		RunTest(
			"LayeredGltfTransport",
			TestLayeredGltfTransport);
		RunTest("ThicknessMaterialConversionAndSampling", TestThicknessMaterialConversionAndSampling);
		RunTest(
			"GiMaterialSnapshotsOutliveOwnerEdits",
			TestGiMaterialSnapshotsOutliveOwnerEdits);
		RunTest(
			"CapturedTextureDecodeUsesSourceRevisions",
			TestCapturedTextureDecodeUsesSourceRevisions);
		RunTest(
			"MaterialSnapshotTextureOnlyEdits",
			TestMaterialSnapshotTextureOnlyEdits);
		RunTest(
			"LivePathTracerMaterialCacheIsPreserved",
			TestLivePathTracerMaterialCacheIsPreserved);
		RunTest(
			"PathTracerPreparationDeduplicationAndProgress",
			TestPathTracerPreparationDeduplicationAndProgress);
		RunTest("PathTracerCancellationInsideBlasBuild", TestPathTracerCancellationInsideBlasBuild);
		RunTest("BvhCancellationAndRetry", TestBvhCancellationAndRetry);
		RunTest("GiCancellationDuringInstancePreparation", TestGiCancellationDuringInstancePreparation);
		RunTest("GiCancellationDuringLightPreparation", TestGiCancellationDuringLightPreparation);
		RunTest("GiCancellationInsideMaterialTables", TestGiCancellationInsideMaterialTables);
		RunTest("PathTracerCancellationBetweenBlasBuilds", TestPathTracerCancellationBetweenBlasBuilds);
		RunTest("PathTracerCancellationDuringTexturePreparation", TestPathTracerCancellationDuringTexturePreparation);
		RunTest("PathTracerCancellationInsidePixelConversion", TestPathTracerCancellationInsidePixelConversion);
		RunTest("GiCancellationInsideEmitterRefresh", TestGiCancellationInsideEmitterRefresh);
		RunTest("PixelConversionCancellationAndParity", TestPixelConversionCancellationAndParity);
		RunTest("EnvironmentPreparationCancellation", TestEnvironmentPreparationCancellation);
		RunTest("CapturedEnvironmentCancellationAndRetry", TestCapturedEnvironmentCancellationAndRetry);
		RunTest("GiLightingReusesPreparedTransport", TestGiLightingReusesPreparedTransport);
		RunTest("AuthoredEnvironmentWithoutRenderer", TestAuthoredEnvironmentWithoutRenderer);
		RunTest("GiEmissionReusesPreparedTransport", TestGiEmissionReusesPreparedTransport);
		RunTest("GiMaterialSnapshotCache", TestGiMaterialSnapshotCache);
		RunTest(
			"ProbeBakeSkipsUnavailableMeshAndMaterialInstances",
			TestProbeBakeSkipsUnavailableMeshAndMaterialInstances);
		RunTest("CombinedSamplerTexelCentres", TestCombinedSamplerTexelCentres);
		RunTest("EnvironmentLatitudeClamping", TestEnvironmentLatitudeClamping);
		RunTest("FloatTextureNormalizationAndLandscapeLayerSampling", TestFloatTextureNormalizationAndLandscapeLayerSampling);
		RunTest(
			"MobilityAndLightModeContributionPolicy",
			TestMobilityAndLightModeContributionPolicy);
		RunTest(
			"PointLightModeChangesBakedRadiance",
			TestPointLightModeChangesBakedRadiance);
		RunTest("PointLightRadiusAttenuation", TestPointLightRadiusAttenuation);
		RunTest("SpotLightAngularAttenuation", TestSpotLightAngularAttenuation);
		RunTest("PointLightShadowAndLargeWorldTranslation", TestPointLightShadowAndLargeWorldTranslation);
		RunTest("PointLightShadowEndpoint", TestPointLightShadowEndpoint);
		RunTest("ProbeBiasDoesNotSkipThinShadowBlocker", TestProbeBiasDoesNotSkipThinShadowBlocker);
		RunTest("PointLightRangeDoesNotEmitInVacuum", TestPointLightRangeDoesNotEmitInVacuum);
		RunTest("PointLightSecondaryBounce", [] { TestPointLightSecondaryBounce(false); });
		RunTest("PointLightLowThroughputBounce", [] { TestPointLightSecondaryBounce(true); });
		RunTest(
			"HdrEnvironmentImportanceDistribution",
			TestHdrEnvironmentImportanceDistribution);
		RunTest(
			"EnvironmentMissIsCountedOnce",
			TestEnvironmentMissIsCountedOnce);
		RunTest(
			"EmissiveTrianglesIlluminateProbeReceivers",
			TestEmissiveTrianglesIlluminateProbeReceivers);
		RunTest("PrimaryEmissionProbeSampling", TestPrimaryEmissionProbeSampling);
		RunTest("GlossyEmissionSampling", TestGlossyEmissionSampling);
		RunTest("NearbyEmissionProbeSampling", TestNearbyEmissionProbeSampling);
		RunTest("SpatiallyCoherentProbeScattering", TestSpatiallyCoherentProbeScattering);
		RunTest("AlphaCoverageEnvironmentMIS", TestAlphaCoverageEnvironmentMIS);
		RunTest(
			"CpuAlphaCutoutTraversal",
			TestCpuAlphaCutoutTraversal);
		RunTest(
			"AlphaBlendDirectLightTransmittance",
			TestAlphaBlendDirectLightTransmittance);
	}
	catch (const std::exception& exception)
	{
		std::cerr << "GlobalIlluminationContractTests failed: " <<
			exception.what() << std::endl;
		return 1;
	}
	std::cout << "GlobalIlluminationContractTests passed." << std::endl;
	return 0;
}
