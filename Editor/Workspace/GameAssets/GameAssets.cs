#nullable enable

using System.Globalization;
using YamlDotNet.RepresentationModel;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;
using Sequence = YamlDotNet.RepresentationModel.YamlSequenceNode;

namespace SailorEditor.Workspace;

// Serialize the resource requests emitted by the engine into an HTTP package.
internal sealed partial class GameAssets(string content, string engineContent,
    Action<string> report, CancellationToken token, string output)
{
    readonly string[] _contentRoots = [content, engineContent];
    sealed record Asset(string Path, Map Metadata);
    sealed record Part(int MeshIndex, int Slot, bool Skinned);
    sealed record Mesh(Guid FileId, string File, Part[] Parts);
    sealed record Model(int Geometry, int MeshIndex, int[] Materials, string[] Overrides);
    sealed record Texture(string File, bool Srgb, bool Mips, bool Repeat, bool Nearest, bool Target = false, Guid FileId = default);
    readonly Dictionary<Guid, Asset> _assets = [];
    readonly Dictionary<string, Guid> _shaderIds = [];
    readonly Dictionary<string, int> _modelIds = [];
    readonly List<Model> _models = [];
    readonly Dictionary<Guid, int> _geometryIds = [];
    readonly List<Mesh> _meshes = [];
    readonly Dictionary<(Guid Id, bool Skinned, int Landscape), int> _materialIds = [];
    readonly Map _package = new();
    readonly Dictionary<Guid, string> _files = [];
    readonly Dictionary<string, object> _contentFiles = new(StringComparer.Ordinal);
    static string Number<T>(T value) where T : IFormattable => value.ToString(null, CultureInfo.InvariantCulture);
    Texture? _clouds;
    int _objectCount;
    readonly Dictionary<Guid, Dictionary<string, Texture>> _graphSamplers = [];
    readonly HashSet<string> _nodes = [];
    readonly HashSet<int> _particleMaterials = [];
    readonly SortedSet<string> _particleFiles = new(StringComparer.Ordinal);
    bool _hasCamera, _sceneDepth, _surface;
    bool _hasReflectionProbes;
    bool _shadows, _sunShafts;
    string _quality = "High";
    Map _presets = new();
    bool _cloudsDithering, _contactShadows;

    readonly Dictionary<Guid, bool> _cpuTextures = [];
    readonly Dictionary<Guid, string> _sources = [];
    readonly HashSet<Guid> _clips = [];

    static void WriteYaml(string path, Map data)
    {
        using var writer = File.CreateText(path);
        new YamlStream(new YamlDocument(data)).Save(writer, false);
    }

    void Index(string root)
    {
        var options = new EnumerationOptions { RecurseSubdirectories = true, AttributesToSkip = FileAttributes.ReparsePoint };
        foreach (var sidecar in Directory.EnumerateFiles(root, "*.asset", options))
        {
            token.ThrowIfCancellationRequested();
            var meta = Read(sidecar);
            if (!Guid.TryParse(Text(meta, "fileId"), out var id) || _assets.ContainsKey(id))
            {
                continue;
            }
            string name = Text(meta, "filename", Path.GetFileNameWithoutExtension(sidecar));
            var path = WorkspacePathPolicy.ResolveOwnedPath(Path.GetDirectoryName(sidecar)!, name, "Asset filename");
            _assets.Add(id, new(path, meta));
            if (Text(meta, "assetInfoType") == "Sailor::ShaderAssetInfo")
            {
                _shaderIds.TryAdd(path, id);
            }
        }
    }

    Asset Resolve(Guid id, string type)
    {
        if (!_assets.TryGetValue(id, out var asset) || !File.Exists(asset.Path) ||
            Text(asset.Metadata, "assetInfoType") != "Sailor::" + type + "AssetInfo")
        {
            throw new InvalidDataException($"Missing {type} asset {id}.");
        }
        return asset;
    }

    string ContentPath(string path)
    {
        // On separate Windows volumes GetRelativePath returns an absolute path.
        foreach (var root in _contentRoots)
        {
            var relative = Path.GetRelativePath(root, path);
            if (WorkspacePathPolicy.IsSafeRelativePath(relative))
            {
                return relative.Replace('\\', '/');
            }
        }
        throw new InvalidDataException("Invalid content path for " + Path.GetFileName(path));
    }

    static IEnumerable<Guid> Ids(Map requests, string field) =>
        Items(requests, field).Select(item => AssetId(item, field) ??
            throw new InvalidDataException("Missing asset ID in " + field)).Distinct();

    void WriteInputs(string scene)
    {
        var prefabs = new Map();
        var mounts = new Dictionary<string, string>();
        var worlds = new Dictionary<string, string>();
        foreach (var (id, asset) in _assets)
        {
            switch (Text(asset.Metadata, "assetInfoType"))
            {
                case "Sailor::PrefabAssetInfo":
                    prefabs.Add(id.ToString(), CatalogAsset("prefab", asset));
                    mounts[ContentPath(asset.Path)] = asset.Path;
                    break;
                case "Sailor::WorldPrefabAssetInfo":
                    worlds[id.ToString("D").ToUpperInvariant()] = asset.Path;
                    break;
            }
        }
        WriteYaml(Path.Combine(output, "prefabs.yaml"), prefabs);
        File.WriteAllText(Path.Combine(output, "inputs.json"), System.Text.Json.JsonSerializer.Serialize(new { mounts, worlds, content }));
        File.Copy(WorkspacePathPolicy.ResolveOwnedPath(content, scene, "Startup scene"), Path.Combine(output, "scene.world"), true);
    }

    void ReadRequests(Map requests)
    {
        _objectCount = Integer(requests, "objects", 0);
        _hasCamera = Bool(requests, "camera");
        _hasReflectionProbes = Bool(requests, "probes");
        _shadows = Bool(requests, "shadows");
        foreach (var id in Ids(requests, "prefabs"))
        {
            _package.Add(id.ToString(), SourceAsset("prefab", Resolve(id, "Prefab")));
        }
        foreach (var file in Items(requests, "files"))
        {
            var path = WorkspacePathPolicy.ResolveOwnedPath(content, file.ToString(), "Package resource");
            _contentFiles.TryAdd(ContentPath(path), new { text = File.ReadAllText(path) });
        }
        var renderers = Items(requests, "renderers").Select(item => AssetId(item, "renderers")).ToHashSet();
        foreach (var item in Items(requests, "references"))
        {
            if (Guid.TryParse(item.ToString(), out var id) && _assets.TryGetValue(id, out var asset) &&
                Text(asset.Metadata, "assetInfoType") == "Sailor::FrameGraphAssetInfo")
            {
                renderers.Add(id);
            }
        }
        foreach (var config in renderers)
        {
            IncludeRenderer(config);
        }
        foreach (var target in Ids(requests, "targets"))
        {
            AddTarget(target);
        }
        foreach (var id in Ids(requests, "cpuTextures"))
        {
            CollectTexture(id);
        }
        foreach (var id in Ids(requests, "panoramas"))
        {
            CollectTexture(id, true);
        }
        foreach (var id in Ids(requests, "cpuModels"))
        {
            var model = Resolve(id, "Model");
            model.Metadata.Children["bShouldKeepCpuBuffers"] = "true";
            IncludeGeometry(id, model, onDemand: false);
        }
        foreach (var id in Ids(requests, "audio"))
        {
            Resolve(id, "Audio");
            _sources.TryAdd(id, "audio");
        }
        _clips.UnionWith(Ids(requests, "clips"));
        foreach (var id in Ids(requests, "controllers"))
        {
            Resolve(id, "AnimationController");
            _sources.TryAdd(id, "controller");
        }
        foreach (var id in Ids(requests, "sets"))
        {
            _sources.TryAdd(id, "set");
            foreach (Map item in Items(Read(Resolve(id, "AnimationSet").Path), "clips"))
            {
                if (Reference(item, "animation") is { } clip)
                {
                    _clips.Add(clip);
                }
            }
        }
    }

    string Find(string relative)
    {
        foreach (var root in _contentRoots)
        {
            var path = WorkspacePathPolicy.ResolveOwnedPath(root, relative, "Shader dependency");
            if (File.Exists(path))
            {
                return path;
            }
        }
        throw new InvalidDataException("Missing shader dependency " + relative);
    }

    void CollectTexture(Guid id, bool panorama = false)
    {
        Resolve(id, "Texture");
        _cpuTextures[id] = panorama || _cpuTextures.GetValueOrDefault(id);
    }

    static Map Read(string path)
    {
        using var reader = File.OpenText(path);
        return ReadMapping(path, reader);
    }

    static Map ReadMapping(string path, TextReader reader)
    {
        var yaml = new YamlStream();
        try
        {
            yaml.Load(reader);
        }
        catch (YamlDotNet.Core.YamlException error)
        {
            throw new InvalidDataException($"Invalid YAML at {Path.GetFileName(path)} line {error.Start.Line}. {error.Message}", error);
        }
        return yaml.Documents.Count == 1 && yaml.Documents[0].RootNode is Map data
            ? data : throw new InvalidDataException("Expected a YAML mapping in " + path);
    }

    static YamlNode? Get(Map data, string key) => data.Children.TryGetValue(key, out var node) ? node : null;
    static Sequence Items(Map data, string key) => Get(data, key) as Sequence ?? new();
    static Map Mapping(Map data, string key) => Get(data, key) as Map ?? new();
    static string Text(Map data, string key, string fallback = "") => (Get(data, key) as YamlScalarNode)?.Value ?? fallback;
    static bool Bool(Map data, string key, bool fallback = false) => bool.TryParse(Text(data, key), out var value) ? value : fallback;
    static int Integer(Map data, string key, int fallback) => int.TryParse(Text(data, key), out var value) ? value : fallback;
    static float Float(Map data, string key, float fallback) =>
        float.TryParse(Text(data, key), CultureInfo.InvariantCulture, out var value) && float.IsFinite(value) ? value : fallback;
    static Guid? Reference(Map data, string key) => AssetId(Get(data, key), key);
    static Guid? AssetId(YamlNode? node, string key)
    {
        var text = node is Map reference ? Text(reference, "fileId") : node?.ToString();
        if (text is null or "" or "NullFileId" or "null" or "~")
        {
            return null;
        }
        if (!Guid.TryParse(text, out var id))
        {
            throw new InvalidDataException($"Invalid asset ID for {key}. Expected a GUID, got '{text}'.");
        }
        return id == Guid.Empty ? null : id;
    }

    static float[] Vector(Map data, string key, params float[] fallback)
    {
        var vector = Items(data, key);
        for (int i = 0; i < Math.Min(fallback.Length, vector.Children.Count); i++)
        {
            fallback[i] = float.Parse(vector[i].ToString(), CultureInfo.InvariantCulture);
        }
        return fallback;
    }
}
