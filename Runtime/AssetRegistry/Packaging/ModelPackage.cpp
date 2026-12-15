#include "AssetPackage.h"
#include "AssetRegistry/Model/ModelAssetInfo.h"
#include "AssetRegistry/Model/ModelImporter.h"
#include "AssetRegistry/Model/GltfImporterUtils.h"

namespace Sailor::Packaging
{
	namespace
	{
		std::string Resource(const Path& directory, const std::string& uri)
		{
			std::string value;
			if (!GltfImporterUtils::DecodeResourceUri(uri, value))
			{
				throw std::runtime_error("Invalid glTF URI");
			}
			return uri.starts_with("data:") ? std::move(value) : Read(Resolve(directory, value));
		}

		void Align(std::string& data, char padding = '\0')
		{
			while (data.size() % 4)
			{
				data += padding;
			}
		}

		// Preserve the original GLB whenever it is self-contained. Otherwise
		// consolidate external buffers and images without re-encoding geometry.
		std::string Assemble(const Path& path)
		{
			const auto data = Read(path);
			constexpr uint32_t magic = 0x46546c67, json = 0x4e4f534a, bin = 0x004e4942;
			Json root;
			std::string_view embedded;
			if (path.extension() == ".glb")
			{
				uint32_t header[5];
				if (data.size() < sizeof(header))
				{
					throw std::runtime_error("Missing GLB header");
				}
				std::memcpy(header, data.data(), sizeof(header));
				if (header[0] != magic || header[1] != 2 || header[2] != data.size() ||
					header[3] > data.size() - sizeof(header) || header[4] != json)
				{
					throw std::runtime_error("Invalid GLB " + PathToUtf8(path));
				}
				const auto source = std::string_view(data).substr(sizeof(header), header[3]);
				if (source.find("\"uri\"") == std::string_view::npos)
				{
					return data;
				}
				root = Json::parse(source);
				auto chunk = std::string_view(data).substr(sizeof(header) + source.size());
				if (chunk.size() >= 8)
				{
					uint32_t info[2];
					std::memcpy(info, chunk.data(), sizeof(info));
					if (info[1] == bin && info[0] <= chunk.size() - 8)
					{
						embedded = chunk.substr(8, info[0]);
					}
				}
			}
			else if (path.extension() == ".gltf")
			{
				root = Json::parse(data);
			}
			else
			{
				throw std::runtime_error("Expected glTF or GLB model " + PathToUtf8(path));
			}

			std::string bytes;
			TVector<size_t> offsets;
			for (const auto& buffer : root.at("buffers"))
			{
				auto payload = buffer.contains("uri") ? Resource(path.parent_path(), buffer.at("uri")) : std::string(embedded);
				auto length = buffer.at("byteLength").get<size_t>();
				if (length > payload.size())
				{
					throw std::runtime_error("Truncated glTF buffer");
				}
				offsets.Add(bytes.size());
				bytes.append(payload, 0, length);
				Align(bytes);
			}
			for (auto& view : root.at("bufferViews"))
			{
				auto index = view.at("buffer").get<size_t>();
				if (index >= offsets.Num())
				{
					throw std::runtime_error("Invalid glTF buffer index");
				}
				view["byteOffset"] = offsets[index] + view.value("byteOffset", size_t{});
				view["buffer"] = 0;
			}
			if (root.contains("images"))
			{
				for (auto& image : root.at("images"))
				{
					auto uri = image.value("uri", "");
					if (uri.empty() || uri.starts_with("data:"))
					{
						continue;
					}
					auto payload = Resource(path.parent_path(), uri);
					image.erase("uri");
					image["bufferView"] = root.at("bufferViews").size();
					image["mimeType"] = uri.ends_with(".webp") ? "image/webp" :
						uri.ends_with(".jpg") || uri.ends_with(".jpeg") ? "image/jpeg" : "image/png";
					root["bufferViews"].push_back({ { "buffer", 0 }, { "byteOffset", bytes.size() }, { "byteLength", payload.size() } });
					bytes += payload;
					Align(bytes);
				}
			}
			root["buffers"] = Json::array({ { { "byteLength", bytes.size() } } });
			auto text = root.dump();
			Align(text, ' ');
			const uint64_t length = 28ull + text.size() + bytes.size();
			if (length > UINT32_MAX)
			{
				throw std::runtime_error("Model exceeds GLB size limit");
			}
			const uint32_t header[] = { magic, 2, uint32_t(length), uint32_t(text.size()), json };
			const uint32_t chunk[] = { uint32_t(bytes.size()), bin };
			std::string result(reinterpret_cast<const char*>(header), sizeof(header));
			result += text;
			result.append(reinterpret_cast<const char*>(chunk), sizeof(chunk));
			result += bytes;
			return result;
		}
	}

