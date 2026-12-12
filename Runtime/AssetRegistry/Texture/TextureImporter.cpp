#include "AssetRegistry/Model/GltfImporterUtils.h"
#include "Platform/FileSystem.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "TextureStreamingInternal.h"
#include "AssetRegistry/Texture/RenderTextureDescriptor.h"
#include "RHI/RenderTarget.h"
#include "RHI/Fence.h"
#include <yaml-cpp/yaml.h>
#include "Core/FileRevision.h"
#include "Containers/Containers.h"
#include "AssetRegistry/FileId.h"
#include "AssetRegistry/AssetRegistry.h"
#include "TextureAssetInfo.h"
#include "Core/Utils.h"
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <cstring>
#include <iostream>
#include "Tasks/Scheduler.h"
#include "RHI/Texture.h"
#include "RHI/Renderer.h"
#include "RHI/Shader.h"

#include <tiny_gltf.h>

#ifndef STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_IMPLEMENTATION
#define STBI_MSC_SECURE_CRT
#define STBI_WINDOWS_UTF8
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image.h>
#endif

using namespace Sailor;

bool ExtractTextureFromGLB(const std::string& filePath, int32_t textureIndex, Sailor::TextureImporter::ByteCode& outTexture)
{
	struct GLBHeader
	{
		uint32_t magic;
		uint32_t version;
		uint32_t length;
	};

	struct GLBChunkHeader
	{
		uint32_t chunkLength;
		uint32_t chunkType;
	};

	auto fileOwner = FileSystem::OpenRead(Workspace::PathFromUtf8(filePath));
	if (!fileOwner)
	{
		SAILOR_LOG_ERROR("Failed to open file");
		return false;
	}
	std::istream& file = *fileOwner;

	GLBHeader header;
	file.read(reinterpret_cast<char*>(&header), sizeof(GLBHeader));
	if (header.magic != 0x46546C67)
	{
		SAILOR_LOG_ERROR("Failed to extract texture from GLB, Invalid GLB magic");
		return false;
	}

	GLBChunkHeader jsonChunkHeader;
	file.read(reinterpret_cast<char*>(&jsonChunkHeader), sizeof(GLBChunkHeader));
	if (jsonChunkHeader.chunkType != 0x4E4F534A)
	{
		SAILOR_LOG_ERROR("Failed to extract texture from GLB, Invalid JSON chunk");
		return false;
	}

	TVector<char> jsonChunk(jsonChunkHeader.chunkLength);
	file.read(jsonChunk.GetData(), jsonChunkHeader.chunkLength);
	const nlohmann::json gltfJson = nlohmann::json::parse(
		jsonChunk.GetData(),
		jsonChunk.GetData() + jsonChunk.Num(),
		nullptr,
		false);

	if (gltfJson.is_discarded() || !gltfJson.is_object())
	{
		SAILOR_LOG_ERROR("Failed to extract texture from GLB, Invalid JSON: %s", filePath.c_str());
		return false;
	}

	auto tryGetNonNegativeInteger = [](const nlohmann::json& value, uint64_t& outValue)
		{
			if (value.is_number_unsigned())
			{
				outValue = value.get<uint64_t>();
				return true;
			}

			if (value.is_number_integer())
			{
				const int64_t signedValue = value.get<int64_t>();
				if (signedValue >= 0)
				{
					outValue = static_cast<uint64_t>(signedValue);
					return true;
				}
			}

			return false;
		};

	const auto texturesIt = gltfJson.find("textures");
	const auto imagesIt = gltfJson.find("images");
	const auto bufferViewsIt = gltfJson.find("bufferViews");
	if (texturesIt == gltfJson.end() || !texturesIt->is_array() ||
		imagesIt == gltfJson.end() || !imagesIt->is_array() ||
		bufferViewsIt == gltfJson.end() || !bufferViewsIt->is_array() ||
		textureIndex < 0 || static_cast<size_t>(textureIndex) >= texturesIt->size())
	{
		SAILOR_LOG_ERROR("Failed to extract texture from GLB, Invalid texture index %d: %s", textureIndex, filePath.c_str());
		return false;
	}

	const auto& texture = (*texturesIt)[static_cast<size_t>(textureIndex)];
	const auto sourceIt = texture.is_object() ? texture.find("source") : texture.end();
	uint64_t imageIndex = 0;
	if (!texture.is_object() || sourceIt == texture.end() ||
		!tryGetNonNegativeInteger(*sourceIt, imageIndex) || imageIndex >= imagesIt->size())
	{
		SAILOR_LOG_ERROR("Failed to extract texture from GLB, Invalid image source for texture %d: %s", textureIndex, filePath.c_str());
		return false;
	}

	const auto& image = (*imagesIt)[static_cast<size_t>(imageIndex)];
	const auto bufferViewIt = image.is_object() ? image.find("bufferView") : image.end();
	uint64_t bufferViewIndex = 0;
	if (!image.is_object() || bufferViewIt == image.end() ||
		!tryGetNonNegativeInteger(*bufferViewIt, bufferViewIndex) || bufferViewIndex >= bufferViewsIt->size())
	{
		SAILOR_LOG_ERROR("Failed to extract texture from GLB, Invalid image buffer view for texture %d: %s", textureIndex, filePath.c_str());
		return false;
	}

	const auto& bufferView = (*bufferViewsIt)[static_cast<size_t>(bufferViewIndex)];
	if (!bufferView.is_object())
	{
		SAILOR_LOG_ERROR("Failed to extract texture from GLB, Invalid buffer view for texture %d: %s", textureIndex, filePath.c_str());
		return false;
	}

	uint64_t byteOffset = 0;
	const auto byteOffsetIt = bufferView.find("byteOffset");
	if (byteOffsetIt != bufferView.end() && !tryGetNonNegativeInteger(*byteOffsetIt, byteOffset))
	{
		SAILOR_LOG_ERROR("Failed to extract texture from GLB, Invalid byte offset for texture %d: %s", textureIndex, filePath.c_str());
		return false;
	}

	uint64_t byteLength = 0;
	const auto byteLengthIt = bufferView.find("byteLength");
	if (byteLengthIt == bufferView.end() || !tryGetNonNegativeInteger(*byteLengthIt, byteLength) || byteLength == 0)
	{
		SAILOR_LOG_ERROR("Failed to extract texture from GLB, Invalid byte length for texture %d: %s", textureIndex, filePath.c_str());
		return false;
	}

	file.seekg(sizeof(GLBHeader) + sizeof(GLBChunkHeader) + jsonChunkHeader.chunkLength, std::ios::beg);

	GLBChunkHeader binChunkHeader;
	file.read(reinterpret_cast<char*>(&binChunkHeader), sizeof(GLBChunkHeader));
	if (binChunkHeader.chunkType != 0x004E4942)
	{
		SAILOR_LOG_ERROR("Failed to extract texture from GLB, Invalid BIN chunk");
		return false;
	}

	if (byteOffset > binChunkHeader.chunkLength || byteLength > binChunkHeader.chunkLength - byteOffset)
	{
		SAILOR_LOG_ERROR("Failed to extract texture from GLB, Invalid buffer view range for texture %d: %s", textureIndex, filePath.c_str());
		return false;
	}

	file.seekg(static_cast<std::streamoff>(byteOffset), std::ios::cur);
	outTexture.Resize(static_cast<size_t>(byteLength));
	file.read(reinterpret_cast<char*>(&outTexture[0]), static_cast<std::streamsize>(byteLength));
	if (!file)
	{
		outTexture.Clear();
		SAILOR_LOG_ERROR("Failed to extract texture from GLB, Cannot read texture %d: %s", textureIndex, filePath.c_str());
		return false;
	}

	return true;
}

