#include "AssetPackage.h"
#include <algorithm>
#include <cctype>
#include <fstream>

namespace Sailor::Packaging
{
	namespace fs = std::filesystem;

	std::string Read(const Path& path)
	{
		std::ifstream input(path, std::ios::binary | std::ios::ate);
		auto length = input.tellg();
		if (length < 0 || uint64_t(length) > (std::numeric_limits<size_t>::max)())
		{
			throw std::runtime_error("Cannot open " + PathToUtf8(path));
		}
		std::string bytes(static_cast<size_t>(length), '\0');
		if (!input.seekg(0).read(bytes.data(), length))
		{
			throw std::runtime_error("Cannot read " + PathToUtf8(path));
		}
		return bytes;
	}

	void Write(const Path& path, std::string_view bytes)
	{
		std::ofstream output(path, std::ios::binary);
		output.write(bytes.data(), bytes.size());
		output.close();
		if (!output)
		{
			throw std::runtime_error("Cannot write " + PathToUtf8(path));
		}
	}

	Node Load(const Path& path)
	{
		try
		{
			return YAML::Load(Read(path));
		}
		catch (const YAML::Exception& error)
		{
			throw std::runtime_error(PathToUtf8(path) + " " + error.what());
		}
	}

	Path Resolve(const Path& root, const std::string& name)
	{
		const auto relative = PathFromUtf8(name);
		if (relative.empty() || relative.has_root_path() || name.find_first_of(":\\") != std::string::npos ||
			name.find('\0') != std::string::npos || relative.lexically_normal() != relative || *relative.begin() == "..")
		{
			throw std::runtime_error("Invalid content path " + name);
		}
		auto path = root;
		for (const auto& part : relative)
		{
			path /= part;
			if (fs::is_symlink(path))
			{
				throw std::runtime_error("Link in content path " + name);
			}
		}
		return path;
	}

	std::string Text(const Node& data, const char* key, const std::string& fallback)
	{
		return data.IsMap() ? data[key].as<std::string>(fallback) : fallback;
	}

	bool Flag(const Node& data, const char* key, bool fallback)
	{
		return data.IsMap() ? data[key].as<bool>(fallback) : fallback;
	}

	std::string Id(const Node& value, const std::string& label)
	{
		if (!value || value.IsNull())
		{
			return {};
		}
		try
		{
			auto file = FileId::FromReference(value.IsMap() ? value["fileId"] : value);
			if (!file || file.ToString() == "00000000-0000-0000-0000-000000000000")
			{
				return {};
			}
			std::string id = file.ToString();
			std::transform(id.begin(), id.end(), id.begin(), [](unsigned char c) { return std::tolower(c); });
			return id;
		}
		catch (const YAML::Exception&)
		{
			throw std::runtime_error("Invalid asset ID for " + label + " " + YAML::Dump(value));
		}
	}

	std::string Filename(std::string id)
	{
		std::erase(id, '-');
		return id;
	}

	AssetPackage::AssetPackage(Path projectRoot, Path engineRoot, Path destination)
		: project(std::move(projectRoot)), engine(std::move(engineRoot)), output(std::move(destination))
	{
		Index(project);
		if (engine != project)
		{
			Index(engine);
		}
		runtimeModels.Sort();
	}

	void AssetPackage::Index(const Path& root)
	{
		Strings paths;
		for (const auto& item : fs::recursive_directory_iterator(root))
		{
			if (!item.is_symlink() && item.is_regular_file())
			{
				paths.Add(PathToUtf8(item.path().lexically_relative(root)));
			}
		}
		paths.Sort();
		for (const auto& path : paths)
		{
			const auto file = root / PathFromUtf8(path);
			if (!path.ends_with(".asset"))
			{
				if (root == project && (path.starts_with("StreamingAssets/") ||
					(path.ends_with(".bin") && !fs::exists(Path(file).replace_extension(".gltf")))))
				{
					Include({ file, path, {} });
				}
				continue;
			}
			auto meta = Load(file);
			const auto id = Id(meta["fileId"], path);
			if (id.empty() || assets.ContainsKey(id))
			{
				continue;
			}
			const auto source = Resolve(file.parent_path(), Text(meta, "filename", PathToUtf8(file.stem())));
			const auto name = PathToUtf8(source.lexically_relative(root));
			assets[id] = Source{ source, name, meta };
			if (root == project && Text(meta, "assetInfoType") == "Sailor::ModelAssetInfo" &&
				(name.ends_with(".gltf") || name.ends_with(".glb")) && !name.ends_with(".hlod.glb"))
			{
				runtimeModels.Add(id);
			}
		}
	}

