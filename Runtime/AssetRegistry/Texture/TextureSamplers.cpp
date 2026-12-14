#include "TextureImporter.h"
#include "RHI/Renderer.h"
#include "RHI/Shader.h"
#include "RHI/Texture.h"

using namespace Sailor;

void TextureImporter::InitializeTextureSamplers()
{
	auto& driver = RHI::Renderer::GetDriver();

	m_textureSamplersBindings = driver->CreateShaderBindings();

	TVector<RHI::RHITexturePtr> defaultTextures(1);
	defaultTextures[0] = driver->GetDefaultTexture();

	m_textureSamplersCurrentIndex = 1;

	if constexpr (RHI::IGraphicsDriver::UsesGlobalTextureArray)
	{
		driver->AddSamplerToShaderBindings(m_textureSamplersBindings, "textureSamplers"_h, defaultTextures, 0, true, static_cast<uint32_t>(MaxTexturesInScene));
	}
	else
	{
		RHI::ShaderLayoutBinding layout;
		layout.m_name = "textureSamplers"_h;
		layout.m_binding = 0;
		layout.m_type = RHI::EShaderBindingType::CombinedImageSampler;
		layout.m_arrayCount = static_cast<uint32_t>(MaxTexturesInScene);
		layout.m_bVariableDescriptorCount = true;
		auto binding = m_textureSamplersBindings->GetOrAddShaderBinding(layout.m_name);
		binding->SetLayout(layout);
		binding->SetTextureBindings(defaultTextures);
		m_textureSamplersBindings->UpdateLayoutShaderBinding(layout);
		m_textureSamplersBindings->AdvanceDescriptorRevision();
	}
	m_textureSamplersBindings->RecalculateCompatibility();

	m_textureSamplerSlotRevisions.Resize(1);
	m_textureSamplerSlotRevisions[0] = m_textureSamplersBindings->GetDescriptorRevision();
}

RHI::RHITexturePtr Texture::GetRHI() const
{
	if (const auto slot = m_streamingSlot.load(std::memory_order_acquire))
	{
		if (auto* importer = App::GetSubmodule<TextureImporter>())
		{
			TextureImporter::TextureSamplerSlotSnapshot image;
			importer->ReadTextureSamplers(&slot, &image, 1);
			return image.m_texture;
		}
	}
	return m_rhiTexture;
}

TextureImporter::TextureSamplerSlotSnapshot TextureImporter::GetTextureSamplerSnapshot(FileId uid)
{
	TextureSamplerSlotSnapshot slot;
	const auto index = GetTextureIndex(uid);
	if (index && IsUserTextureSamplerIndexValid(index))
	{
		const uint32_t requested = static_cast<uint32_t>(index);
		ReadTextureSamplers(&requested, &slot, 1);
	}
	return slot;
}

TextureImporter::TextureSamplersSnapshot TextureImporter::GetTextureSamplersSnapshot(const TVector<uint32_t>& requestedIndices) const
{
	TextureSamplersSnapshot snapshot;
	snapshot.m_slots.Resize(requestedIndices.Num());
	snapshot.m_descriptorRevision = ReadTextureSamplers(requestedIndices.GetData(), snapshot.m_slots.GetData(), requestedIndices.Num());
	return snapshot;
}

uint64_t TextureImporter::ReadTextureSamplers(const uint32_t* indices, TextureSamplerSlotSnapshot* slots, size_t count) const
{
	uint64_t revision = 0;
	// Source imports publish from RHI workers. Cooked packages publish on
	// the owning thread and have no concurrent metadata source.
	if (m_source) m_source->m_textureSamplersLock.Lock();
	if (m_textureSamplersBindings)
	{
		const auto& shaderBindings = m_textureSamplersBindings->GetShaderBindings();
		const auto textureSamplers = shaderBindings.Find("textureSamplers"_h);
		const TVector<RHI::RHITexturePtr>* textures = nullptr;
		if (textureSamplers != shaderBindings.end() && textureSamplers->m_second)
		{
			textures = &textureSamplers->m_second->GetTextureBindings();
		}

		for (size_t i = 0; i < count; ++i)
		{
			const uint32_t requestedIndex = indices[i];
			auto& slot = slots[i];
			slot.m_index = requestedIndex;
			if (requestedIndex < m_textureSamplerSlotRevisions.Num())
			{
				slot.m_contentRevision = m_textureSamplerSlotRevisions[requestedIndex];
			}

			if (textures && requestedIndex < textures->Num())
			{
				slot.m_texture = (*textures)[requestedIndex];
			}
		}
		revision = m_textureSamplersBindings->GetDescriptorRevision();
	}
	if (m_source) m_source->m_textureSamplersLock.Unlock();
	return revision;
}