namespace
{
	TextureImporter::CpuDecodeRequest DescribeCpuTexture(const TextureAssetInfo& assetInfo)
	{
		TextureImporter::CpuDecodeRequest request;
		request.m_fileId = assetInfo.GetFileId();
		request.m_filepath = assetInfo.GetAssetFilepath();
		request.m_glbTextureIndex = assetInfo.GetGlbTextureIndex();
		request.m_bDecodeAsFloat = RHI::IsFloatFormat(assetInfo.GetFormat());
		request.m_bGenerateMips = assetInfo.ShouldGenerateMips();
		return request;
	}

	bool HasCurrentTextureSources(const TextureImporter::CpuDecodeRequest& request)
	{
		if (request.m_sourceRevisions.IsEmpty())
		{
			return false;
		}
		for (const auto& source : request.m_sourceRevisions)
		{
			FileRevision current;
			if (!Utils::TryGetFileRevision(source.m_first, current) || current != *source.m_second)
			{
				return false;
			}
		}
		return true;
	}

	int32_t ResolveGltfTextureImageIndex(const tinygltf::Texture& texture)
	{
		if (texture.source >= 0)
		{
			return texture.source;
		}

		// Some texture formats keep their image source in an extension instead of
		// the core texture.source field. Extraction remains format-agnostic here;
		// stb_image decides below whether the encoded bytes can be decoded.
		constexpr const char* ImageSourceExtensions[] = {
			"KHR_texture_basisu",
			"EXT_texture_webp",
			"MSFT_texture_dds"
		};
		for (const char* extensionName : ImageSourceExtensions)
		{
			const auto extensionIt = texture.extensions.find(extensionName);
			if (extensionIt == texture.extensions.end() ||
				!extensionIt->second.IsObject() ||
				!extensionIt->second.Has("source"))
			{
				continue;
			}

			const tinygltf::Value& source = extensionIt->second.Get("source");
			if (source.IsInt())
			{
				return source.GetNumberAsInt();
			}
		}

		return -1;
	}

	bool ExtractTextureFromGltf(
		const std::string& filePath,
		int32_t textureIndex,
		Sailor::TextureImporter::ByteCode& outTexture,
		std::string& outDiagnostic)
	{
		outTexture.Clear();
		outDiagnostic.clear();

		tinygltf::TinyGLTF loader;
		GltfImporterUtils::ConfigureFileSystem(loader);
		loader.SetImagesAsIs(true);

		tinygltf::Model gltfModel;
		std::string error;
		std::string warning;
		if (!loader.LoadASCIIFromFile(
				&gltfModel,
				&error,
				&warning,
				filePath.c_str()))
		{
			outDiagnostic = !error.empty() ? error : warning;
			if (outDiagnostic.empty())
			{
				outDiagnostic = "tinygltf could not load the source document";
			}
			return false;
		}

		if (textureIndex < 0 ||
			static_cast<size_t>(textureIndex) >= gltfModel.textures.size())
		{
			outDiagnostic = "texture index is outside the glTF textures array";
			return false;
		}

		const int32_t imageIndex = ResolveGltfTextureImageIndex(
			gltfModel.textures[static_cast<size_t>(textureIndex)]);
		if (imageIndex < 0 ||
			static_cast<size_t>(imageIndex) >= gltfModel.images.size())
		{
			outDiagnostic = "texture does not reference a valid glTF image";
			return false;
		}

		const tinygltf::Image& image =
			gltfModel.images[static_cast<size_t>(imageIndex)];
		if (image.image.empty())
		{
			outDiagnostic = warning.empty() ?
				"referenced glTF image contains no encoded bytes" :
				warning;
			return false;
		}

		outTexture.Resize(image.image.size());
		memcpy(
			outTexture.GetData(),
			image.image.data(),
			image.image.size());
		return true;
	}
}

bool TextureImporter::CaptureCpuDecodeRequest(const TextureAssetInfo& assetInfo,
	CpuDecodeRequest& outRequest)
{
	outRequest = {};
	auto request = DescribeCpuTexture(assetInfo);
	FileRevision revision;
	if (!Utils::TryGetFileRevision(request.m_filepath, revision))
	{
		return false;
	}
	request.m_sourceRevisions.Add(request.m_filepath, revision);
	if (request.m_glbTextureIndex >= 0 && Utils::GetFileExtension(request.m_filepath) == "gltf")
	{
		// TinyGLTF reads external images and buffers while extracting an image.
		// Capture their revisions too; the document timestamp alone is insufficient.
		auto inputOwner = FileSystem::OpenRead(Workspace::PathFromUtf8(request.m_filepath));
		if (!inputOwner)
		{
			return false;
		}
		std::istream& input = *inputOwner;
		const auto document = nlohmann::json::parse(input, nullptr, false);
		if (document.is_discarded() || !document.is_object())
		{
			return false;
		}
		const auto folder = Workspace::PathFromUtf8(request.m_filepath).parent_path();
		for (const char* collection : { "buffers", "images" })
		{
			const auto entries = document.find(collection);
			if (entries == document.end() || !entries->is_array())
			{
				continue;
			}
			for (const auto& entry : *entries)
			{
				if (!entry.is_object())
				{
					continue;
				}
				const auto uri = entry.find("uri");
				if (uri == entry.end() || !uri->is_string())
				{
					continue;
				}
				const auto encoded = uri->get<std::string>();
				if (encoded.empty() || encoded.starts_with("data:"))
				{
					continue;
				}
				std::string decoded;
				if (!tinygltf::URIDecode(encoded, &decoded, nullptr))
				{
					return false;
				}
				const auto path = Workspace::PathToUtf8((folder / Workspace::PathFromUtf8(decoded)).lexically_normal());
				if (!Utils::TryGetFileRevision(path, revision))
				{
					return false;
				}
				request.m_sourceRevisions[path] = revision;
			}
		}
	}
	if (!HasCurrentTextureSources(request))
	{
		return false;
	}
	outRequest = std::move(request);
	return true;
}

