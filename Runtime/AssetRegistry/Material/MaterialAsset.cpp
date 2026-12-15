#include "MaterialImporter.h"
#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "YamlExceptionBoundary.h"
#include "RHI/Shader.h"

using namespace Sailor;

YAML::Node MaterialAsset::Serialize() const
{
	return Serialize(*m_pData);
}

YAML::Node MaterialAsset::Serialize(const Data& data)
{
	YAML::Node outData;

	::Serialize(outData, "bEnableDepthTest", data.m_renderState.IsDepthTestEnabled());
	::Serialize(outData, "bEnableZWrite", data.m_renderState.IsEnabledZWrite());
	::Serialize(outData, "bSupportMultisampling", data.m_renderState.SupportMultisampling());
	::Serialize(outData, "bCustomDepthShader", data.m_renderState.IsRequiredCustomDepthShader());
	::Serialize(outData, "depthBias", data.m_renderState.GetDepthBias());
	::Serialize(outData, "cullMode", data.m_renderState.GetCullMode());
	::Serialize(outData, "fillMode", data.m_renderState.GetFillMode());
	::Serialize(outData, "blendMode", data.m_renderState.GetBlendMode());
	::Serialize(outData, "defines", data.m_shaderDefines);
	::Serialize(outData, "samplers", data.m_samplers);
	::Serialize(outData, "uniformsVec4", data.m_uniformsVec4);
	::Serialize(outData, "uniformsFloat", data.m_uniformsFloat);
	::Serialize(outData, "shaderUid", data.m_shader);
	::Serialize(outData, "renderQueue", data.m_renderQueue);

	return outData;
}

void MaterialAsset::Deserialize(const YAML::Node& outData)
{
	m_pData = TUniquePtr<Data>::Make();

	bool bEnableDepthTest = true;
	bool bEnableZWrite = true;
	bool bSupportMultisampling = true;
	bool bCustomDepthShader = false;
	float depthBias = 0.0f;
	RHI::ECullMode cullMode = RHI::ECullMode::Back;
	RHI::EBlendMode blendMode = RHI::EBlendMode::None;
	RHI::EFillMode fillMode = RHI::EFillMode::Fill;
	std::string_view renderQueue = "Opaque";

	m_pData->m_shaderDefines.Clear();
	m_pData->m_uniformsVec4.Clear();
	m_pData->m_uniformsFloat.Clear();

	::Deserialize(outData, "bEnableDepthTest", bEnableDepthTest);
	::Deserialize(outData, "bEnableZWrite", bEnableZWrite);
	::Deserialize(outData, "bCustomDepthShader", bCustomDepthShader);
	::Deserialize(outData, "bSupportMultisampling", bSupportMultisampling);
	::Deserialize(outData, "depthBias", depthBias);
	::Deserialize(outData, "cullMode", cullMode);
	::Deserialize(outData, "fillMode", fillMode);
	::Deserialize(outData, "blendMode", blendMode);
	::Deserialize(outData, "defines", m_pData->m_shaderDefines);
	::Deserialize(outData, "samplers", m_pData->m_samplers);
	::Deserialize(outData, "uniformsVec4", m_pData->m_uniformsVec4);
	::Deserialize(outData, "uniformsFloat", m_pData->m_uniformsFloat);
	::Deserialize(outData, "shaderUid", m_pData->m_shader);
	::Deserialize(outData, "renderQueue", renderQueue);

	m_pData->m_renderQueue = renderQueue;
	const size_t tag = HashString(renderQueue);
	m_pData->m_renderState = RHI::RenderState(bEnableDepthTest, bEnableZWrite, depthBias, bCustomDepthShader, cullMode, blendMode, fillMode, tag, bSupportMultisampling);
}

TSharedPtr<MaterialAsset> MaterialImporter::LoadMaterialAsset(FileId uid)
{
	SAILOR_PROFILE_FUNCTION();

	if (MaterialAssetInfoPtr materialAssetInfo = dynamic_cast<MaterialAssetInfoPtr>(App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr(uid)))
	{
		SAILOR_PROFILE_TEXT(materialAssetInfo->GetAssetFilepath());

		const std::string& filepath = materialAssetInfo->GetAssetFilepath();

		std::string materialYaml;
		if (!AssetRegistry::ReadAllTextFile(filepath, materialYaml))
		{
			SAILOR_LOG_ERROR("Cannot read material YAML '%s'.", filepath.c_str());
			return TSharedPtr<MaterialAsset>();
		}

		YAML::Node yamlNode;
		std::string yamlDiagnostic;
		if (!External::TryLoadYaml(materialYaml, yamlNode, yamlDiagnostic))
		{
			SAILOR_LOG_ERROR("Cannot parse material YAML '%s': %s", filepath.c_str(), yamlDiagnostic.c_str());
			return TSharedPtr<MaterialAsset>();
		}

		auto material = TSharedPtr<MaterialAsset>::Make();
		if (!External::GuardYamlExceptions(
				[&material, &yamlNode]()
				{
					material->Deserialize(yamlNode);
				},
				yamlDiagnostic))
		{
			SAILOR_LOG_ERROR("Cannot deserialize material YAML '%s': %s", filepath.c_str(), yamlDiagnostic.c_str());
			return TSharedPtr<MaterialAsset>();
		}

		return material;
	}

	SAILOR_LOG("Cannot find material asset info with FileId: %s", uid.ToString().c_str());
	return TSharedPtr<MaterialAsset>();
}

MaterialImporter::SamplerLoads MaterialImporter::LoadSamplers(const MaterialAsset& asset, bool bTransient)
{
	SamplerLoads samplers;
	for (const auto& sampler : asset.GetSamplers())
	{
		if (*sampler.m_second)
		{
			TexturePtr texture;
			samplers.Emplace(sampler.m_first,
				App::GetSubmodule<TextureImporter>()->LoadTexture(*sampler.m_second, texture, !bTransient));
		}
	}
	return samplers;
}

void Material::ApplyProperties(const MaterialAsset& asset)
{
	m_renderState = asset.GetRenderState();
	for (const auto& uniform : asset.GetUniformsVec4())
	{
		m_uniformsVec4.Insert(StringHash::Runtime(uniform.m_first), *uniform.m_second);
	}
	for (const auto& uniform : asset.GetUniformsFloat())
	{
		m_uniformsFloat.Insert(StringHash::Runtime(uniform.m_first), *uniform.m_second);
	}
}
