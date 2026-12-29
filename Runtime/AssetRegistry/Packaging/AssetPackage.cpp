#include "AssetPackage.h"
#include "AssetRegistry/AssetRegistry.h"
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
		TVector<AssetMountDescriptor> mounts{ { project, EAssetMountKind::Workspace, 100, false } };
		if (engine != project)
		{
			mounts.Add({ engine, EAssetMountKind::Engine, 0, false });
		}
		std::string diagnostic;
		if (!AssetRegistry::BuildPackageIndex(mounts, sources, diagnostic))
		{
			throw std::runtime_error(diagnostic);
		}
		for (const auto& file : sources.files)
		{
			const auto& path = file.m_virtualPath;
			if (file.m_mount.m_kind == EAssetMountKind::Workspace &&
				(path.starts_with("StreamingAssets/") || (path.ends_with(".bin") &&
				!fs::exists(Path(file.m_physicalPath).replace_extension(".gltf")))))
			{
				Include({ file.m_physicalPath, path, {} });
			}
		}
		sources.files.Clear();
		for (const auto& pair : sources.assets)
		{
			const auto& asset = *pair.m_second;
			if (asset.mount == EAssetMountKind::Workspace && Text(asset.metadata, "assetInfoType") == "Sailor::ModelAssetInfo" &&
				(asset.name.ends_with(".gltf") || asset.name.ends_with(".glb")) && !asset.name.ends_with(".hlod.glb"))
			{
				runtimeModels.Add(Id(Node(pair.m_first.ToString())));
			}
		}
		runtimeModels.Sort();
	}

	Node AssetPackage::Prefabs() const
	{
		Node package(YAML::NodeType::Map);
		for (const auto& entry : sources.assets)
		{
			const auto& asset = *entry.m_second;
			if (Text(asset.metadata, "assetInfoType") == "Sailor::PrefabAssetInfo")
			{
				auto record = package[entry.m_first.ToString()];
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
		if (!sources.assets.Find(FileId(id), asset) || Text(asset->metadata, "assetInfoType") != "Sailor::" + type + "AssetInfo" ||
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
		const auto entry = sources.primary.Find(path);
		if (entry == sources.primary.end())
		{
			throw std::runtime_error("Missing asset metadata for " + path);
		}
		return Id(Node(entry.Value().ToString()));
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
			Model(model);
			for (const auto& part : geometries[Id(model["model"])])
			{
				if (part.skinned)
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
		Material(Id(request["material"]), false, static_cast<int>(layers.Num()));
		layers.Add(request["layers"] ? request["layers"] : Node(YAML::NodeType::Sequence));
		if (auto id = Id(request["vegetation"]); !id.empty())
		{
			AddSource(id, "LandscapeVegetation", "vegetation");
		}
		for (const auto& binding : request["bindings"])
		{
			if (!Id(binding["model"]).empty())
			{
				Model(binding);
			}
		}
	}

	void AssetPackage::PublishReference(const std::string& id)
	{
		const auto& source = sources.assets[FileId(id)];
		const auto type = Text(source.metadata, "assetInfoType");
		if (type == "Sailor::FrameGraphAssetInfo")
		{
			Renderer(id);
		}
		else if (type == "Sailor::AudioAssetInfo")
		{
			const auto ext = source.path.extension();
			if (ext != ".wav" && ext != ".mp3" && ext != ".flac")
			{
				throw std::runtime_error("Unsupported audio clip " + id);
			}
			AddSource(id, "Audio", "audio");
		}
		else if (type == "Sailor::AnimationAssetInfo")
		{
			AddClip(id);
		}
		else if (type == "Sailor::AnimationControllerAssetInfo")
		{
			AddSource(id, "AnimationController", "controller");
		}
		else if (type == "Sailor::AnimationSetAssetInfo")
		{
			AddSource(id, "AnimationSet", "set");
			const auto data = Load(source.path);
			for (const auto& item : data["clips"])
			{
				if (const auto clip = Id(item["animation"]); !clip.empty())
				{
					AddClip(clip);
				}
			}
		}
		else if (type == "Sailor::ModelAssetInfo")
		{
			Node request;
			request["model"] = id;
			Model(request, true);
		}
		else if (type == "Sailor::TextureAssetInfo")
		{
			Texture(id);
		}
		else if (type == "Sailor::MaterialAssetInfo")
		{
			// A slot already selected by skinning or terrain needs no static variant.
			if (!materials.ContainsIf([&](const Binding& binding) { return binding.id == id; }))
			{
				Material(id);
			}
		}
		else if (type == "Sailor::PrefabAssetInfo")
		{
			AddSource(id, "Prefab", "prefab");
		}
		else if (type == "Sailor::WorldPrefabAssetInfo")
		{
			const auto file = Filename(id) + ".world";
			Write(output / file, Read(source.path));
			Record(id, "world", source)["file"] = file;
		}
		else
		{
			throw std::runtime_error("Unsupported referenced asset " + type + " " + source.name);
		}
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
			if (!id.empty() && !sources.assets.ContainsKey(reference))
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
		// A startup clip can supply a rig even when its source model is never drawn.
		for (const auto& key : request["clips"])
		{
			AddClip(Id(key));
		}
		for (const auto& path : request["files"])
		{
			files[path.Scalar()] = { { "text", Read(Resolve(project, path.Scalar())) } };
		}
		for (const auto& key : request["renderers"])
		{
			Renderer(Id(key));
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
			auto& model = sources.assets[FileId(id)];
			model.metadata["bShouldKeepCpuBuffers"] = true;
			Geometry(id, false);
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
		Strings remaining;
		for (const auto& reference : dependencies.required)
		{
			const auto id = Id(Node(reference.ToString()));
			if (!id.empty() && !catalog.ContainsKey(id))
			{
				remaining.Add(id);
			}
		}
		remaining.Sort();
		for (const auto& id : remaining)
		{
			if (!catalog.ContainsKey(id))
			{
				PublishReference(id);
			}
		}
		RuntimeModels();
		Finish(request);
	}

	void AssetPackage::Finish(const Node& request)
	{
		Json checks = Json::array();
		for (size_t i = 0; i < materials.Num(); ++i)
		{
			checks.push_back(Bind(materials[i], i));
		}
		Programs();
		if (sky)
		{
			for (auto name : { "StarsColor.yaml", "BSC5" })
			{
				Include({ Find(name), name, {} });
			}
		}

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
			files[pair.m_first] = { { "text", YAML::Dump(metadata) } };
		}

		std::ofstream outputFile(output / "assets.yaml", std::ios::binary);
		YAML::Emitter out(outputFile);
		out << YAML::BeginMap << YAML::Key << "version" << YAML::Value << 1
			<< YAML::Key << "assets" << YAML::Value << YAML::BeginMap;
		for (const auto& pair : catalog)
		{
			out << YAML::Key << pair.m_first << YAML::Value << *pair.m_second;
		}
		out << YAML::EndMap << YAML::EndMap;
		outputFile.close();
		if (!outputFile || !out.good())
		{
			throw std::runtime_error("Cannot write asset catalog");
		}

		Node settings;
		settings["graphics"] = graphics;
		Write(output / "ProjectSettings.yaml", YAML::Dump(settings));
		Write(output / "files.json", files.dump());
		// Validation inputs are discarded with the shader sources after compilation.
		jobs["$validation"] = { { "objects", request["objects"].as<size_t>() },
			{ "sceneDepth", sceneDepth }, { "materials", std::move(checks) } };
		Write(output / "shader-sources.json", jobs.dump());
	}
}