	std::string AssetPackage::ModelFile(const Source& source, const std::string& id)
	{
		const auto key = PathToUtf8(source.path);
		auto& file = glbs[key];
		if (file.empty())
		{
			const auto primary = sources.primary.Find(source.name);
			file = Filename(primary != sources.primary.end() && sources.assets[primary.Value()].path == source.path ?
				FileIdAt(source.name) : id) + ".glb";
			Write(output / file, Assemble(source.path));
		}
		return file;
	}

	std::string AssetPackage::IncludeModel(const Source& source, const std::string& id, bool deferred)
	{
		auto name = source.name;
		if (!name.ends_with(".glb"))
		{
			name += ".glb";
		}
		const auto file = ModelFile(source, id);
		if (!deferred || !files.contains(name))
		{
			files[name] = deferred ? Json{ { "model", file } } : Json(file);
		}
		return name;
	}

	void AssetPackage::AddClip(const std::string& id, const Path& deferred)
	{
		const auto& clip = Get(id, "Animation");
		Record(id, "clip", clip)["path"] = IncludeModel(clip, id, clip.path == deferred);
	}

	const TVector<AssetPackage::Part>& AssetPackage::Geometry(const std::string& id, bool deferred)
	{
		if (geometries.ContainsKey(id))
		{
			return geometries[id];
		}
		const auto& asset = Get(id, "Model");
		auto file = ModelFile(asset, id);
		ModelAssetInfo info;
		info.Deserialize(asset.metadata);
		TVector<ModelImporter::MeshContext> meshesInFile;
		if (!ModelImporter::ReadMeshLayout(PathToUtf8(output / file), info.ShouldBatchByMaterial(), meshesInFile))
		{
			throw std::runtime_error("Invalid glTF geometry or LOD in " + asset.name);
		}
		auto record = Record(id, "model", asset);
		record["file"] = file;
		// Local glTF material slots per source mesh. The factory can expose stable
		// handles while the GLB is in flight, before any GPU resource exists.
		auto slots = record["meshSlots"] = Node(YAML::NodeType::Sequence);
		auto& parts = geometries[id];
		bool skinned = false;
		for (const auto& mesh : meshesInFile)
		{
			if (mesh.sourceMeshIndex < 0)
			{
				throw std::runtime_error("Invalid source mesh in " + asset.name);
			}
			const size_t index = static_cast<size_t>(mesh.sourceMeshIndex);
			while (slots.size() <= index)
			{
				slots.push_back(Node(YAML::NodeType::Sequence));
			}
			slots[index].push_back(mesh.materialSlot);
			parts.Add({ mesh.sourceMeshIndex, mesh.materialSlot, mesh.skinned });
			skinned |= mesh.skinned;
		}
		if (skinned)
		{
			for (const auto& animation : asset.metadata["animations"])
			{
				if (auto clip = Id(animation); !clip.empty())
				{
					AddClip(clip, deferred ? asset.path : Path{});
				}
			}
		}
		return parts;
	}

	size_t AssetPackage::Model(const Node& request, bool deferred)
	{
		auto id = Id(request["model"]);
		const auto& source = Get(id, "Model");
		const auto defaults = source.metadata["materials"];
		const int selection = request["meshIndex"].as<int>(-1);
		const auto replacement = Id(request["material"]);
		const auto overrides = request["overrideMaterials"];
		size_t first = SIZE_MAX;
		for (const auto& part : Geometry(id, deferred))
		{
			if (selection != -1 && selection != part.mesh)
			{
				continue;
			}
			auto material = replacement;
			if (material.empty() && overrides && part.slot < overrides.size())
			{
				material = Id(overrides[part.slot]);
			}
			if (material.empty() && defaults && part.slot < defaults.size())
			{
				material = Id(defaults[part.slot]);
			}
			if (material.empty())
			{
				throw std::runtime_error("Missing material slot " + std::to_string(part.slot) + " in " + source.name);
			}
			const auto binding = Material(material, part.skinned);
			if (first == SIZE_MAX)
			{
				first = binding;
			}
		}
		if (first == SIZE_MAX)
		{
			throw std::runtime_error("Missing mesh in " + source.name);
		}
		return first;
	}

	void AssetPackage::RuntimeModels()
	{
		// The game may select these by name after startup. Only the catalog
		// needs to be resident until the first such request.
		for (const auto& id : runtimeModels)
		{
			const auto& source = Get(id, "Model");
			const auto slots = source.metadata["materials"];
			if (!slots || !slots.IsSequence())
			{
				continue;
			}
			bool available = slots.size() > 0;
			for (const auto& slot : slots)
			{
				available &= sources.assets.ContainsKey(FileId::FromReference(slot));
			}
			if (available)
			{
				Node request;
				request["model"] = id;
				Model(request, true);
			}
		}
	}
}
