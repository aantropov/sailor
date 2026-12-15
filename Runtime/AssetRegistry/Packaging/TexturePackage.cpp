#include "AssetPackage.h"
#include "Settings/GraphicsSettingsReflection.h"
#include "AssetRegistry/Texture/TextureAssetInfo.h"
#include "AssetRegistry/Texture/TextureImporter.h"
#include "AssetRegistry/Texture/TextureDecode.h"
#include "AssetRegistry/Texture/TextureResize.h"
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

namespace Sailor::Packaging
{
	void AssetPackage::Profile(const Node& settings)
	{
		const Node config = settings.IsMap() ? settings["graphics"] : Node{};
		const auto quality = Text(config, "defaultQuality", "High");
		graphics["defaultQuality"] = quality;
		auto presets = config.IsMap() && config["presets"] ? YAML::Clone(config["presets"]) : Node(YAML::NodeType::Map);
		const auto limit = settings.IsMap() && settings["webGPU"] ? settings["webGPU"]["maxResolution"] : Node{};
		for (const auto& profile : presets)
		{
			auto options = profile.second;
			if (limit.IsDefined() && !limit.IsNull())
			{
				options["maxResolution"] = limit;
			}
			dither |= Flag(options, "cloudsDithering");
			contact |= options["contactShadows"] && options["contactShadows"]["strength"].as<float>(0) > 0;
		}
		graphics["presets"] = presets;
		const Node selected = presets[quality];
		if (selected)
		{
			auto read = [&](const char* key) { return selected[key] ? selected[key].as<int>() : 0; };
			const int budget = read("textureStreamingBudgetMiB");
			const int hysteresis = read("textureStreamingHysteresisMiB");
			Settings::ValidateTextureBudget(budget, hysteresis);
			streaming = budget > 0;
		}
	}

	void AssetPackage::Target(const std::string& id)
	{
		if (!catalog.ContainsKey(id))
		{
			const auto& asset = Get(id, "Texture");
			if (asset.path.extension() != ".rendertexture")
			{
				throw std::runtime_error("Camera output must be a render texture " + id);
			}
			Record(id, "target", asset)["descriptor"] = Load(asset.path);
		}
	}

	void AssetPackage::CpuTexture(const std::string& id, bool panorama)
	{
		const auto& source = Get(id, "Texture");
		if (panorama || !catalog.ContainsKey(id) || !files.contains(source.name))
		{
			TextureAssetInfo info;
			info.Deserialize(source.metadata);
			auto name = info.StoredInGlb() ?
				IncludeModel(source, id, false) : Include(source);
			Record(id, panorama ? "panorama" : "texture", source)["path"] = name;
		}
	}

	Json AssetPackage::Texture(const std::string& id, bool material)
	{
		const auto& source = Get(id, "Texture");
		TextureAssetInfo info;
		info.Deserialize(source.metadata);
		if (source.path.extension() == ".rendertexture")
		{
			Target(id);
			return { { "file", source.name }, { "srgb", false }, { "mips", false }, { "repeat", false },
				{ "nearest", false }, { "target", true }, { "fileId", id } };
		}
		if (info.ShouldKeepCpuBuffers())
		{
			CpuTexture(id);
		}
		else if (!catalog.ContainsKey(id))
		{
			Record(id, "texture", source);
		}
		auto& file = textures[id];
		std::string bytes;
		if (file.empty())
		{
			auto ext = PathToUtf8(source.path.extension());
			std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
			const int index = info.GetGlbTextureIndex();
			if (index >= 0)
			{
				TextureImporter::ByteCode encoded;
				std::string diagnostic;
				if (!TextureImporter::ReadEmbeddedImage(PathToUtf8(source.path), index, encoded, diagnostic))
				{
					throw std::runtime_error(diagnostic);
				}
				bytes.assign(reinterpret_cast<const char*>(encoded.GetData()), encoded.Num());
				ext = bytes.starts_with("\x89PNG") ? ".png" : bytes.starts_with("\xff\xd8") ? ".jpg" : "";
			}
			else
			{
				bytes = Read(source.path);
			}
			if (ext != ".jpg" && ext != ".jpeg" && ext != ".png" && ext != ".webp")
			{
				throw std::runtime_error("Unsupported browser image format in " + source.name);
			}
			file = Filename(id) + ext;
			Write(output / file, bytes);
		}
		Json image = { { "file", file }, { "fileId", id }, { "target", false },
			{ "srgb", RHI::IsSrgbFormat(info.GetFormat()) },
			{ "mips", info.ShouldGenerateMips() }, { "repeat", info.GetClamping() == RHI::ETextureClamping::Repeat },
			{ "nearest", info.GetFiltration() == RHI::ETextureFiltration::Nearest } };
		if (material && !images.contains(file))
		{
			if (bytes.empty())
			{
				bytes = Read(output / file);
			}
			Levels(image, bytes);
		}
		return image;
	}

	void AssetPackage::Levels(const Json& texture, std::string_view bytes)
	{
		const std::string file = texture.at("file");
		const auto* data = reinterpret_cast<const uint8_t*>(bytes.data());
		int width = 0, height = 0, channels = 0;
		if (bytes.size() > INT_MAX || !stbi_info_from_memory(data, int(bytes.size()), &width, &height, &channels))
		{
			throw std::runtime_error("Cannot decode " + file);
		}
		auto& levels = images[file];
		levels.push_back({ { "file", file }, { "width", width }, { "height", height } });
		if (!streaming || !texture.at("mips").get<bool>() || std::max(width, height) <= 64)
		{
			return;
		}
		TVector<uint8_t> pixels;
		if (!DecodeTextureBytes(data, int(bytes.size()), false, pixels, width, height))
		{
			throw std::runtime_error("Cannot decode mip source " + file);
		}
		const bool jpeg = file.ends_with(".jpg") || file.ends_with(".jpeg");
		auto append = [](void* output, void* src, int n) {
			static_cast<std::string*>(output)->append(static_cast<char*>(src), n);
		};
		while (std::max(width, height) > 64)
		{
			TVector<uint8_t> next;
			const int w = std::max(1, width / 2), h = std::max(1, height / 2);
			next.Resize(size_t(w) * h * 4);
			if (!TextureStreaming::ResizeMip(pixels.GetData(), width, height, next.GetData(), texture.at("srgb").get<bool>()))
			{
				throw std::runtime_error("Cannot resize " + file);
			}
			pixels = std::move(next);
			width = w;
			height = h;
			auto name = ContentName(file + "/" + std::to_string(levels.size())) + (jpeg ? ".jpg" : ".png");
			std::string encoded;
			if (!(jpeg ? stbi_write_jpg_to_func(append, &encoded, w, h, 4, pixels.GetData(), 94) :
				stbi_write_png_to_func(append, &encoded, w, h, 4, pixels.GetData(), w * 4)))
			{
				throw std::runtime_error("Cannot encode " + name);
			}
			Write(output / name, encoded);
			levels.push_back({ { "file", name }, { "width", w }, { "height", h } });
		}
	}
}