bool TextureImporter::DecodeTextureCpu(const CpuDecodeRequest& request, ByteCode& decodedData,
	int32_t& width, int32_t& height, uint32_t& mipLevels)
{
	decodedData.Clear();
	width = height = 0;
	mipLevels = 1u;
	if (!HasCurrentTextureSources(request))
	{
		return false;
	}
	const bool decoded = ImportTexture(request, decodedData, width, height, mipLevels);
	if (!decoded || !HasCurrentTextureSources(request))
	{
		decodedData.Clear();
		width = height = 0;
		mipLevels = 1u;
		return false;
	}
	return true;
}

Texture::Texture(FileId uid) : Object(uid) {}
Texture::~Texture() = default;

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

bool Texture::IsReady() const
{
	const auto image = GetRHI();
	return image && image->IsReady();
}

TextureImporter::TextureImporter(TextureAssetInfoHandler* infoHandler)
{
	SAILOR_PROFILE_FUNCTION();
	m_allocator = ObjectAllocatorPtr::Make(EAllocationPolicy::SharedMemory_MultiThreaded);
	const auto& quality = App::GetActiveGraphicsSettings();
	if (quality.m_textureStreamingBudgetMiB)
	{
		m_streaming = TUniquePtr<TextureStreaming::Controller>::Make();
		m_streaming->m_stats.m_budgetBytes = uint64_t(quality.m_textureStreamingBudgetMiB) << 20u;
		m_streaming->m_stats.m_hysteresisBytes = uint64_t(quality.m_textureStreamingHysteresisMiB) << 20u;
	}
	infoHandler->Subscribe(this);

	auto& driver = RHI::Renderer::GetDriver();

	m_textureSamplersBindings = driver->CreateShaderBindings();

	TVector<RHI::RHITexturePtr> defaultTextures(1);
	defaultTextures[0] = driver->GetDefaultTexture();

	m_textureSamplersCurrentIndex = 1;

#if defined(__APPLE__)
	// Keep global indices on the CPU. Metal draws bind dense, batch-local arrays.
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
#else
	driver->AddSamplerToShaderBindings(m_textureSamplersBindings, "textureSamplers"_h, defaultTextures, 0, true, static_cast<uint32_t>(MaxTexturesInScene));
#endif
	m_textureSamplersBindings->RecalculateCompatibility();

	m_textureSamplerSlotRevisions.Resize(1);
	m_textureSamplerSlotRevisions[0] = m_textureSamplersBindings->GetDescriptorRevision();
}

TextureImporter::~TextureImporter()
{
	for (auto& instance : m_textures)
	{
		instance.m_second.m_texture.DestroyObject(m_allocator);
	}
}

TexturePtr TextureImporter::GetLoadedTexture(FileId uid)
{
	TextureEntry entry;
	m_textures.TryGet(uid, entry);
	return entry.m_texture;
}

Tasks::TaskPtr<TexturePtr> TextureImporter::GetLoadPromise(FileId uid)
{
	TextureEntry entry;
	m_textures.TryGet(uid, entry);
	return entry.m_load;
}

Tasks::TaskPtr<TVector<TextureImporter::CpuTextureSnapshot>> TextureImporter::CaptureCpuTextures(
	const TVector<TexturePtr>& textures)
{
	if (textures.IsEmpty())
	{
		return Tasks::TaskPtr<TVector<CpuTextureSnapshot>>::Make(TVector<CpuTextureSnapshot>{});
	}

	m_textures.LockAll();
	TVector<TexturePtr> loaded;
	TVector<Tasks::ITaskPtr> previous;
	loaded.Reserve(textures.Num());
	for (const auto& texture : textures)
	{
		TextureEntry* entry = nullptr;
		if (texture && m_textures.Find(texture->GetFileId(), entry))
		{
			loaded.Add(entry->m_texture);
			previous.Add(entry->m_lastAccess);
		}
		else
		{
			loaded.Add({});
		}
	}
	auto capture = Tasks::CreateTask<TVector<CpuTextureSnapshot>>("Capture texture CPU state"_h,
		[textures, loaded]()
		{
			TVector<CpuTextureSnapshot> snapshots;
			snapshots.Reserve(textures.Num());
			for (size_t i = 0; i < textures.Num(); ++i)
			{
				auto texture = textures[i];
				if (loaded[i] && (loaded[i]->HasCpuData() || !texture || !texture->HasCpuData()))
				{
					texture = loaded[i];
				}
				CpuTextureSnapshot snapshot;
				if (texture)
				{
					snapshot.m_pixels = texture->m_decodedData;
					snapshot.m_width = texture->m_width;
					snapshot.m_height = texture->m_height;
					snapshot.m_source = texture->m_cpuSource;
					if (auto image = texture->GetRHI())
					{
						snapshot.m_clamping = image->GetClamping();
					}
				}
				snapshots.Add(std::move(snapshot));
			}
			return snapshots;
		}, EThreadType::RHI);
	for (const auto& task : previous)
	{
		capture->Join(task);
	}
	for (const auto& texture : textures)
	{
		TextureEntry* entry = nullptr;
		if (texture && m_textures.Find(texture->GetFileId(), entry))
		{
			entry->m_lastAccess = capture;
		}
	}
	m_textures.UnlockAll();
	capture->Run();
	return capture;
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
	m_textureSamplersLock.Lock();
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
	m_textureSamplersLock.Unlock();
	return revision;
}

uint64_t TextureImporter::CalculateTextureSamplersRevision(
	const TVector<uint32_t>& requestedIndices) const
{
	size_t result = Fnv1aOffsetBasis;
	m_textureSamplersLock.Lock();
	if (!m_textureSamplersBindings)
	{
		m_textureSamplersLock.Unlock();
		return 0ull;
	}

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
	m_textureSamplersLock.Unlock();
	return static_cast<uint64_t>(result);
}

bool TextureImporter::RegisterTextureSamplerBinding(RHI::RHITexturePtr texture, size_t& outIndex)
{
	outIndex = 0;
	if (!texture)
	{
		return false;
	}

	m_textureSamplersLock.Lock();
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

	m_textureSamplersLock.Unlock();
	return bRegistered;
}

bool TextureImporter::UpdateTextureSamplerBinding(RHI::RHITexturePtr texture, uint32_t index)
{
	if (!IsUserTextureSamplerIndexValid(index) || !texture)
	{
		return false;
	}

	m_textureSamplersLock.Lock();
	const bool bUpdated = UpdateTextureSamplerBindingLocked(std::move(texture), index);
	m_textureSamplersLock.Unlock();
	return bUpdated;
}

