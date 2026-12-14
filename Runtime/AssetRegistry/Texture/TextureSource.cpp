#include "TextureImporter.h"
#include "AssetRegistry/AssetRegistry.h"
#include "AssetRegistry/Model/GltfImporterUtils.h"
#include "Core/FileRevision.h"
#include "Core/Utils.h"
#include "Platform/FileSystem.h"
#include "RHI/Texture.h"
#include <tiny_gltf.h>
#include <nlohmann/json.hpp>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_MSC_SECURE_CRT
#define STBI_WINDOWS_UTF8
#include "TextureDecode.h"

using namespace Sailor;

static bool ExtractTextureFromGLB(const std::string& filePath, int32_t textureIndex, Sailor::TextureImporter::ByteCode& outTexture)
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

TextureImporter::CpuDecodeRequest TextureImporter::DescribeCpuTexture(const TextureAssetInfo& assetInfo)
{
	TextureImporter::CpuDecodeRequest request;
	request.m_fileId = assetInfo.GetFileId();
	request.m_filepath = assetInfo.GetAssetFilepath();
	request.m_glbTextureIndex = assetInfo.GetGlbTextureIndex();
	request.m_bDecodeAsFloat = RHI::IsFloatFormat(assetInfo.GetFormat());
	request.m_bGenerateMips = assetInfo.ShouldGenerateMips();
	return request;
}

bool TextureImporter::CpuDecodeRequest::IsCurrent() const
{
	if (m_sourceRevisions.IsEmpty())
	{
		return false;
	}
	for (const auto& source : m_sourceRevisions)
	{
		FileRevision current;
		if (!Utils::TryGetFileRevision(source.m_first, current) || current != *source.m_second)
		{
			return false;
		}
	}
	return true;
}

namespace
{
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
	if (!request.IsCurrent())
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
	if (!request.IsCurrent())
	{
		return false;
	}
	const bool decoded = ImportTexture(request, decodedData, width, height, mipLevels);
	if (!decoded || !request.IsCurrent())
	{
		decodedData.Clear();
		width = height = 0;
		mipLevels = 1u;
		return false;
	}
	return true;
}

bool TextureImporter::DecodeTextureCpu(FileId uid, ByteCode& decodedData, int32_t& width, int32_t& height, uint32_t& mipLevels)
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
		const bool bIsGlb = ext == "glb";
		const bool bIsGltf = ext == "gltf";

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
	if (!DecodeTextureBytes(bytes, size, request.m_bDecodeAsFloat, decodedData, width, height))
	{
		return false;
	}
	mipLevels = request.m_bGenerateMips ? static_cast<uint32_t>(std::floor(std::log2(std::max(width, height)))) + 1 : 1;
	return true;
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
	CpuTextureEntry* entry = nullptr;
	DecodeTextureFunction decode = &DecodeTextureCpu;
	if (m_source)
	{
		entry = &m_source->m_cpuTextures.At_Lock(uid);
		if (entry->m_load && entry->m_source == source && entry->m_clamping == clamping)
		{
			auto task = entry->m_load;
			m_source->m_cpuTextures.Unlock(uid);
			return task;
		}
		entry->m_source = source;
		entry->m_clamping = clamping;
		decode = m_source->m_decodeTexture;
	}
	auto load = [source = std::move(source), clamping, decode]()
	{
		CpuTextureSnapshot result;
		result.m_source = source;
		result.m_clamping = clamping;
		ByteCode pixels;
		uint32_t mipLevels = 1;
		if (decode(source, pixels, result.m_width, result.m_height, mipLevels) && source.IsCurrent())
		{
			result.m_pixels = TSharedPtr<ByteCode>::Make(std::move(pixels));
		}
		else
		{
			SAILOR_LOG_ERROR("Cannot decode CPU texture '%s': decoding failed or the source changed.", source.m_filepath.c_str());
		}
		return result;
	};
	if (!entry)
	{
		return Tasks::TaskPtr<CpuTextureSnapshot>::Make(load());
	}
	auto task = Tasks::CreateTask<CpuTextureSnapshot>("Decode CPU texture"_h, std::move(load));
	entry->m_load = task;
	m_source->m_cpuTextures.Unlock(uid);
	task->Run();
	return task;
}

Tasks::TaskPtr<TVector<TextureImporter::CpuTextureSnapshot>> TextureImporter::CaptureCpuTextures(
	const TVector<TexturePtr>& textures)
{
	if (textures.IsEmpty())
	{
		return Tasks::TaskPtr<TVector<CpuTextureSnapshot>>::Make(TVector<CpuTextureSnapshot>{});
	}

	auto read = [textures](const TVector<TexturePtr>& loaded)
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
	};
	if (!m_source)
	{
		return Tasks::TaskPtr<TVector<CpuTextureSnapshot>>::Make(read(textures));
	}

	m_source->m_textures.LockAll();
	TVector<TexturePtr> loaded;
	TVector<Tasks::ITaskPtr> previous;
	loaded.Reserve(textures.Num());
	for (const auto& texture : textures)
	{
		TextureEntry* entry = nullptr;
		if (texture && m_source->m_textures.Find(texture->GetFileId(), entry))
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
		[read = std::move(read), loaded = std::move(loaded)]() { return read(loaded); }, EThreadType::RHI);
	for (const auto& task : previous)
	{
		capture->Join(task);
	}
	for (const auto& texture : textures)
	{
		TextureEntry* entry = nullptr;
		if (texture && m_source->m_textures.Find(texture->GetFileId(), entry))
		{
			entry->m_lastAccess = capture;
		}
	}
	m_source->m_textures.UnlockAll();
	capture->Run();
	return capture;
}
