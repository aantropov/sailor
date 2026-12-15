#pragma once

#include "AssetRegistry/World/WorldDependencies.h"
#include "AssetRegistry/FileId.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Workspace/WorkspacePathEncoding.h"
#include <nlohmann/json.hpp>

namespace Sailor::Packaging
{
	using namespace Workspace;
	using Json = nlohmann::json;
	using Path = std::filesystem::path;
	using Node = YAML::Node;
	using Strings = TVector<std::string>;

	struct Source
	{
		Path path;
		std::string name;
		Node metadata;
	};

	std::string Read(const Path& path);
	void Write(const Path& path, std::string_view bytes);
	Path Resolve(const Path& root, const std::string& name);
	std::string Id(const Node& reference, const std::string& label = "asset");
	std::string Filename(std::string id);
	std::string ContentName(std::string_view bytes);
	Node Load(const Path& path);
	std::string Text(const Node& data, const char* key, const std::string& fallback = {});
	bool Flag(const Node& data, const char* key, bool fallback = false);

	// All indices below are local to the output layout. Source documents always
	// retain their FileIds, even when several bindings share the same geometry.
	class AssetPackage
	{
	public:
		AssetPackage(Path project, Path engine, Path destination);
		Node Prefabs() const;
		Path Find(const std::string& name) const;
		void Publish(const WorldDependencies& dependencies, const Node& settings);
		const Source& Get(const std::string& id, const std::string& type) const;

	private:
		void Index(const Path& root);
		Node Record(const std::string& id, const std::string& type, const Source& asset);
		std::string Include(const Source& source);
		std::string FileIdAt(const std::string& path) const;
		void AddSource(const std::string& id, const std::string& type, const std::string& kind);
		void AddClip(const std::string& id, const Path& deferred = {});
		std::string ModelFile(const Source& source, const std::string& id);
		std::string IncludeModel(const Source& source, const std::string& id, bool deferred);
		size_t Geometry(const std::string& id, bool deferred);
		size_t Model(const Node& request, bool deferred = false);
		void RuntimeModels();
		void Landscape(const Node& request);
		void Chunk(const Node& request);
		void Target(const std::string& id);
		void CpuTexture(const std::string& id, bool panorama = false);
		Json Texture(const std::string& id, bool material = false);
		void Levels(const Json& texture, std::string_view bytes);
		void Profile(const Node& settings);

		struct Binding
		{
			std::string id;
			bool skinned;
			int terrain;
		};
		size_t Material(const std::string& id, bool skinned = false, int terrain = -1);
		Json Bind(const Binding& binding, size_t index);
		void Renderer(const std::string& id);
		void Programs();
		void Particles(const Node& options);
		void Shader(const std::string& key, const std::string& asset, const Strings& defines = {},
			bool compute = false, const Json& inputs = nullptr);
		Node ShaderSource(const std::string& name);
		void Finish(const Node& request);

		Path project, engine, output;
		TMap<std::string, Source> assets;
		TMap<std::string, Node> catalog, shaders;
		TVector<std::string> runtimeModels;
		TSet<std::string> nodes, generatedDepth, screens;
		TSet<size_t> particles;
		TMap<std::string, size_t> geometries, variants, bindings;
		TMap<std::string, std::string> glbs, programs, textures;
		TVector<Binding> materials;
		TVector<Node> layers;
		Node landscapes{ YAML::NodeType::Sequence }, graphics;
		Json jobs = Json::object(), files = Json::object(), images = Json::object(), samplers = Json::object();
		Json meshes = Json::array(), models = Json::array(), sky;
		bool probes = false, shadows = false, surface = false, sceneDepth = false;
		bool sunShafts = false, dither = false, contact = false, streaming = false;
	};
}