bool TextureImporter::UpdateTextureSamplerBindingLocked(RHI::RHITexturePtr texture, uint32_t index)
{
#if defined(__APPLE__)
	if (!texture->m_vulkan.m_imageView)
	{
		return false;
	}
	m_textureSamplersBindings->GetOrAddShaderBinding("textureSamplers"_h)->SetTextureBinding(index, std::move(texture));
	m_textureSamplersBindings->AdvanceDescriptorRevision();
	const uint64_t currentRevision = m_textureSamplersBindings->GetDescriptorRevision();
#else
	const uint64_t previousRevision = m_textureSamplersBindings->GetDescriptorRevision();
	RHI::Renderer::GetDriver()->UpdateShaderBinding(m_textureSamplersBindings, "textureSamplers"_h, texture, index);
	const uint64_t currentRevision = m_textureSamplersBindings->GetDescriptorRevision();

	if (currentRevision == previousRevision)
	{
		return false;
	}
#endif

	if (m_textureSamplerSlotRevisions.Num() <= index)
	{
		m_textureSamplerSlotRevisions.Resize(index + 1);
	}
	m_textureSamplerSlotRevisions[index] = currentRevision;
	return true;
}

void TextureImporter::OnUpdateAssetInfo(AssetInfoPtr inAssetInfo, bool bWasExpired)
{
	SAILOR_PROFILE_FUNCTION();
	auto* assetInfo = dynamic_cast<TextureAssetInfo*>(inAssetInfo);
	if (!bWasExpired || !assetInfo)
	{
		return;
	}
	auto texture = GetLoadedTexture(assetInfo->GetFileId());
	if (!texture)
	{
		return;
	}

	auto* registry = App::GetSubmodule<AssetRegistry>();
	const auto token = registry->BeginAssetProcessing(assetInfo);
	const auto uid = assetInfo->GetFileId();
	const bool bIsRenderTexture =
		Utils::GetFileExtension(assetInfo->GetAssetFilename().c_str()) == "rendertexture";
	auto& entry = m_textures.At_Lock(uid);
	entry.m_bCpuBuffersRequested = assetInfo->ShouldKeepCpuBuffers() && !bIsRenderTexture;
	if (token)
	{
		entry.m_load = CreateTextureTask(texture, *assetInfo, false, true, entry.m_lastAccess, !entry.m_bPinned);
	}
	else
	{
		// Rejected reloads still preserve the publication/read ordering for this texture.
		entry.m_load = Tasks::CreateTask<TexturePtr>("Reject texture reload"_h, []() { return TexturePtr{}; }, EThreadType::RHI);
		entry.m_load->Join(entry.m_lastAccess);
	}
	entry.m_lastAccess = entry.m_load;
	auto task = entry.m_load;
	m_textures.Unlock(uid);
	auto acknowledge = Tasks::CreateTask<bool>("Acknowledge texture reload"_h, [registry, token, task]()
		{
			const bool succeeded = task->GetResult().IsValid();
			registry->CompleteAssetProcessing(token, succeeded);
			return succeeded;
		});
	acknowledge->Join(task);
	registry->TrackScanProcessingTask(acknowledge);
	task->Run();
	acknowledge->Run();
}

void TextureImporter::OnImportAsset(AssetInfoPtr assetInfo)
{
}

bool TextureImporter::IsTextureLoaded(FileId uid) const
{
	return m_textures.ContainsKey(uid);
}

bool TextureImporter::ImportTexture(FileId uid, ByteCode& decodedData, int32_t& width, int32_t& height, uint32_t& mipLevels)
{
	if (auto* assetInfo = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<TextureAssetInfoPtr>(uid))
	{
		return ImportTexture(DescribeCpuTexture(*assetInfo), decodedData, width, height, mipLevels);
	}
	return false;
}

bool TextureImporter::ImportTexture(const CpuDecodeRequest& request, ByteCode& decodedData,
	int32_t& width, int32_t& height, uint32_t& mipLevels)
{
	const std::string ext = Utils::GetFileExtension(request.m_filepath.c_str());
	if (ext == "rendertexture")
	{
		return false;
	}
	SAILOR_PROFILE_FUNCTION();
	ByteCode rawBuffer;

	if (request.m_glbTextureIndex != -1)
	{
		const std::string extension =
			Utils::GetFileExtension(request.m_filepath.c_str());
		const bool bIsGlb = extension == "glb";
		const bool bIsGltf = extension == "gltf";

		if (!bIsGlb && !bIsGltf)
		{
			return false;
		}

		std::string extractionDiagnostic;
		const bool bExtracted = bIsGlb ?
			ExtractTextureFromGLB(
				request.m_filepath.c_str(),
				request.m_glbTextureIndex,
				rawBuffer) :
			ExtractTextureFromGltf(
				request.m_filepath,
				request.m_glbTextureIndex,
				rawBuffer,
				extractionDiagnostic);
		if (!bExtracted && extractionDiagnostic.empty())
		{
			extractionDiagnostic = bIsGlb ?
				"GLB extraction failed" :
				"glTF extraction failed";
		}

		if (!bExtracted)
		{
			SAILOR_LOG_ERROR(
				"Cannot extract texture %d from model source '%s' for asset %s: %s",
				request.m_glbTextureIndex,
				request.m_filepath.c_str(),
				request.m_fileId.ToString().c_str(),
				extractionDiagnostic.c_str());
			return false;
		}
	}
	else if (!FileSystem::ReadBinary(Workspace::PathFromUtf8(request.m_filepath), rawBuffer))
	{
		return false;
	}

	if (rawBuffer.IsEmpty() || rawBuffer.Num() > static_cast<size_t>((std::numeric_limits<int>::max)()))
	{
		return false;
	}

	const auto* bytes = rawBuffer.GetData();
	const int size = static_cast<int>(rawBuffer.Num());
	int channels = 0;
	if (request.m_bDecodeAsFloat && stbi_is_16_bit_from_memory(bytes, size) &&
		stbi_info_from_memory(bytes, size, &width, &height, &channels) && channels == STBI_grey)
	{
		// A linear height field must keep the low byte. stb's LDR-to-float
		// conversion otherwise reads eight bits and applies a color gamma.
		auto* samples = stbi_load_16_from_memory(bytes, size, &width, &height, &channels, STBI_grey);
		if (!samples)
		{
			return false;
		}
		const size_t pixelCount = static_cast<size_t>(width) * height;
		decodedData.Resize(pixelCount * 4u * sizeof(float));
		for (size_t index = 0; index < pixelCount; ++index)
		{
			const float value = static_cast<float>(samples[index]) / 65535.0f;
			const float rgba[] = { value, value, value, 1.0f };
			memcpy(decodedData.GetData() + index * sizeof(rgba), rgba, sizeof(rgba));
		}
		stbi_image_free(samples);
	}
	else
	{
		void* pixels = request.m_bDecodeAsFloat ?
			static_cast<void*>(stbi_loadf_from_memory(bytes, size, &width, &height, &channels, STBI_rgb_alpha)) :
			static_cast<void*>(stbi_load_from_memory(bytes, size, &width, &height, &channels, STBI_rgb_alpha));
		if (!pixels)
		{
			return false;
		}
		const size_t bytesPerPixel = 4u * (request.m_bDecodeAsFloat ? sizeof(float) : sizeof(stbi_uc));
		const size_t byteCount = static_cast<size_t>(width) * height * bytesPerPixel;
		decodedData.Resize(byteCount);
		memcpy(decodedData.GetData(), pixels, byteCount);
		stbi_image_free(pixels);
	}
	mipLevels = request.m_bGenerateMips ? static_cast<uint32_t>(std::floor(std::log2(std::max(width, height)))) + 1 : 1;
	return true;
}

