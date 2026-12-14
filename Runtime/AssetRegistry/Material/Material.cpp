#include "MaterialImporter.h"
#include "MaterialUniforms.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "AssetRegistry/Shader/ShaderCompiler.h"
#include "RHI/Material.h"
#include "RHI/Renderer.h"
#include "RHI/Shader.h"
#include "RHI/Texture.h"

using namespace Sailor;

namespace
{
	std::atomic<uint64_t> g_materialContentRevision{};

	bool IsBaseColorMetadataUniform(StringHash name)
	{
		return name == "material.baseColorFactor"_h ||
			name == "material.albedo"_h;
	}

	bool IsEmissiveUniform(StringHash name)
	{
		return name == "material.emissiveFactor"_h ||
			name == "material.emissive"_h || name == "material.emission"_h;
	}

	glm::vec4 ResolveBaseColorFactor(const Material& material)
	{
		const glm::vec4* value = nullptr;
		if (!material.GetUniformsVec4().Find("material.baseColorFactor"_h, value))
			material.GetUniformsVec4().Find("material.albedo"_h, value);
		return value ? *value : glm::vec4(1.0f);
	}
}

uint64_t Material::GetGlobalContentRevision()
{
	return g_materialContentRevision.load(std::memory_order_acquire);
}

void Material::AdvanceContentRevision(bool bSurfaceChanged)
{
	if (bSurfaceChanged)
	{
		m_surfaceRevision.fetch_add(1, std::memory_order_release);
	}
	m_contentRevision.fetch_add(1, std::memory_order_release);
	g_materialContentRevision.fetch_add(1, std::memory_order_release);
}

void Material::AdvanceRenderMetadataRevision()
{
	UpdateRenderMetadata();
	m_renderMetadataRevision.fetch_add(1, std::memory_order_release);
}

void Material::UpdateRenderMetadata()
{
	RHI::RHIMaterialMetadata metadata;
	metadata.m_renderQueueTag = m_renderState.GetTag();
	metadata.m_bRequiresCustomDepthShader = m_renderState.IsRequiredCustomDepthShader();
	metadata.m_shader = m_shader;
	metadata.m_baseColorFactor = ResolveBaseColorFactor(*this);
	const float* cutoff = nullptr;
	if (m_uniformsFloat.Find("material.alphaCutoff"_h, cutoff)) metadata.m_alphaCutoff = *cutoff;

	const TexturePtr* baseColor = nullptr;
	if (!m_samplers.Find("baseColorSampler"_h, baseColor)) m_samplers.Find("albedoSampler"_h, baseColor);
	if (auto* textures = App::GetSubmodule<TextureImporter>())
	{
		if (baseColor && *baseColor)
			metadata.m_baseColorSampler = static_cast<uint32_t>(textures->GetTextureIndex((*baseColor)->GetFileId()));
		if (!RHI::IGraphicsDriver::UsesGlobalTextureArray || textures->IsStreamingEnabled())
		{
			for (const auto& sampler : m_samplers)
			{
				metadata.m_textureSamplers.Add(sampler.m_second ?
					static_cast<uint32_t>(textures->GetTextureIndex(sampler.m_second->GetFileId())) : 0u);
			}
			RHI::NormalizeTextureSamplers(metadata.m_textureSamplers);
		}
	}
	m_renderMetadata = std::move(metadata);
}

void Material::SetShader(ShaderSetPtr shader)
{
	m_shader = shader;
	AdvanceContentRevision();
	AdvanceRenderMetadataRevision();
}

void Material::SetRenderState(const RHI::RenderState& renderState)
{
	m_renderState = renderState;
	AdvanceContentRevision();
	AdvanceRenderMetadataRevision();
}

bool Material::HasGpuInitializationFailed() const
{
	bool failed = m_commonShaderBindings && m_commonShaderBindings->HasInitializationFailed();
	if (m_commonShaderBindings)
	{
		for (const auto& binding : m_commonShaderBindings->GetShaderBindings())
		{
			if (binding.m_second)
			{
				for (const auto& texture : binding.m_second->GetTextureBindings())
				{
					failed = failed || (texture && texture->HasInitializationFailed());
				}
			}
		}
	}
	TVector<uint32_t> indices;
	auto* textures = App::GetSubmodule<TextureImporter>();
	for (const auto& sampler : m_samplers)
	{
		if (sampler.m_second)
		{
			indices.Emplace(textures->GetTextureIndex(sampler.m_second->GetFileId()));
		}
	}
	const auto snapshot = textures->GetTextureSamplersSnapshot(indices);
	for (const auto& slot : snapshot.m_slots)
	{
		failed = failed || (slot.m_texture && slot.m_texture->HasInitializationFailed());
	}
	if (failed)
	{
		m_bGpuInitializationFailed.store(true, std::memory_order_release);
	}
	return failed;
}

