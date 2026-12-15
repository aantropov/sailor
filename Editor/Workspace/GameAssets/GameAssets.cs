#nullable enable

using System.Globalization;
using YamlDotNet.RepresentationModel;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;
using Sequence = YamlDotNet.RepresentationModel.YamlSequenceNode;

namespace SailorEditor.Workspace;

// The .world keeps the engine's prefab, instance ID and component semantics.
// Bind side data by owner or FileId, independently of prefab order.
internal sealed partial class GameAssets(string content, string engineContent,
    Action<string> report, CancellationToken token, string? httpDirectory = null)
{
    readonly string[] _contentRoots = [content, engineContent];
    sealed record Asset(string Path, Map Metadata, string Sidecar);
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

    // Native packages retain all files for dynamic path lookups. HTTP packages additionally
    // need an addressable file table and shader permutations for the selected render graphs.
    readonly HashSet<Guid> _collisionModels = [];
    readonly HashSet<Guid?> _renderers = [];
    readonly HashSet<Guid> _targets = [];
    readonly Dictionary<Guid, bool> _cpuTextures = [];
    readonly Dictionary<Guid, string> _sources = [];
    readonly HashSet<Guid> _clips = [];
    readonly List<ModelRequest> _renderModels = [];

    public static void PrepareStaged(string content, string engineContent, string scene,
        Action<string> report, CancellationToken token)
    {
        var assets = new GameAssets(content, engineContent, report, token);
        var world = assets.Collect(scene);
        assets.CollectStreams();
        foreach (var id in assets._collisionModels)
        {
            var asset = assets.Resolve(id, "Model");
            WriteYaml(asset.Sidecar, asset.Metadata);
        }
        // Only rewrite linked scenes. Keep ordinary native worlds and script-loaded content verbatim.
        if (assets._expandedLinks)
        {
            WriteYaml(WorkspacePathPolicy.ResolveOwnedPath(content, scene, "Startup scene"), world);
        }
    }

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
            _assets.Add(id, new(path, meta, sidecar));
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

    bool _expandedLinks;

    Map Collect(string scene)
    {
        Index(content);
        if (!WorkspacePathPolicy.IsSamePath(content, engineContent) && Directory.Exists(engineContent))
        {
            Index(engineContent);
        }
        var world = Read(WorkspacePathPolicy.ResolveOwnedPath(content, scene, "Startup scene"));
        var records = Items(world, "prefabs");
        _expandedLinks = records.Cast<Map>().Any(record => Reference(record, "fileId") != null);
        var prefabs = ExpandPrefabs(records);
        world.Children["prefabs"] = prefabs;
        foreach (Map prefab in prefabs)
        {
            token.ThrowIfCancellationRequested();
            var original = Items(prefab, "components");
            var runtime = new Sequence();
            foreach (Map obj in Items(prefab, "gameObjects"))
            {
                var indices = new Sequence();
                foreach (var item in Items(obj, "components"))
                {
                    if (!int.TryParse(item.ToString(), out int index) || (uint)index >= original.Children.Count)
                    {
                        throw new InvalidDataException("Invalid component index on " + Text(obj, "name"));
                    }
                    var component = (Map)original[index];
                    var properties = Mapping(component, "overrideProperties");
                    var type = Text(component, "typename");
                    if (PrepareComponent(type, properties, Text(obj, "instanceId")))
                    {
                        indices.Add(runtime.Children.Count.ToString(CultureInfo.InvariantCulture));
                        runtime.Add(component);
                    }
                }
                obj.Children["components"] = indices;
                _objectCount++;
            }
            prefab.Children["components"] = runtime;
        }

        return world;
    }

    bool PrepareComponent(string type, Map properties, string owner)
    {
        switch (type)
        {
            case "Sailor::EditorComponent":
                return false;
            case "Sailor::CameraComponent":
                var config = Reference(properties, "rendererConfig");
                _renderers.Add(config);
                if (config is { } renderer)
                {
                    Resolve(renderer, "FrameGraph");
                    properties.Children["rendererConfig"] = renderer.ToString("B");
                }
                if (Reference(properties, "renderTarget") is { } target)
                {
                    Resolve(target, "Texture");
                    _targets.Add(target);
                    NormalizeReference(properties, "renderTarget");
                }
                else
                {
                    _hasCamera = true;
                }
                return true;
            case "Sailor::ReflectionProbeComponent":
                _hasReflectionProbes = true;
                if (Reference(properties, "reflectionMap") is { } panorama)
                {
                    CollectTexture(panorama, true);
                    NormalizeReference(properties, "reflectionMap");
                }
                return true;
            case "Sailor::LandscapeComponent":
                AddLandscape(properties, owner);
                return true;
            case "Sailor::WorldStreamingComponent":
                _streamRequests.Add(Text(properties, "manifestPath"));
                return true;
            case "Sailor::ConvexCollisionComponent":
                if (Reference(properties, "collisionMesh") is { } shapeId)
                {
                    var shape = Resolve(shapeId, "Model");
                    shape.Metadata.Children["bShouldKeepCpuBuffers"] = "true";
                    _collisionModels.Add(shapeId);
                    NormalizeReference(properties, "collisionMesh");
                }
                return true;
            case "Sailor::MeshRendererComponent":
                if (Reference(properties, "model") != null)
                {
                    _renderModels.Add(CollectModel(properties));
                }
                NormalizeReference(properties, "model");
                return true;
            case "Sailor::AnimatorComponent":
                AddAnimator(properties);
                NormalizeReference(properties, "animation");
                NormalizeReference(properties, "controller");
                NormalizeReference(properties, "animationSet");
                return true;
            case "Sailor::LightComponent":
                if (Text(properties, "shadowType", "PCF") != "None")
                {
                    _shadows = true;
                }
                return true;
            case "Sailor::AudioSourceComponent":
                if (Reference(properties, "clip") is { } clip)
                {
                    Resolve(clip, "Audio");
                    _sources.TryAdd(clip, "audio");
                    NormalizeReference(properties, "clip");
                }
                return true;
            default:
                // A script can switch a camera to a different renderer during play.
                foreach (var value in properties.Children.Values)
                {
                    var fileId = value is Map reference ? Text(reference, "fileId") : (value as YamlScalarNode)?.Value;
                    if (Guid.TryParse(fileId, out var id) && _assets.TryGetValue(id, out var asset) &&
                        Text(asset.Metadata, "assetInfoType") == "Sailor::FrameGraphAssetInfo")
                    {
                        _renderers.Add(id);
                    }
                }
                return true;
        }
    }

    static void NormalizeReference(Map properties, string name)
    {
        if (Get(properties, name) is YamlScalarNode value)
        {
            properties.Children[name] = new Map { { "fileId", value }, { "instanceId", "NullInstanceId" } };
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