bool TextureImporter::DecodeTextureCpu(FileId uid, ByteCode& decodedData,
	int32_t& width, int32_t& height, uint32_t& mipLevels)
{
	return ImportTexture(uid, decodedData, width, height, mipLevels);
}

Tasks::TaskPtr<TextureImporter::CpuTextureSnapshot> TextureImporter::LoadCpuTexture(FileId uid)
{
	auto* info = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<TextureAssetInfoPtr>(uid);
	if (info && Utils::GetFileExtension(info->GetAssetFilename().c_str()) == "rendertexture")
	{
		return {};
	}
	CpuDecodeRequest source;
	if (!info || !CaptureCpuDecodeRequest(*info, source)) return {};
	const auto clamping = info->GetClamping();
	auto& entry = m_cpuTextures.At_Lock(uid);
	if (entry.m_load && entry.m_source == source && entry.m_clamping == clamping)
	{
		auto task = entry.m_load;
		m_cpuTextures.Unlock(uid);
		return task;
	}
	entry.m_source = source;
	entry.m_clamping = clamping;
	entry.m_load = Tasks::CreateTask<CpuTextureSnapshot>("Decode CPU texture"_h,
		[source = std::move(source), clamping, decode = m_decodeTexture]()
		{
			CpuTextureSnapshot result;
			result.m_source = source;
			result.m_clamping = clamping;
			ByteCode pixels;
			uint32_t mipLevels = 1;
			if (decode(source, pixels, result.m_width, result.m_height, mipLevels) && HasCurrentTextureSources(source))
			{
				result.m_pixels = TSharedPtr<ByteCode>::Make(std::move(pixels));
			}
			else
			{
				SAILOR_LOG_ERROR("Cannot decode CPU texture '%s': decoding failed or the source changed.", source.m_filepath.c_str());
			}
			return result;
		});
	auto task = entry.m_load;
	m_cpuTextures.Unlock(uid);
	task->Run();
	return task;
}

bool TextureImporter::LoadTexture_Immediate(FileId uid, TexturePtr& outTexture)
{
	auto task = LoadTexture(uid, outTexture);
	if (!task)
	{
		outTexture = nullptr;
		return false;
	}

	task->Wait();
	return task->GetResult().IsValid();
}

namespace
{
	TSharedPtr<TextureStreaming::Image> ReadTextureLevel(const TextureImporter::CpuDecodeRequest& source,
		RHI::ETextureFormat format, uint32_t mip, auto decode, uint32_t previewSize = TextureStreaming::PreviewSize)
	{
		auto image = TSharedPtr<TextureStreaming::Image>::Make();
		TextureStreaming::MipCache cache;
		if (mip != 0u)
		{
			size_t revision = source.m_fileId.GetHash();
			HashCombine(revision, source.m_glbTextureIndex, source.m_filepath);
			for (const auto& file : source.m_sourceRevisions)
			{
				HashCombine(revision, file.m_first, file.m_second->m_modificationTimeNanoseconds);
			}
			cache.m_path = App::GetWorkspaceContext().GetCache() / "TextureMips" /
				(std::to_string(source.m_fileId.GetHash()) + ".mips");
			cache.m_revision = revision;
			cache.m_previewSize = previewSize;
			cache.m_srgb = format == RHI::ETextureFormat::R8G8B8A8_SRGB;
			if (HasCurrentTextureSources(source) && cache.Read(mip, *image))
			{
				return image;
			}
		}
		if (!decode(source, image->m_pixels, image->m_width, image->m_height, image->m_mipLevels) ||
			(mip != 0u && !cache.Prepare(mip, *image)))
		{
			return {};
		}
		return image;
	}

	RHI::RHITexturePtr UploadTextureLevel(const TextureStreaming::Image& data,
		RHI::ETextureFormat format, RHI::ETextureFiltration filtration, RHI::ETextureClamping clamping,
		RHI::ETextureUsageFlags usage, RHI::ESamplerReductionMode reduction)
	{
		const auto extent = glm::ivec3((std::max)(1, data.m_width >> data.m_mip),
			(std::max)(1, data.m_height >> data.m_mip), 1);
		return RHI::Renderer::GetDriver()->CreateTexture(data.m_pixels.GetData(), data.m_pixels.Num(),
			extent, data.m_mipLevels - data.m_mip, RHI::ETextureType::Texture2D, format, filtration, clamping, usage, reduction);
	}
}