	Node AssetPackage::Prefabs() const
	{
		Node package(YAML::NodeType::Map);
		for (const auto& entry : assets)
		{
			const auto& asset = *entry.m_second;
			if (Text(asset.metadata, "assetInfoType") == "Sailor::PrefabAssetInfo")
			{
				auto record = package[entry.m_first];
				record["metadata"] = asset.metadata;
				record["path"] = asset.name;
				record["type"] = "prefab";
			}
		}
		return package;
	}

	const Source& AssetPackage::Get(const std::string& id, const std::string& type) const
	{
		const Source* asset = nullptr;
		if (!assets.Find(id, asset) || Text(asset->metadata, "assetInfoType") != "Sailor::" + type + "AssetInfo" ||
			!fs::is_regular_file(asset->path))
		{
			throw std::runtime_error("Missing " + type + " asset " + id);
		}
		return *asset;
	}

	Path AssetPackage::Find(const std::string& name) const
	{
		auto path = Resolve(project, name);
		if (!fs::is_regular_file(path))
		{
			path = Resolve(engine, name);
		}
		if (!fs::is_regular_file(path))
		{
			throw std::runtime_error("Missing content file " + name);
		}
		return path;
	}

	std::string AssetPackage::FileIdAt(const std::string& path) const
	{
		return Id(Load(Find(path + ".asset"))["fileId"], path);
	}

	Node AssetPackage::Record(const std::string& id, const std::string& type, const Source& asset)
	{
		auto& entry = catalog[id];
		entry["type"] = type;
		entry["path"] = asset.name;
		entry["metadata"] = asset.metadata;
		return entry;
	}

	std::string AssetPackage::Include(const Source& source)
	{
		if (!files.contains(source.name))
		{
			const auto data = Read(source.path);
			const auto file = ContentName(data) + ".data";
			if (!fs::exists(output / file))
			{
				Write(output / file, data);
			}
			files[source.name] = file;
		}
		return source.name;
	}

	void AssetPackage::AddSource(const std::string& id, const std::string& type, const std::string& kind)
	{
		const auto& asset = Get(id, type);
		Include(asset);
		Record(id, kind, asset);
	}

	void AssetPackage::Chunk(const Node& request)
	{
		const auto id = Id(request["id"]);
		const auto& source = Get(id, "WorldPrefab");
		for (const auto& mat : request["materials"])
		{
			Material(Id(mat));
		}
		for (const auto& model : request["models"])
		{
			const auto index = Model(model);
			for (const auto& part : meshes.at(models.at(index).at("geometry").get<size_t>()).at("parts"))
			{
				if (part.at("skinned").get<bool>())
				{
					throw std::runtime_error("Skinned model in static chunk " + source.name);
				}
			}
		}
		const auto file = Filename(id) + ".world";
		Write(output / file, Read(source.path));
		Record(id, "world", source)["file"] = file;
	}

	void AssetPackage::Landscape(const Node& request)
	{
		Node record;
		record["owner"] = request["owner"];
		record["material"] = Material(Id(request["material"]), false, static_cast<int>(layers.Num()));
		layers.Add(request["layers"] ? request["layers"] : Node(YAML::NodeType::Sequence));
		if (auto id = Id(request["vegetation"]); !id.empty())
		{
			record["vegetation"] = Include(Get(id, "LandscapeVegetation"));
		}
		Node sources(YAML::NodeType::Sequence);
		for (const auto& binding : request["bindings"])
		{
			sources.push_back(Id(binding["model"]).empty() ? UINT32_MAX : Model(binding));
		}
		record["sources"] = sources;
		landscapes.push_back(record);
	}