bool Material::AreGpuDependenciesReady() const
{
	if (IsDirty() || !IsReady() || HasGpuInitializationFailed())
	{
		return false;
	}
	for (const auto& binding : m_commonShaderBindings->GetShaderBindings())
	{
		if (binding.m_second)
		{
			for (const auto& texture : binding.m_second->GetTextureBindings())
			{
				if (texture && !texture->IsReady())
				{
					return false;
				}
			}
		}
	}
	TVector<uint32_t> indices;
	auto* textures = App::GetSubmodule<TextureImporter>();
	for (const auto& sampler : m_samplers)
	{
		if (sampler.m_second)
		{
			const auto index = textures->GetTextureIndex(sampler.m_second->GetFileId());
			if (!index || !sampler.m_second->IsReady())
			{
				return false;
			}
			indices.Emplace(index);
		}
	}
	for (const auto& slot : textures->GetTextureSamplersSnapshot(indices).m_slots)
	{
		if (!slot.m_texture || !slot.m_texture->IsReady())
		{
			return false;
		}
	}
	return true;
}

void Material::ClearSamplers()
{
	SAILOR_PROFILE_FUNCTION();
	m_samplers.Clear();
	m_bIsDirty = true;
	AdvanceContentRevision();
	AdvanceRenderMetadataRevision();
}

void Material::ClearUniforms()
{
	m_uniformsVec4.Clear();
	m_uniformsFloat.Clear();
	m_bIsDirty = true;
	AdvanceContentRevision();
	AdvanceRenderMetadataRevision();
}

void Material::SetSampler(StringHash name, TexturePtr value)
{
	SAILOR_PROFILE_FUNCTION();

	if (value)
	{
		m_samplers.At_Lock(name) = value;
		m_samplers.Unlock(name);

		m_bIsDirty = true;
		AdvanceContentRevision();
		AdvanceRenderMetadataRevision();
	}
}

void Material::SetUniform(StringHash name, float value)
{
	SAILOR_PROFILE_FUNCTION();

	float* currentValue = nullptr;
	if (m_uniformsFloat.Find(name, currentValue) && currentValue && *currentValue == value)
	{
		return;
	}

	bool bRenderMetadataChanged = false;
	if (name == "material.alphaCutoff"_h)
	{
		constexpr float defaultAlphaCutoff = 0.5f;
		const float currentAlphaCutoff = currentValue ? *currentValue : defaultAlphaCutoff;
		bRenderMetadataChanged = currentAlphaCutoff != value;
	}

	m_uniformsFloat.At_Lock(name) = value;
	m_uniformsFloat.Unlock(name);

	m_bIsDirty = true;
	AdvanceContentRevision();
	if (bRenderMetadataChanged)
	{
		AdvanceRenderMetadataRevision();
	}
}

void Material::SetUniform(StringHash name, glm::vec4 value)
{
	SAILOR_PROFILE_FUNCTION();

	glm::vec4* currentValue = nullptr;
	if (m_uniformsVec4.Find(name, currentValue) && currentValue && *currentValue == value)
	{
		return;
	}

	const bool bBaseColorMetadataUniform = IsBaseColorMetadataUniform(name);
	const float currentBaseColorAlpha = m_renderMetadata.m_baseColorFactor.a;

	m_uniformsVec4.At_Lock(name) = value;
	m_uniformsVec4.Unlock(name);

	m_bIsDirty = true;
	AdvanceContentRevision(!IsEmissiveUniform(name));
	if (bBaseColorMetadataUniform)
	{
		m_renderMetadata.m_baseColorFactor = ResolveBaseColorFactor(*this);
		if (currentBaseColorAlpha != m_renderMetadata.m_baseColorFactor.a) AdvanceRenderMetadataRevision();
	}
}

void Material::UpdateRHIResourceAndUniforms()
{
	UpdateRHIResource();
	CommitUniforms();
}

void Material::SynchronizeUniformValues(const Material& source)
{
	const float previousAlpha = m_renderMetadata.m_baseColorFactor.a;
	const float previousCutoff = m_renderMetadata.m_alphaCutoff;
	m_uniformsVec4 = source.m_uniformsVec4;
	m_uniformsFloat = source.m_uniformsFloat;
	m_renderMetadata.m_baseColorFactor = source.m_renderMetadata.m_baseColorFactor;
	m_renderMetadata.m_alphaCutoff = source.m_renderMetadata.m_alphaCutoff;
	if (previousAlpha != m_renderMetadata.m_baseColorFactor.a || previousCutoff != m_renderMetadata.m_alphaCutoff)
		AdvanceRenderMetadataRevision();
	m_bIsDirty = true;
	AdvanceContentRevision();
	CommitUniforms();
}

void Material::UpdateUniforms(RHI::RHICommandListPtr cmdList, RHI::RHIShaderBindingSetPtr bindings)
{
	if (!bindings)
	{
		return;
	}
	MaterialUniforms uniforms(std::move(bindings));
	for (const auto& uniform : m_uniformsVec4)
	{
		uniforms.Set(uniform.m_first, uniform.m_second);
	}
	for (const auto& uniform : m_uniformsFloat)
	{
		uniforms.Set(uniform.m_first, uniform.m_second);
	}
	auto* textures = App::GetSubmodule<TextureImporter>();
	for (const auto& sampler : m_samplers)
	{
		uniforms.SetSampler(sampler.m_first, sampler.m_second ?
			static_cast<uint32_t>(textures->GetTextureIndex(sampler.m_second->GetFileId())) : 0u);
	}
	uniforms.Upload(cmdList);
}