Tasks::TaskPtr<TexturePtr> TextureImporter::CreateTextureTask(
	TexturePtr texture, const TextureAssetInfo& assetInfo, bool bCpuOnly, bool bHotReload,
	const Tasks::ITaskPtr& previous, bool bMaterial)
{
	const std::string ext = Utils::GetFileExtension(assetInfo.GetAssetFilename().c_str());
	if (ext == "rendertexture")
	{
		return CreateRenderTextureTask(texture, assetInfo, bCpuOnly, bHotReload, previous);
	}
	CpuDecodeRequest source;
	if (!CaptureCpuDecodeRequest(assetInfo, source))
	{
		// A failed request still joins the preceding publication.
		source = DescribeCpuTexture(assetInfo);
	}
	const auto format = assetInfo.GetFormat();
	const auto filtration = assetInfo.GetFiltration();
	const auto clamping = assetInfo.GetClamping();
	const auto reduction = assetInfo.GetSamplerReduction();
	const auto usage = assetInfo.ShouldSupportStorageBinding() ?
		DefaultTextureUsage | RHI::ETextureUsageBit::Storage_Bit : DefaultTextureUsage;
	const bool bKeepCpu = assetInfo.ShouldKeepCpuBuffers();

	const bool stream = m_streaming && bMaterial && !bKeepCpu && !bCpuOnly && source.m_bGenerateMips &&
		!assetInfo.ShouldSupportStorageBinding() && reduction == RHI::ESamplerReductionMode::Average &&
		(format == RHI::ETextureFormat::R8G8B8A8_SRGB || format == RHI::ETextureFormat::R8G8B8A8_UNORM);
	using Data = TextureStreaming::Image;
	auto decode = Tasks::CreateTask<TSharedPtr<Data>>("Decode texture"_h,
		[source, format, stream, decodeTexture = m_decodeTexture,
			preview = stream ? m_streaming->m_previewSize.load() : 0u]()
		{
			return ReadTextureLevel(source, format, stream ? TextureStreaming::NoMip : 0u, decodeTexture, preview);
		}, EThreadType::Worker);
	auto ready = decode->Then<TSharedPtr<Data>>(
		[source](TSharedPtr<Data> data)
		{
			if (!data || data->m_pixels.IsEmpty() || !HasCurrentTextureSources(source))
			{
				data.Clear();
			}
			return data;
		}, "Check texture sources"_h, EThreadType::Worker);
	// Decodes may overlap; check freshness after the preceding publication without doing file I/O on RHI.
	if (previous)
	{
		ready->Join(previous);
	}
	auto publish = ready->Then<TexturePtr>(
		[this, texture, source, format, filtration, clamping, reduction, usage,
			bCpuOnly, bKeepCpu, bHotReload, stream](TSharedPtr<Data> data) mutable
		{
			if (!data)
			{
				SAILOR_LOG_ERROR("Cannot load texture '%s': decoding failed or the source changed.",
					source.m_filepath.c_str());
				return TexturePtr{};
			}

			if (bCpuOnly)
			{
				if (texture->m_cpuSource != source)
				{
					SAILOR_LOG_ERROR("Cannot retain CPU texture '%s': reload its changed GPU source first.",
						source.m_filepath.c_str());
					return TexturePtr{};
				}
				if (!texture->HasCpuData())
				{
					texture->SetDecodedData(std::move(data->m_pixels));
				}
				return texture;
			}

			auto& driver = RHI::Renderer::GetDriver();
			auto rhi = UploadTextureLevel(*data, format, filtration, clamping, usage, reduction);
			if (!rhi)
			{
				return TexturePtr{};
			}
			driver->SetDebugName(rhi, source.m_filepath);

			size_t index = 0;
			m_textureSamplersIndices.TryGet(source.m_fileId, index);
			if (IsUserTextureSamplerIndexValid(index))
			{
				if (!UpdateTextureSamplerBinding(rhi, static_cast<uint32_t>(index)))
				{
					return TexturePtr{};
				}
			}
			else
			{
				if (!RegisterTextureSamplerBinding(rhi, index))
				{
					SAILOR_LOG_ERROR("Cannot register texture sampler '%s'.", source.m_filepath.c_str());
					return TexturePtr{};
				}
				m_textureSamplersIndices.At_Lock(source.m_fileId) = index;
				m_textureSamplersIndices.Unlock(source.m_fileId);
			}

			texture->m_residency.Clear();
			texture->m_pinnedBytes = stream ? 0 : rhi->GetSize();
			if (stream)
			{
				auto resident = TSharedPtr<TextureStreaming::Resident>::Make();
				resident->m_source = source;
				resident->m_format = format;
				resident->m_filtration = filtration;
				resident->m_clamping = clamping;
				resident->m_reduction = reduction;
				resident->m_width = data->m_width;
				resident->m_height = data->m_height;
				resident->m_slot = static_cast<uint32_t>(index);
				resident->SetResident(data->m_mip, rhi->GetSize());
				texture->m_residency = std::move(resident);
				texture->m_streamingSlot.store(static_cast<uint32_t>(index), std::memory_order_release);
				texture->m_rhiTexture.Clear();
			}
			else
			{
				texture->m_rhiTexture = std::move(rhi);
				texture->m_streamingSlot.store(0, std::memory_order_release);
			}
			texture->m_width = data->m_width;
			texture->m_height = data->m_height;
			texture->m_mipLevels = data->m_mipLevels;
			texture->m_cpuSource = source;
			texture->SetDecodedData(bKeepCpu ? std::move(data->m_pixels) : ByteCode{});
			if (bHotReload)
			{
				texture->TraceHotReload(nullptr);
			}
			return texture;
		}, "Publish texture"_h, EThreadType::RHI);
	return publish->ToTaskWithResult();
}

Tasks::TaskPtr<TexturePtr> TextureImporter::LoadTexture(FileId uid, TexturePtr& outTexture, bool bMaterial)
{
	SAILOR_PROFILE_FUNCTION();
	auto* assetInfo = App::GetSubmodule<AssetRegistry>()->GetAssetInfoPtr<TextureAssetInfoPtr>(uid);
	if (!assetInfo)
	{
		outTexture = nullptr;
		return {};
	}
	const bool bIsRenderTexture =
		Utils::GetFileExtension(assetInfo->GetAssetFilename().c_str()) == "rendertexture";

	auto& entry = m_textures.At_Lock(uid);
	auto& promise = entry.m_load;
	auto& texture = entry.m_texture;
	const bool bKeepCpu = assetInfo->ShouldKeepCpuBuffers() && !bIsRenderTexture;
	const bool bPending = promise && !promise->IsFinished();
	const bool pin = m_streaming && !bMaterial && texture &&
		(bPending ? !entry.m_bPinned : texture->IsStreamed());
	entry.m_bPinned |= !bMaterial;
	bool bCpuOnly = false;
	if (bPending && !pin)
	{
		if (!bKeepCpu || entry.m_bCpuBuffersRequested)
		{
			outTexture = texture;
			auto task = promise;
			m_textures.Unlock(uid);
			return task;
		}
		bCpuOnly = true;
	}
	else if (auto image = !pin && texture ? texture->GetRHI() : RHI::RHITexturePtr{};
		image && !image->HasInitializationFailed())
	{
		if (!bKeepCpu || texture->HasCpuData())
		{
			outTexture = texture;
			auto task = Tasks::TaskPtr<TexturePtr>::Make(texture);
			m_textures.Unlock(uid);
			return task;
		}
		bCpuOnly = true;
	}
	else if (!texture)
	{
		texture = TexturePtr::Make(m_allocator, uid);
	}

	entry.m_bCpuBuffersRequested = bKeepCpu;
	promise = CreateTextureTask(texture, *assetInfo, bCpuOnly, pin, entry.m_lastAccess, !entry.m_bPinned);
	entry.m_lastAccess = promise;
	outTexture = texture;
	auto task = promise;
	m_textures.Unlock(uid);
	task->Run();
	return task;
}