	void AssetPackage::Publish(const WorldDependencies& dependencies, const Node& settings)
	{
		const auto& request = dependencies.startup;
		if (!Flag(request, "camera"))
		{
			throw std::runtime_error("The startup scene needs a game camera.");
		}
		for (const auto& reference : dependencies.required)
		{
			auto id = Id(Node(reference.ToString()));
			if (!id.empty() && !assets.ContainsKey(id))
			{
				throw std::runtime_error("Missing asset " + id);
			}
		}
		Profile(settings);
		probes = Flag(request, "probes");
		shadows = Flag(request, "shadows");
		for (const auto& key : request["prefabs"])
		{
			AddSource(Id(key), "Prefab", "prefab");
		}
		for (const auto& path : request["files"])
		{
			files[path.Scalar()] = { { "text", Read(Resolve(project, path.Scalar())) } };
		}
		for (const auto& key : request["renderers"])
		{
			Renderer(Id(key));
		}
		for (const auto& key : request["references"])
		{
			auto id = key.Scalar();
			std::erase(id, '{');
			std::erase(id, '}');
			std::transform(id.begin(), id.end(), id.begin(), [](unsigned char c) { return std::tolower(c); });
			if (assets.ContainsKey(id) && Text(assets[id].metadata, "assetInfoType") == "Sailor::FrameGraphAssetInfo")
			{
				Renderer(id);
			}
		}
		for (const auto& key : request["targets"])
		{
			Target(Id(key));
		}
		for (const auto& key : request["cpuTextures"])
		{
			CpuTexture(Id(key));
		}
		for (const auto& key : request["panoramas"])
		{
			CpuTexture(Id(key), true);
		}
		for (const auto& key : request["cpuModels"])
		{
			auto id = Id(key);
			auto& model = assets[id];
			model.metadata["bShouldKeepCpuBuffers"] = true;
			Geometry(id, false);
		}
		for (const auto& key : request["audio"])
		{
			const auto id = Id(key);
			const auto ext = Get(id, "Audio").path.extension();
			if (ext != ".wav" && ext != ".mp3" && ext != ".flac")
			{
				throw std::runtime_error("Unsupported audio clip " + id);
			}
			AddSource(id, "Audio", "audio");
		}
		for (const auto& key : request["clips"])
		{
			AddClip(Id(key));
		}
		for (const auto& key : request["controllers"])
		{
			AddSource(Id(key), "AnimationController", "controller");
		}
		for (const auto& key : request["sets"])
		{
			const auto id = Id(key);
			AddSource(id, "AnimationSet", "set");
			const auto data = Load(assets[id].path);
			for (const auto& item : data["clips"])
			{
				if (const auto clip = Id(item["animation"]); !clip.empty())
				{
					AddClip(clip);
				}
			}
		}
		for (const auto& model : request["models"])
		{
			Model(model);
		}
		for (const auto& terrain : request["landscapes"])
		{
			Landscape(terrain);
		}
		for (const auto& chunk : dependencies.chunks)
		{
			Chunk(chunk);
		}
		RuntimeModels();
		Finish(request);
	}

	void AssetPackage::Finish(const Node& request)
	{
		auto programsByMaterial = Json::array();
		auto terrain = Json::array();
		for (size_t i = 0; i < materials.Num(); ++i)
		{
			programsByMaterial.push_back(Bind(materials[i], i));
			if (materials[i].terrain >= 0)
			{
				terrain.push_back(i);
			}
		}
		Programs();
		if (!sky.is_null())
		{
			for (auto name : { "StarsColor.yaml", "BSC5" })
			{
				Include({ Find(name), name, {} });
			}
		}

		std::ofstream outputFile(output / "assets.yaml", std::ios::binary);
		YAML::Emitter out(outputFile);
		out << YAML::BeginMap << YAML::Key << "version" << YAML::Value << 1
			<< YAML::Key << "assets" << YAML::Value << YAML::BeginMap;
		for (const auto& pair : catalog)
		{
			out << YAML::Key << pair.m_first << YAML::Value << *pair.m_second;
		}
		out << YAML::EndMap << YAML::Key << "shaders" << YAML::Value << YAML::BeginMap;
		for (const auto& pair : shaders)
		{
			auto metadata = YAML::Clone(*pair.m_second);
			for (const auto& field : *pair.m_second)
			{
				if (field.first.Scalar().starts_with("glsl"))
				{
					metadata.remove(field.first.Scalar());
				}
			}
			if (generatedDepth.Contains(pair.m_first))
			{
				metadata["defines"].push_back("DEPTH_ONLY");
			}
			out << YAML::Key << pair.m_first << YAML::Value << metadata;
		}
		out << YAML::EndMap << YAML::Key << "landscapes" << YAML::Value << landscapes
			<< YAML::Key << "graphics" << YAML::Value << graphics << YAML::EndMap;
		outputFile.close();
		if (!outputFile || !out.good())
		{
			throw std::runtime_error("Cannot write asset catalog");
		}
		Json layout;
		layout["name"] = Text(request, "name", "Sailor");
		layout["objects"] = request["objects"].as<size_t>();
		layout["meshes"] = std::move(meshes);
		layout["models"] = std::move(models);
		layout["materials"] = std::move(programsByMaterial);
		layout["terrainMaterials"] = std::move(terrain);
		layout["files"] = std::move(files);
		layout["images"] = std::move(images);
		layout["sky"] = std::move(sky);
		layout["graphSamplers"] = std::move(samplers);
		layout["sceneDepth"] = sceneDepth;
		Write(output / "game.json", layout.dump());
		Write(output / "shader-sources.json", jobs.dump());
	}
}