uint64_t TextureImporter::CalculateTextureSamplersRevision(
	const TVector<uint32_t>& requestedIndices) const
{
	size_t result = Fnv1aOffsetBasis;
	if (!m_textureSamplersBindings)
	{
		return 0ull;
	}
	if (m_source) m_source->m_textureSamplersLock.Lock();

	for (const uint32_t requestedIndex : requestedIndices)
	{
		if (requestedIndex >= MaxTexturesInScene)
		{
			continue;
		}
		const uint64_t contentRevision =
			requestedIndex < m_textureSamplerSlotRevisions.Num() ?
			m_textureSamplerSlotRevisions[requestedIndex] : 0ull;
		HashCombine(result, requestedIndex, contentRevision);
	}
	if (m_source) m_source->m_textureSamplersLock.Unlock();
	return static_cast<uint64_t>(result);
}

bool TextureImporter::RegisterTextureSamplerBinding(RHI::RHITexturePtr texture, size_t& outIndex)
{
	outIndex = 0;
	if (!texture)
	{
		return false;
	}

	if (m_source) m_source->m_textureSamplersLock.Lock();
	const size_t nextIndex = m_textureSamplersCurrentIndex.load(std::memory_order_relaxed);
	const bool bCanRegister = IsUserTextureSamplerIndexValid(nextIndex);
	bool bRegistered = false;
	if (bCanRegister)
	{
		outIndex = nextIndex;
		bRegistered = UpdateTextureSamplerBindingLocked(
			texture,
			static_cast<uint32_t>(nextIndex));
		if (bRegistered)
		{
			// Failed publication leaves the slot available for retry.
			m_textureSamplersCurrentIndex.store(nextIndex + 1, std::memory_order_release);
		}
	}

	if (m_source) m_source->m_textureSamplersLock.Unlock();
	return bRegistered;
}

bool TextureImporter::UpdateTextureSamplerBinding(RHI::RHITexturePtr texture, uint32_t index)
{
	if (!IsUserTextureSamplerIndexValid(index) || !texture)
	{
		return false;
	}

	if (m_source) m_source->m_textureSamplersLock.Lock();
	const bool bUpdated = UpdateTextureSamplerBindingLocked(std::move(texture), index);
	if (m_source) m_source->m_textureSamplersLock.Unlock();
	return bUpdated;
}

bool TextureImporter::UpdateTextureSamplerBindingLocked(RHI::RHITexturePtr texture, uint32_t index)
{
	if (!texture->HasImageView())
	{
		return false;
	}
	if constexpr (RHI::IGraphicsDriver::UsesGlobalTextureArray)
	{
		const uint64_t previousRevision = m_textureSamplersBindings->GetDescriptorRevision();
		RHI::Renderer::GetDriver()->UpdateShaderBinding(m_textureSamplersBindings, "textureSamplers"_h, texture, index);
		if (m_textureSamplersBindings->GetDescriptorRevision() == previousRevision)
		{
			return false;
		}
	}
	else
	{
		// A CPU slot update is independent of other slots. Avoid rehashing the entire table.
		m_textureSamplersBindings->GetOrAddShaderBinding("textureSamplers"_h)->SetTextureBinding(index, std::move(texture));
		m_textureSamplersBindings->AdvanceDescriptorRevision();
	}

	if (m_textureSamplerSlotRevisions.Num() <= index)
	{
		m_textureSamplerSlotRevisions.Resize(index + 1);
	}
	m_textureSamplerSlotRevisions[index] = m_textureSamplersBindings->GetDescriptorRevision();
	return true;
}