Tasks::TaskPtr<TexturePtr> TextureImporter::CreateRenderTextureTask(
	TexturePtr texture, const TextureAssetInfo& assetInfo, bool bCpuOnly, bool bHotReload,
	const Tasks::ITaskPtr& previous)
{
	if (bCpuOnly)
	{
		auto reject = Tasks::CreateTask<TexturePtr>("Reject CPU-only rendertexture"_h,
			[]() { return TexturePtr{}; }, EThreadType::RHI);
		if (previous)
		{
			reject->Join(previous);
		}
		return reject->ToTaskWithResult();
	}

	CpuDecodeRequest source;
	if (!CaptureCpuDecodeRequest(assetInfo, source))
	{
		source = DescribeCpuTexture(assetInfo);
	}

	const auto filtration = assetInfo.GetFiltration();
	const auto clamping = assetInfo.GetClamping();
	const auto reduction = assetInfo.GetSamplerReduction();

	struct Data
	{
		RenderTextureDescriptor m_descriptor;
		bool m_bParsed = false;
	};

	auto parse = Tasks::CreateTask<TSharedPtr<Data>>("Parse rendertexture"_h,
		[source]()
		{
			auto data = TSharedPtr<Data>::Make();
			if (!HasCurrentTextureSources(source))
			{
				return data;
			}
			try
			{
				auto stream = FileSystem::OpenRead(Workspace::PathFromUtf8(source.m_filepath));
				if (!stream)
				{
					SAILOR_LOG_ERROR("Cannot open rendertexture '%s'.", source.m_filepath.c_str());
					return data;
				}
				auto node = YAML::Load(*stream);
				data->m_descriptor.Deserialize(node);
				if (!HasCurrentTextureSources(source))
				{
					return data;
				}
				data->m_bParsed = true;
			}
			catch (const YAML::Exception& e)
			{
				SAILOR_LOG_ERROR("Cannot parse rendertexture '%s': %s",
					source.m_filepath.c_str(), e.what());
			}
			return data;
		}, EThreadType::Worker);

	auto ready = parse->Then<TSharedPtr<Data>>(
		[source](TSharedPtr<Data> data)
		{
			if (!data->m_bParsed || !HasCurrentTextureSources(source))
			{
				data.Clear();
			}
			return data;
		}, "Check rendertexture sources"_h, EThreadType::Worker);

	if (previous)
	{
		ready->Join(previous);
	}

	auto publish = ready->Then<TexturePtr>(
		[this, texture, source, filtration, clamping, reduction, bHotReload](TSharedPtr<Data> data) mutable
		{
			if (!data)
			{
				SAILOR_LOG_ERROR("Cannot load rendertexture '%s': parse failed or the source changed.",
					source.m_filepath.c_str());
				return TexturePtr{};
			}

			auto& driver = RHI::Renderer::GetDriver();
			auto cmd = driver->CreateCommandList(false, RHI::ECommandListQueue::Graphics);
			if (!cmd)
			{
				return TexturePtr{};
			}
			RHI::Renderer::GetDriverCommands()->BeginCommandList(cmd, true);
			auto rhi = driver->CreateRenderTarget(
				cmd,
				glm::ivec2(static_cast<int>(data->m_descriptor.m_width),
					static_cast<int>(data->m_descriptor.m_height)),
				1,
				data->m_descriptor.m_format,
				filtration,
				clamping,
				DefaultTextureUsage | RHI::ETextureUsageBit::ColorAttachment_Bit,
				reduction);
			if (!rhi)
			{
				return TexturePtr{};
			}
			RHI::Renderer::GetDriverCommands()->ImageMemoryBarrier(cmd, rhi, RHI::EImageLayout::ShaderReadOnlyOptimal);
			rhi->ForceSetDefaultLayout(RHI::EImageLayout::ShaderReadOnlyOptimal);
			RHI::Renderer::GetDriverCommands()->EndCommandList(cmd);
			auto fence = RHI::RHIFencePtr::Make();
			driver->TrackDelayedInitialization(rhi.GetRawPtr(), fence);
			if (!driver->SubmitCommandList(cmd, fence))
			{
				return TexturePtr{};
			}
			driver->SetDebugName(rhi, source.m_filepath);

			size_t index = 0;
			m_textureSamplersIndices.TryGet(source.m_fileId, index);
			if (IsUserTextureSamplerIndexValid(index))
			{
				if (!UpdateTextureSamplerBinding(rhi, static_cast<uint32_t>(index)))
				{
					return TexturePtr{};
				}
			}
			else
			{
				if (!RegisterTextureSamplerBinding(rhi, index))
				{
					SAILOR_LOG_ERROR("Cannot register rendertexture sampler '%s'.",
						source.m_filepath.c_str());
					return TexturePtr{};
				}
				m_textureSamplersIndices.At_Lock(source.m_fileId) = index;
				m_textureSamplersIndices.Unlock(source.m_fileId);
			}

			texture->m_rhiTexture = std::move(rhi);
			texture->m_width = static_cast<int32_t>(data->m_descriptor.m_width);
			texture->m_height = static_cast<int32_t>(data->m_descriptor.m_height);
			texture->m_mipLevels = 1;
			texture->m_cpuSource = source;
			texture->SetDecodedData(ByteCode{});
			if (bHotReload)
			{
				texture->TraceHotReload(nullptr);
			}
			return texture;
		}, "Publish rendertexture"_h, EThreadType::RHI);

	return publish->ToTaskWithResult();
}

size_t TextureImporter::GetTextureIndex(FileId uid)
{
	size_t res = m_textureSamplersIndices.At_Lock(uid);
	m_textureSamplersIndices.Unlock(uid);

	return res;
}

bool TextureImporter::LoadAsset(FileId uid, TObjectPtr<Object>& out, bool bImmediate)
{
	TexturePtr outAsset;
	if (bImmediate)
	{
		bool bRes = LoadTexture_Immediate(uid, outAsset);
		out = outAsset;
		return bRes;
	}

	LoadTexture(uid, outAsset);
	out = outAsset;

	return true;
}

void TextureImporter::CollectGarbage()
{
	const bool sample = m_streaming && m_streaming->m_bSampled;
	uint64_t pinnedBytes = 0;
	m_textures.LockAll();
	for (auto& entry : m_textures)
	{
		if (entry.m_second.m_load && entry.m_second.m_load->IsFinished())
		{
			entry.m_second.m_load.Clear();
		}
		if (entry.m_second.m_lastAccess && entry.m_second.m_lastAccess->IsFinished())
		{
			entry.m_second.m_lastAccess.Clear();
		}
		auto& item = entry.m_second;
		if ((sample || !m_streaming) && !item.m_load && item.m_texture)
		{
			pinnedBytes += item.m_texture->m_pinnedBytes;
			if (sample && item.m_texture->m_residency)
			{
				// A failed direct load leaves the last good streamed image in place.
				item.m_bPinned = false;
				m_streaming->m_active.Add(item.m_texture->m_residency);
			}
		}
	}
	m_textures.UnlockAll();

	if (sample)
	{
		m_streaming->m_stats.m_pinnedBytes = pinnedBytes;
		ProcessStreaming();
		m_streaming->m_plan.Clear(false);
		m_streaming->m_active.Clear(false);
		m_streaming->m_bSampled = false;
	}
	if (sample || !m_streaming)
	{
		m_textureAssetBytes.store(pinnedBytes + (sample ? m_streaming->m_stats.m_residentBytes : 0), std::memory_order_relaxed);
	}
	CollectPendingUnloads();
}

void TextureImporter::ProcessStreaming()
{
	using namespace TextureStreaming;
	auto& c = *m_streaming;
	auto& stats = c.m_stats;
	const auto available = c.ChooseMips();

	// A reload can replace the residency record while a worker is reading the mip.
	// Only the current record may publish, and only once the GPU upload is usable.
	auto publish = [&](Resident& t, uint32_t mip, const RHI::RHITexturePtr& replacement)
		{
			const auto id = t.m_source.m_fileId;
			TextureEntry* entry = nullptr;
			if (m_textures.Find_Lock(id, entry) && !entry->m_load && !entry->m_bPinned &&
				entry->m_texture && entry->m_texture->m_residency.GetRawPtr() == &t)
			{
				auto previous = entry->m_texture->GetRHI();
				if (UpdateTextureSamplerBinding(replacement, t.m_slot))
				{
					if (t.m_residentMip != NoMip && previous)
					{
						c.m_retiring.Add(std::move(previous));
					}
					if (mip == NoMip)
					{
						++stats.m_evictions;
						if (entry->m_texture.GetNumRetainedReferences() == 1)
						{
							UnloadAsset(id);
						}
					}
					else if (mip < t.m_residentMip)
					{
						++stats.m_promotions;
					}
					else
					{
						++stats.m_demotions;
					}
					t.SetResident(mip, mip == NoMip ? 0 : replacement->GetSize());
				}
				else
				{
					t.m_retryAt = c.m_time + IdleSeconds;
					++stats.m_failures;
				}
			}
			m_textures.Unlock(id);
		};

	for (const auto& active : c.m_active)
	{
		auto& t = *active;
		if (t.m_upload && t.m_upload->IsFinished())
		{
			const auto next = t.m_upload->GetResult();
			if (!next || next->HasInitializationFailed())
			{
				t.m_upload.Clear();
				t.m_retryAt = c.m_time + IdleSeconds;
				++stats.m_failures;
			}
			else if (next->IsReady())
			{
				if (t.m_pendingMip == t.NextMip() && t.m_targetMip != t.m_residentMip)
				{
					publish(t, t.m_pendingMip, next);
				}
				t.m_upload.Clear();
			}
		}
		if (!t.m_upload && t.m_targetMip == NoMip && t.m_residentMip != NoMip && t.m_retryAt <= c.m_time)
		{
			publish(t, NoMip, RHI::Renderer::GetDriver()->GetDefaultTexture());
		}
		stats.m_resident += t.m_residentMip != NoMip;
		stats.m_residentBytes += t.m_residentBytes;
		stats.m_shadowOnlyBytes += t.m_bShadowOnly ? t.m_residentBytes : 0;
		if (t.m_upload)
		{
			stats.m_pendingBytes += t.Bytes(t.m_pendingMip);
			++stats.m_pending;
		}
	}
	c.PrepareUploads();
	for (State* item : c.m_plan)
	{
		auto& t = *static_cast<Resident*>(item);
		if (stats.m_pending >= 6u)
		{
			break;
		}
		if (t.m_upload || c.m_time < t.m_retryAt)
		{
			continue;
		}
		const uint32_t mip = t.NextMip();
		const uint64_t reservation = t.Bytes(mip);
		const uint64_t committed = stats.m_residentBytes + stats.m_pendingBytes + stats.m_retiringBytes;
		const bool refinement = t.m_residentMip != NoMip && mip < t.m_residentMip;
		if (committed + reservation > available &&
			(stats.m_pending || (refinement && committed - t.m_residentBytes + reservation > available)))
		{
			continue;
		}

		const auto id = t.m_source.m_fileId;
		TextureEntry* entry = nullptr;
		if (!m_textures.Find_Lock(id, entry) || entry->m_lastAccess || entry->m_bPinned ||
			!entry->m_texture || entry->m_texture->m_residency.GetRawPtr() != &t)
		{
			m_textures.Unlock(id);
			continue;
		}
		const auto source = t.m_source;
		auto decode = Tasks::CreateTask<TSharedPtr<Image>>("Read texture mip"_h,
			[source, format = t.m_format, mip, decodeTexture = m_decodeTexture]()
			{
				auto image = ReadTextureLevel(source, format, mip, decodeTexture);
				return image && HasCurrentTextureSources(source) ? image : TSharedPtr<Image>{};
			}, EThreadType::Worker);
		auto upload = decode->Then<RHI::RHITexturePtr>(
			[format = t.m_format, filtration = t.m_filtration, clamping = t.m_clamping,
				reduction = t.m_reduction, name = source.m_filepath](TSharedPtr<Image> image)
			{
				if (!image)
				{
					return RHI::RHITexturePtr{};
				}
				auto result = UploadTextureLevel(*image, format, filtration, clamping, DefaultTextureUsage, reduction);
				if (result)
				{
					RHI::Renderer::GetDriver()->SetDebugName(result, name);
				}
				return result;
			}, "Upload texture mip"_h, EThreadType::RHI);
		t.m_pendingMip = mip;
		t.m_upload = upload->ToTaskWithResult();
		entry->m_lastAccess = t.m_upload;
		m_textures.Unlock(id);
		t.m_upload->Run();
		stats.m_pendingBytes += reservation;
		++stats.m_pending;
	}
}

bool TextureImporter::TryUnloadAsset(FileId uid, bool bForce)
{
	for (;;)
	{
		Tasks::ITaskPtr inFlight;
		TexturePtr retired;
		TextureEntry* entry = nullptr;
		if (!m_textures.Find_Lock(uid, entry))
		{
			m_textures.Unlock(uid);
			return true;
		}
		if (entry->m_lastAccess && !entry->m_lastAccess->IsFinished())
		{
			inFlight = entry->m_lastAccess;
		}
		else
		{
			entry->m_load.Clear();
			entry->m_lastAccess.Clear();
			bool bUnloaded = !entry->m_texture || entry->m_texture.GetNumRetainedReferences() == 1;
			if (bUnloaded)
			{
				size_t index = 0;
				m_textureSamplersIndices.TryGet(uid, index);
				if (IsUserTextureSamplerIndexValid(index) &&
					(!entry->m_texture || !entry->m_texture->m_residency ||
						entry->m_texture->m_residency->m_residentMip != TextureStreaming::NoMip))
				{
					// Preserve the sampler index across reload and release its GPU reference.
					bUnloaded = UpdateTextureSamplerBinding(RHI::Renderer::GetDriver()->GetDefaultTexture(), static_cast<uint32_t>(index));
				}
				if (bUnloaded)
				{
					retired = std::move(entry->m_texture);
					m_textures.ForcelyRemove(uid);
				}
			}
			m_textures.Unlock(uid);
			return bUnloaded;
		}
		m_textures.Unlock(uid);
		if (!bForce)
		{
			return false;
		}
		inFlight->Wait();
	}
}
