#nullable enable

using System.Globalization;
using System.Numerics;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text.Json;
using YamlDotNet.RepresentationModel;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;
using Sequence = YamlDotNet.RepresentationModel.YamlSequenceNode;

namespace SailorEditor.Workspace;

// The .world keeps the engine's prefab, instance ID and component semantics.
// Bind side data by owner or FileId, independently of prefab order.
internal sealed partial class WebGpuAssets(string output, string content, string engineContent, Stream geometry,
    Action<string> report, CancellationToken token)
{
    // Match the RHI's VertexP3N3T3B3UV2C4 and VertexP3N3T3B3UV2C4I4W4 layouts.
    [StructLayout(LayoutKind.Sequential)]
    readonly record struct MeshVertex(Vector2 Uv, Vector3 Position, Vector3 Normal, Vector3 Tangent, Vector3 Bitangent, Vector4 Color);
    [StructLayout(LayoutKind.Sequential)]
    readonly record struct SkinnedVertex(MeshVertex Vertex, int X, int Y, int Z, int W, Vector4 Weights);
    static readonly int MeshStride = Marshal.SizeOf<MeshVertex>();
    static readonly int SkinnedStride = Marshal.SizeOf<SkinnedVertex>();
    readonly string[] _contentRoots = [content, engineContent];
    readonly Dictionary<string, string> _programs = [];
    readonly Dictionary<string, Map> _shaders = [];
    readonly HashSet<string> _generatedDepth = [];
    readonly Dictionary<string, object> _jobs = [];
    readonly HashSet<(string Shader, string Defines, string Inputs)> _screenPrograms = [];
    sealed record Asset(string Path, Map Metadata);
    sealed record Mesh(Guid FileId, int MeshIndex, string? File, long Bytes, int Lods, float Reduction);
    sealed record Draw(int Source, long VertexOffset, int VertexStride, long IndexOffset, int Count, int Slot,
        int MeshIndex, float[] Bounds);
    sealed record Model(int Geometry, int[] Materials, string[] Overrides);
    sealed record Texture(string File, bool Srgb, bool Mips, bool Repeat, bool Nearest, bool Target = false, Guid FileId = default);
    readonly Dictionary<Guid, Asset> _assets = [];
    readonly Dictionary<string, Guid> _shaderIds = [];
    readonly Dictionary<string, int> _modelIds = [];
    readonly List<Model> _models = [];
    readonly Dictionary<(Guid, int), int> _geometryIds = [];
    readonly List<List<Draw>> _draws = [];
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

    public static bool Export(string content, string engineContent, string scene, string output, string jobFile,
        Action<string> report, CancellationToken token, string? workspace = null)
    {
        try
        {
            using var geometry = File.Create(Path.Combine(output, "geometry.bin"));
            content = WorkspacePathPolicy.NormalizePhysicalPath(content);
            engineContent = WorkspacePathPolicy.NormalizePhysicalPath(engineContent);
            var exporter = new WebGpuAssets(output, content, engineContent, geometry, report, token);
            if (workspace != null)
            {
                var path = WorkspacePathPolicy.ResolveOwnedPath(workspace, "ProjectSettings.yaml", "Graphics profile");
                if (File.Exists(path))
                {
                    var settings = Read(path);
                    var graphics = Mapping(settings, "graphics");
                    var webLimit = Get(Mapping(settings, "webGPU"), "maxResolution");
                    exporter._quality = Text(graphics, "defaultQuality", "High");
                    exporter._presets = Mapping(graphics, "presets");
                    // Camera presets share a single device and texture budget.
                    exporter.ReadTextureBudget(Mapping(exporter._presets, exporter._quality));
                    foreach (Map profile in exporter._presets.Children.Values)
                    {
                        if (webLimit != null)
                        {
                            profile.Children["maxResolution"] = webLimit;
                        }
                        exporter._cloudsDithering |= Bool(profile, "cloudsDithering");
                        exporter._contactShadows |= Float(Mapping(profile, "contactShadows"), "strength", 0) > 0;
                    }
                }
            }
            exporter.Index(content);
            if (!WorkspacePathPolicy.IsSamePath(content, engineContent) && Directory.Exists(engineContent))
            {
                exporter.Index(engineContent);
            }
            exporter.WriteWorld(Read(WorkspacePathPolicy.ResolveOwnedPath(content, scene, "Startup scene")));
            File.WriteAllText(jobFile, JsonSerializer.Serialize(exporter._jobs, JsonSerializerOptions.Web));
            return exporter._clouds != null;
        }
        catch (Exception ex) when (ex is YamlDotNet.Core.YamlException or FormatException or OverflowException
            or IndexOutOfRangeException or KeyNotFoundException or InvalidCastException)
        {
            throw new InvalidDataException($"Invalid WebGPU asset in {scene}. {ex.Message}", ex);
        }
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

    // Preserve engine paths in the virtual filesystem. Only opaque, flat names are served over HTTP.
    string IncludeFile(string relative, string path)
    {
        token.ThrowIfCancellationRequested();
        if (!_contentFiles.ContainsKey(relative))
        {
            using var source = File.OpenRead(path);
            string file = Convert.ToHexString(SHA256.HashData(source).AsSpan(0, 16)) + ".data";
            string destination = Path.Combine(output, file);
            if (!File.Exists(destination))
            {
                source.Position = 0;
                using var copy = File.Create(destination);
                source.CopyTo(copy);
            }
            _contentFiles.Add(relative, file);
        }
        return relative;
    }

    Map CatalogAsset(string type, Asset asset) => new()
    {
        { "type", type }, { "metadata", asset.Metadata }, { "path", ContentPath(asset.Path) }
    };

    Map SourceAsset(string type, Asset asset)
    {
        IncludeFile(ContentPath(asset.Path), asset.Path);
        return CatalogAsset(type, asset);
    }

    void WriteWorld(Map world)
    {
        string name = Text(world, "name", "Sailor");
        var prefabs = ExpandPrefabs(Items(world, "prefabs"));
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
        if (!_hasCamera)
        {
            throw new InvalidDataException("The startup scene needs a game camera.");
        }
        WriteStreams();
        IncludeRuntimeModels();
        var materials = _materialIds.OrderBy(pair => pair.Value)
            .Select(pair => Material(pair.Key.Id, pair.Key.Skinned, pair.Key.Landscape, _particleMaterials.Contains(pair.Value))).ToArray();
        if (_clouds != null)
        {
            IncludeFile("StarsColor.yaml", Find("StarsColor.yaml"));
            IncludeFile("BSC5", Find("BSC5"));
        }
        foreach (var file in _particleFiles)
        {
            IncludeFile(file, Find(file));
        }
        var options = new EnumerationOptions { RecurseSubdirectories = true, AttributesToSkip = FileAttributes.ReparsePoint };
        foreach (var path in Directory.EnumerateFiles(content, "*", options).Order(StringComparer.Ordinal))
        {
            var relative = Path.GetRelativePath(content, path).Replace('\\', '/');
            if (_particleFiles.Contains(relative) || !relative.StartsWith("StreamingAssets/", StringComparison.Ordinal) &&
                (!relative.EndsWith(".bin", StringComparison.OrdinalIgnoreCase) || File.Exists(Path.ChangeExtension(path, ".gltf"))))
            {
                continue;
            }
            IncludeFile(relative, path);
        }
        IncludeRendererShaders();
        var shaders = new Map();
        foreach (var (path, source) in _shaders)
        {
            // Program permutations share one ShaderAsset. GLSL stays in the build inputs.
            var metadata = new Map(source.Children.Where(field =>
                !field.Key.ToString().StartsWith("glsl", StringComparison.Ordinal)));
            if (_generatedDepth.Contains(path))
            {
                // The compiler derives this permutation for custom depth passes.
                metadata.Children["defines"] = new Sequence(Items(source, "defines").Children) { "DEPTH_ONLY" };
            }
            shaders.Add(ContentPath(path), metadata);
        }
        // Repacking or reordering resources must leave the world and its FileIds intact.
        Write("scene.world", new Map { { "name", name }, { "prefabs", prefabs } });
        Write("assets.yaml", new Map
        {
            { "version", "7" }, { "assets", _package }, { "shaders", shaders },
            { "landscapes", _landscapes },
            { "graphics", new Map { { "defaultQuality", _quality }, { "presets", _presets } } }
        });

        void Write(string file, Map document)
        {
            using var writer = File.CreateText(Path.Combine(output, file));
            new YamlStream(new YamlDocument(document)).Save(writer, false);
        }

        var draws = _draws.SelectMany(model => model).ToArray();
        var manifest = new
        {
            name, objects = _objectCount, draws, meshes = _meshes, models = _models, materials, files = _contentFiles,
            images = _images, terrainMaterials = _terrainMaterials,
            sky = _clouds, graphSamplers = _graphSamplers, sceneDepth = _sceneDepth
        };
        File.WriteAllText(Path.Combine(output, "game.json"), JsonSerializer.Serialize(manifest, JsonSerializerOptions.Web));
        report($"WebGPU prepared {_objectCount} objects, {draws.Length} draw groups and {materials.Length} materials.");
    }

    // Keep the graph at its virtual path. Resolve each camera by the same FileId as on desktop.
    void IncludeRenderer(Guid? config)
    {
        var id = config ?? FileIdAt("DefaultRenderer.renderer");
        if (_graphSamplers.ContainsKey(id))
        {
            return;
        }
        var asset = Resolve(id, "FrameGraph");
        if (config is null)
        {
            // A workspace can replace the default graph while keeping its engine sidecar.
            asset = asset with { Path = Find("DefaultRenderer.renderer") };
        }
        var graph = Read(asset.Path);
        graph.Children["frame"] = new Sequence(Items(graph, "frame").Cast<Map>().Where(pass =>
            Text(pass, "name") is not ("GlobalIlluminationResolve" or "EditorReadback" or "CopyTextureToRam" or "CPUPathTracerNode")));
        using var writer = new StringWriter(CultureInfo.InvariantCulture);
        new YamlStream(new YamlDocument(graph)).Save(writer, false);
        _package.Add(id.ToString(), CatalogAsset("renderer", asset));
        _contentFiles.Add(ContentPath(asset.Path), new { text = writer.ToString() });

        var textures = new Dictionary<string, Texture>();
        foreach (Map sampler in Items(graph, "samplers"))
        {
            var uid = Reference(sampler, "fileId") ?? FileIdAt(Text(sampler, "path"));
            textures.Add(Text(sampler, "name"), ReadTexture(uid));
        }
        _graphSamplers.Add(id, textures);
        var resources = Items(graph, "renderTargets").Cast<Map>().Select(node => Text(node, "name"))
            .Concat(textures.Keys).Append("BackBuffer").ToHashSet(StringComparer.Ordinal);
        foreach (Map pass in Items(graph, "frame"))
        {
            var options = Links(pass, "string");
            var targets = Links(pass, "renderTargets");
            string node = Text(pass, "name");
            _nodes.Add(node);
            switch (node)
            {
                case "RenderScene":
                    _surface |= targets.ContainsKey("reflectionSurface");
                    _sceneDepth |= targets.ContainsKey("sceneDepth");
                    break;
                case "PostProcess":
                case "MotionBlur":
                case "TAA":
                    if (node == "TAA")
                    {
                        // The temporal node publishes its camera's HDR result and two history samplers.
                        resources.UnionWith(["TAAResult", "TAAHistory", "TAAHistoryDepth"]);
                    }
                    string shader = options.GetValueOrDefault("shader", node == "MotionBlur" ? "Shaders/MotionBlur.shader" : "");
                    string[] defines = Defines(options);
                    foreach (var target in targets.Values)
                    {
                        if (!resources.Contains(target))
                        {
                            throw new InvalidDataException($"Unresolved screen input {target} in {shader}.");
                        }
                    }
                    // Share permutations across camera presets without skipping input validation.
                    var inputs = targets.Keys.Order(StringComparer.Ordinal).ToArray();
                    if (_screenPrograms.Add((shader, string.Join(' ', defines), string.Join(',', inputs))))
                    {
                        AddShader("screen" + _jobs.Count, Find(shader), false, defines, inputs);
                    }
                    break;
                case "ExperimentalParticles":
                    IncludeParticles(options);
                    break;
                case "DebugView":
                    foreach (var define in new[] { "AO", "CASCADES", "LIGHT_TILES" })
                    {
                        AddProgram("debug" + _jobs.Count, Find(options["shader"]), define);
                    }
                    break;
                case "ShadowPrepass":
                    _shadows = true;
                    break;
                case "Sky":
                    _sunShafts |= options.GetValueOrDefault("SunShafts") != "false";
                    _clouds ??= ReadTexture(FileIdAt("Textures/CloudsMap.png"));
                    if (_cloudsDithering)
                    {
                        const string sampler = "g_ditherPatternSampler";
                        var dither = textures.GetValueOrDefault(sampler) ?? ReadTexture(FileIdAt("Textures/DitherPattern.png"));
                        textures[sampler] = dither with { Srgb = false, Mips = false };
                    }
                    break;
            }
        }
    }

    void IncludeParticles(Dictionary<string, string> options)
    {
        string file = options["particlesData"];
        string frames = Path.ChangeExtension(file, ".dat");
        var header = Read(Find(file));
        int count = Integer(header, "n", 0), length = Integer(header, "frames", 0);
        int traces = Integer(header, "traceFrames", 0);
        if (count < 1 || length < 1 || traces < 1 || Integer(header, "fps", 0) < 1 ||
            checked((long)count * length * 80) != new FileInfo(Find(frames)).Length ||
            (long)count * traces > int.MaxValue / 112)
        {
            throw new InvalidDataException("Invalid particle frame data in " + file);
        }
        _particleFiles.Add(file);
        _particleFiles.Add(frames);
        int source = AddModel(new Map { { "model", FileIdAt(options["particleModel"]).ToString() } }, false);
        var shadow = (FileIdAt(options["particleShadowMaterial"]), false, -1);
        _materialIds.TryAdd(shadow, _materialIds.Count);
        _particleMaterials.Add(_models[source].Materials[0]);
        _particleMaterials.Add(_materialIds[shadow]);
    }

    void IncludeRendererShaders()
    {
        if (_particleFiles.Count != 0)
        {
            AddShader("particles", Find("Experimental/MeshParticles/ComputeParticles.shader"), true, []);
        }
        var attachment = Find("Shaders/Attachment.shader");
        AddProgram("filter", attachment);
        AddProgram("resolveDepth", attachment, "RESOLVE_DEPTH");
        AddProgram("resolveMsaa", attachment, "RESOLVE_DEPTH", "MSAA");
        AddProgram("clearTile", attachment, "CLEAR_TILE");
        AddProgram("blit", Find("Shaders/Blit.shader"));
        if (_hasReflectionProbes)
        {
            AddProgram("captureSky", Find("Shaders/ReflectionCaptureSky.shader"));
            AddProgram("captureFace", Find("Shaders/ReflectionCaptureFace.shader"));
        }
        if (_nodes.Contains("LightCulling") || _hasReflectionProbes)
        {
            AddCompute("lightCulling", "ComputeLightCulling");
        }
        if (_nodes.Contains("DepthHighZ"))
        {
            AddCompute("highZ", "ComputeDepthHighZ");
            AddCompute("highZInput", "ComputeDepthHighZ", "DEPTH_INPUT");
            AddCompute("highZMsaa", "ComputeDepthHighZ", "MSAA_DEPTH_INPUT");
        }
        if (_nodes.Contains("DepthPrepass") || _nodes.Contains("RenderScene"))
        {
            AddCompute("culling", "ComputeMeshCulling", "OCCLUSION_CULLING");
            AddCompute("frustum", "ComputeMeshCulling");
            AddCompute("depthFrustum", "ComputeMeshCulling", "DEPTH_INSTANCE_LAYOUT");
            AddCompute("depthCulling", "ComputeMeshCulling", "DEPTH_INSTANCE_LAYOUT", "OCCLUSION_CULLING");
        }
        if ((_nodes.Contains("LinearizeDepth") || _hasReflectionProbes) && !_jobs.ContainsKey("linearize"))
        {
            AddProgram("linearize", Find("Shaders/LinearizeDepth.shader"));
        }
        if (_nodes.Contains("AtmosphericFog"))
        {
            AddProgram("fog", Find("Shaders/AtmosphericFog.shader"));
        }
        if (_nodes.Contains("EyeAdaptation"))
        {
            AddCompute("histogram", "ComputeHistogram");
            AddCompute("luminance", "ComputeAverageLuminance");
        }
        if (_nodes.Contains("Bloom"))
        {
            AddCompute("downscale", "ComputeBloomDownscale");
            AddCompute("upscale", "ComputeBloomUpscale");
        }
        if (_nodes.Contains("RenderImGui"))
        {
            AddProgram("ui", Find("Shaders/ImGuiUI.shader"));
        }
        if (_shadows || _hasReflectionProbes)
        {
            AddProgram("blurH", Find("Shaders/Blur.shader"), "HORIZONTAL", "EVSM");
            AddProgram("blurV", Find("Shaders/Blur.shader"), "VERTICAL", "EVSM");
        }
        if (_clouds != null)
        {
            var sky = Find("Shaders/Sky.shader");
            AddProgram("sky", sky);
            foreach (var pass in new[] { "FILL", "CLOUDS", "SUN", "COMPOSE" })
            {
                AddProgram("sky" + pass, sky, pass);
            }
            if (_cloudsDithering)
            {
                AddProgram("skyDither", sky, "CLOUDS", "DITHER");
            }
            AddProgram("cloudsResolve", Find("Shaders/CloudsResolve.shader"));
            if (_sunShafts)
            {
                AddProgram("sunShafts", Find("Shaders/SunShafts.shader"));
            }
            AddProgram("stars", Find("Shaders/Stars.shader"));
        }
        if (_nodes.Contains("Environment") || _hasReflectionProbes)
        {
            AddCompute("brdf", "ComputeBrdfLut");
            AddCompute("irradiance", "ComputeIrradianceMap");
            AddCompute("specular", "ComputeEnvMap_IBL");
            AddCompute("sheen", "ComputeSheenEnvMap");
            AddCompute("equirect", "ComputeEquirect2Cube");
        }
    }

    static Dictionary<string, string> Links(Map pass, string section) => Items(pass, section).Cast<Map>()
        .SelectMany(map => map.Children).ToDictionary(pair => pair.Key.ToString(), pair => pair.Value.ToString());

    static string[] Defines(Dictionary<string, string> options) => options.GetValueOrDefault("defines") is { } value
        && value is not ("~" or "null") ? value.Split(' ', StringSplitOptions.RemoveEmptyEntries) : [];

    // Return true for components instantiated in WebAssembly. Browser-only data is cooked separately.
    bool PrepareComponent(string type, Map properties, string owner)
    {
        switch (type)
        {
            case "Sailor::EditorComponent":
                return false;
            case "Sailor::CameraComponent":
                var config = Reference(properties, "rendererConfig");
                IncludeRenderer(config);
                if (config is { } renderer)
                {
                    properties.Children["rendererConfig"] = renderer.ToString("B");
                }
                if (Reference(properties, "renderTarget") is { } target)
                {
                    AddTarget(target);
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
                    IncludeCpuTexture(panorama, true);
                    NormalizeReference(properties, "reflectionMap");
                }
                return true;
            case "Sailor::LandscapeComponent":
                AddLandscape(properties, owner);
                return true;
            case "Sailor::WorldStreamingComponent":
                _streamRequests.Add(Text(properties, "manifestPath"));
                return true;
            case "Sailor::MeshRendererComponent":
                if (Reference(properties, "model") != null)
                {
                    AddModel(properties, false);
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
                    if (!_package.Children.ContainsKey(clip.ToString()))
                    {
                        var asset = Resolve(clip, "Audio");
                        if (Path.GetExtension(asset.Path).ToLowerInvariant() is not (".wav" or ".mp3" or ".flac"))
                        {
                            throw new InvalidDataException("Unsupported audio clip " + ContentPath(asset.Path));
                        }
                        _package.Add(clip.ToString(), SourceAsset("audio", asset));
                    }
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
                        IncludeRenderer(id);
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

    int AddModel(Map properties, bool lazy)
    {
        var id = Reference(properties, "model") ?? throw new InvalidDataException("A streamed mesh needs a model.");
        var asset = Resolve(id, "Model");
        int mesh = Integer(properties, "meshIndex", -1);
        var overrides = Items(properties, "overrideMaterials").Select(item => AssetId(item, "overrideMaterials")).ToArray();
        string key = $"{id}/{mesh}/" + string.Join("/", overrides);
        if (_modelIds.TryGetValue(key, out int source))
        {
            return source;
        }
        var materials = Items(asset.Metadata, "materials").Select(item => item.ToString()).ToList();
        for (int slot = 0; slot < overrides.Length; ++slot)
        {
            if (slot >= materials.Count)
            {
                materials.Add("");
            }
            if (overrides[slot] is { } material)
            {
                materials[slot] = material.ToString();
            }
        }
        // Material overrides only change the draw bindings. All permutations share the
        // vertex and index buffers, including the generated LODs and streamed payload.
        if (!_geometryIds.TryGetValue((id, mesh), out int buffer))
        {
            if (Path.GetExtension(asset.Path).ToLowerInvariant() is not (".gltf" or ".glb"))
            {
                throw new InvalidDataException($"WebGPU requires a glTF or GLB model. {Path.GetFileName(asset.Path)}");
            }
            var scale = Matrix4x4.CreateScale(Float(asset.Metadata, "unitScale", 1));
            var surfaces = WorldChunkGeometry.Read(asset.Path, scale, materials, mesh, Bool(asset.Metadata, "bFlipTexcoordY"), token,
                gltf => AddModelAsset(id, asset, gltf));
            buffer = _meshes.Count;
            _geometryIds.Add((id, mesh), buffer);
            var draws = new List<Draw>();
            _draws.Add(draws);
            string? file = lazy ? MeshName($"{id}/{mesh}") : null;
            using var separate = file != null ? File.Create(Path.Combine(output, file)) : null;
            var target = separate ?? geometry;
            long start = target.Position;
            foreach (var surface in surfaces)
            {
                var min = new Vector3(float.MaxValue);
                var max = new Vector3(float.MinValue);
                foreach (var vertex in surface.Vertices)
                {
                    min = Vector3.Min(min, vertex.Position);
                    max = Vector3.Max(max, vertex.Position);
                }
                // The GPU binds the entire file. Base vertex is measured in whole vertices.
                int vertexStride = surface.Skin == null ? MeshStride : SkinnedStride;
                long vertexOffset = (target.Position + vertexStride - 1) / vertexStride * vertexStride;
                target.Position = vertexOffset;
                WriteVertices(surface, target, vertexStride);
                long indexOffset = target.Position;
                target.Write(MemoryMarshal.AsBytes(surface.Indices.AsSpan()));
                var center = (min + max) * .5f;
                var extent = (max - min) * .5f;
                draws.Add(new(buffer, vertexOffset, vertexStride, indexOffset, surface.Indices.Length,
                    surface.MaterialIndex, surface.MeshIndex, [center.X, center.Y, center.Z, extent.X, extent.Y, extent.Z]));
            }
            int lods = Bool(asset.Metadata, "bGenerateLods", true)
                ? Math.Clamp(Integer(asset.Metadata, "numGeneratedLods", 2), 0, 8) : 0;
            _meshes.Add(new(id, mesh, file, target.Position - start, lods,
                Math.Clamp(Float(asset.Metadata, "lodReductionFactor", .5f), .05f, .95f)));
        }
        var bindings = _draws[buffer].Select(draw =>
        {
            if (draw.Slot >= materials.Count || !Guid.TryParse(materials[draw.Slot], out var material))
            {
                throw new InvalidDataException($"Missing material slot {draw.Slot} in {asset.Path}.");
            }
            var binding = (material, draw.VertexStride == SkinnedStride, -1);
            _materialIds.TryAdd(binding, _materialIds.Count);
            return _materialIds[binding];
        }).ToArray();
        source = _models.Count;
        _modelIds.Add(key, source);
        _models.Add(new(buffer, bindings, overrides.Select(value => value?.ToString() ?? "NullFileId").ToArray()));
        return source;
    }

    object Material(Guid id, bool skinned, int landscape, bool particle)
    {
        token.ThrowIfCancellationRequested();
        var data = new Map();
        if (id != Guid.Empty)
        {
            var material = Resolve(id, "Material");
            var text = File.ReadAllText(material.Path);
            if (!_package.Children.ContainsKey(id.ToString()))
            {
                _package.Add(id.ToString(), CatalogAsset("material", material));
                // Mount short .mat files without issuing a separate HTTP request for every material.
                _contentFiles.Add(ContentPath(material.Path), new { text });
            }
            using var reader = new StringReader(text);
            data = ReadMapping(material.Path, reader);
        }
        var shader = Reference(data, "shaderUid") is { } uid ? Resolve(uid, "Shader").Path :
            Find(landscape >= 0 ? "Shaders/Landscape.shader" : "Shaders/Standard_glTF.shader");
        if (!_shaders.TryGetValue(shader, out var shaderData))
        {
            _shaders.Add(shader, shaderData = ReadShader(shader));
        }
        var supported = Items(shaderData, "defines").Select(node => node.ToString()).ToArray();
        string queue = Text(data, "renderQueue", "Opaque");
        string[] skin = skinned ? ["SKINNING"] : [];
        var keywords = Items(data, "defines").Select(define => define.ToString())
            .Where(d => d is not ("SKINNING" or "MOTIONS" or "SSLR_SURFACE")).Concat(skin).ToList();
        if ((_nodes.Contains("MotionBlur") || _nodes.Contains("TAA")) && supported.Contains("MOTIONS"))
        {
            keywords.Add("MOTIONS");
        }
        if (_surface && queue != "Transparent" && supported.Contains("SSLR_SURFACE"))
        {
            keywords.Add("SSLR_SURFACE");
        }
        if (supported.Contains("SUPPORT_LIGHTS_OVERFLOW"))
        {
            keywords.Add("SUPPORT_LIGHTS_OVERFLOW");
        }
        string[] defines = keywords.Distinct().Order(StringComparer.Ordinal).ToArray();
        string key = shader + "|" + string.Join(",", defines);
        if (!_programs.TryGetValue(key, out string? program))
        {
            program = "material" + _programs.Count;
            _programs.Add(key, program);
            AddProgram(program, shader, defines);
        }
        var textures = new Dictionary<string, Texture>();
        var samplers = Mapping(data, "samplers");
        if (landscape >= 0)
        {
            var layers = _layers[landscape];
            for (int i = 0; i < Math.Min(layers.Children.Count, 4); ++i)
            {
                if (AssetId(layers[i], "layerTextures") is { } layer)
                {
                    samplers.Children[$"layer{i}Sampler"] = layer.ToString();
                }
            }
        }
        foreach (var name in samplers.Children.Keys.Select(node => node.ToString()))
        {
            if (Reference(samplers, name) is { } texture)
            {
                var image = ReadTexture(texture);
                if (!image.Target)
                {
                    PrepareMipFiles(image);
                }
                textures[name.Split('.').Last()] = image;
            }
        }
        if (queue == "Transparent" && !_jobs.ContainsKey("linearize"))
        {
            AddProgram("linearize", Find("Shaders/LinearizeDepth.shader"));
        }
        string? shadow = null;
        bool masked = queue == "Masked";
        string[] depthDefines = masked ? [..skin, "MASKED"] : skin;
        string depthSuffix = (skinned ? "Skin" : "") + (masked ? "Masked" : "");
        if (_contactShadows && !_jobs.ContainsKey("linearize"))
        {
            AddProgram("linearize", Find("Shaders/LinearizeDepth.shader"));
        }
        bool depthWrite = Bool(data, "bEnableZWrite", queue != "Transparent");
        bool depthTest = Bool(data, "bEnableDepthTest", true);
        bool prepass = !particle && (queue is "Opaque" or "Masked") && depthTest && depthWrite &&
            (_nodes.Contains("DepthPrepass") || _hasReflectionProbes);
        bool depth = prepass && Bool(data, "bCustomDepthShader", false);
        if (depth && !supported.Contains("DEPTH_ONLY"))
        {
            _generatedDepth.Add(shader);
        }
        else if (depth && !_jobs.ContainsKey(program + "Depth"))
        {
            AddProgram(program + "Depth", shader, [..defines, "DEPTH_ONLY"]);
        }
        if (prepass && !_jobs.ContainsKey("depth" + depthSuffix))
        {
            AddProgram("depth" + depthSuffix, Find("Shaders/DepthOnly.shader"), depthDefines);
        }
        if (!particle && (_shadows || _hasReflectionProbes) && queue is "Opaque" or "Masked")
        {
            string? variant = supported.Contains("PACKED_SHADOW_CASTER") ? "PACKED_SHADOW_CASTER" : null;
            shadow = (variant == null ? "shadow" : program + "Shadow") + depthSuffix;
            if (!_jobs.ContainsKey(shadow))
            {
                if (variant == null)
                {
                    var caster = Find("Shaders/ShadowCaster.shader");
                    AddProgram(shadow, caster, depthDefines);
                    AddProgram(shadow + "Evsm", caster, [..depthDefines, "EVSM"]);
                }
                else
                {
                    var options = defines.Append(variant).ToList();
                    if (masked && supported.Contains("ALPHA_CUTOUT"))
                    {
                        options.Add("ALPHA_CUTOUT");
                    }
                    AddProgram(shadow, shader, options.Distinct().ToArray());
                    if (supported.Contains("EVSM"))
                    {
                        AddProgram(shadow + "Evsm", shader, [..options.Distinct(), "EVSM"]);
                    }
                }
            }
        }
        return new
        {
            fileId = id == Guid.Empty ? "" : id.ToString(), program, shadow, depth, skinned, particle, textures,
            queue, motion = defines.Contains("MOTIONS"), surface = defines.Contains("SSLR_SURFACE")
        };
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

    void AddCompute(string id, string shader, params string[] defines) => AddShader(id, Find("Shaders/" + shader + ".shader"), true, defines);

    void AddProgram(string id, string path, params string[] defines) => AddShader(id, path, false, defines);

    void AddShader(string id, string path, bool compute, string[] defines, string[]? inputs = null)
    {
        if (!path.EndsWith(".shader", StringComparison.OrdinalIgnoreCase))
        {
            throw new InvalidDataException("Expected a Sailor .shader file.");
        }
        if (!_shaders.TryGetValue(path, out var shader))
        {
            _shaders.Add(path, shader = ReadShader(path));
        }
        var name = Path.GetFileName(path) + (defines.Length == 0 ? "" : " " + string.Join(" ", defines));
        var supported = Items(shader, "defines").Select(node => node.ToString()).ToHashSet(StringComparer.Ordinal);
        if (defines.Any(d => !supported.Contains(d) || d.Any(c => !char.IsAsciiLetterOrDigit(c) && c != '_')))
        {
            throw new InvalidDataException("Unsupported shader permutation " + name);
        }
        // Keep build errors in the source file's coordinates after joining the
        // shared includes and the stage-specific YAML literal.
        static string Line(string file, long line) =>
            $"#line {line} \"{Path.GetFileName(file).Replace('"', '_')}\"\n";
        var includes = Items(shader, "includes").Select(node =>
        {
            var include = node.ToString();
            if (!include.EndsWith(".glsl", StringComparison.OrdinalIgnoreCase))
            {
                throw new InvalidDataException("Unsupported GLSL include in " + name);
            }
            return Line(include, 1) + File.ReadAllText(Find(include));
        });
        var shared = Text(shader, "glslCommon") +
            "\n#extension GL_GOOGLE_cpp_style_line_directive : enable\n#define SAILOR_WEBGPU\n" +
            string.Concat(defines.Select(d => "#define " + d + "\n"));
        var body = string.Join("\n", includes) + "\n";
        var stages = new Dictionary<string, string>();
        foreach (var (stage, field) in new[] { ("vert", "Vertex"), ("frag", "Fragment"), ("comp", "Compute") })
        {
            if (Get(shader, "glsl" + field) is YamlScalarNode { Value.Length: > 0 } source)
            {
                stages[stage] = shared + "#define " + field.ToUpperInvariant() + "\n" + body +
                    Line(path, source.Start.Line + 1) + source.Value;
            }
        }
        if (compute ? !stages.ContainsKey("comp") :
            !stages.ContainsKey("vert") || !stages.ContainsKey("frag"))
        {
            throw new InvalidDataException("Missing shader stage in " + name);
        }
        string asset = ContentPath(path);
        if (_shaderIds.TryGetValue(path, out var shaderId) && !_package.Children.ContainsKey(shaderId.ToString()))
        {
            _package.Add(shaderId.ToString(), CatalogAsset("shader", _assets[shaderId]));
        }
        _jobs.Add(id, new { name, stages, asset, defines, inputs });
    }

    static (Vector3 Tangent, Vector3 Bitangent)[] GenerateTangents(WorldChunkGeometry.Surface surface)
    {
        var vertices = surface.Vertices;
        var frames = new (Vector3 Tangent, Vector3 Bitangent)[vertices.Length];
        var indices = surface.Indices;
        for (int i = 0; i < indices.Length; i += 3)
        {
            var a = vertices[indices[i]];
            var b = vertices[indices[i + 1]];
            var c = vertices[indices[i + 2]];
            var u = b.Uv - a.Uv;
            var v = c.Uv - a.Uv;
            var determinant = u.X * v.Y - u.Y * v.X;
            if (Math.Abs(determinant) < 1e-6f)
            {
                continue;
            }
            var edge1 = b.Position - a.Position;
            var edge2 = c.Position - a.Position;
            var tangent = WorldChunkGeometry.UnitDirection((edge1 * v.Y - edge2 * u.Y) / determinant);
            var bitangent = WorldChunkGeometry.UnitDirection((edge2 * u.X - edge1 * v.X) / determinant);
            for (int j = i; j < i + 3; ++j)
            {
                frames[indices[j]].Tangent += tangent;
                frames[indices[j]].Bitangent += bitangent;
            }
        }
        return frames;
    }

    static void WriteVertices(WorldChunkGeometry.Surface surface, Stream target, int stride)
    {
        var vertices = surface.Vertices;
        var frames = surface.Tangents ?? GenerateTangents(surface);
        var packed = GC.AllocateUninitializedArray<byte>(checked(vertices.Length * stride));
        for (int i = 0; i < vertices.Length; i++)
        {
            var n = vertices[i].Normal;
            if (n.LengthSquared() < 1e-10f)
            {
                n = Vector3.UnitY;
            }
            // ModelGeometry::SanitizeVertexFrame and BuildForwardVertexFrame use axis × normal.
            var (t, bitangent) = frames[i];
            t = WorldChunkGeometry.UnitDirection(t);
            t -= n * Vector3.Dot(t, n);
            if (t.LengthSquared() < 1e-8f)
            {
                t = Vector3.Cross(Math.Abs(n.Y) < .999f ? Vector3.UnitY : Vector3.UnitX, n);
            }
            t = Vector3.Normalize(t);
            var perpendicular = Vector3.Cross(n, t);
            var v = vertices[i];
            var vertex = new MeshVertex(v.Uv, v.Position, n, t,
                Vector3.Dot(perpendicular, bitangent) < 0 ? -perpendicular : perpendicular, v.Color);
            var output = packed.AsSpan(i * stride, stride);
            if (surface.Skin is { } skin)
            {
                var b = skin[i];
                var skinned = new SkinnedVertex(vertex, b.X, b.Y, b.Z, b.W, b.Weights);
                MemoryMarshal.Write(output, in skinned);
            }
            else
            {
                MemoryMarshal.Write(output, in vertex);
            }
        }
        target.Write(packed);
    }

    Guid FileIdAt(string path) => Reference(Read(Find(path + ".asset")), "fileId") ??
        throw new InvalidDataException("Missing fileId for " + path);

    void AddTarget(Guid id)
    {
        if (_package.Children.ContainsKey(id.ToString()))
        {
            return;
        }
        var asset = Resolve(id, "Texture");
        if (!asset.Path.EndsWith(".rendertexture", StringComparison.OrdinalIgnoreCase))
        {
            throw new InvalidDataException($"Camera output {id} must be a render texture.");
        }
        var entry = CatalogAsset("target", asset);
        entry.Add("descriptor", Read(asset.Path));
        _package.Add(id.ToString(), entry);
    }

    void IncludeCpuTexture(Guid id, bool panorama = false)
    {
        var asset = Resolve(id, "Texture");
        if (Integer(asset.Metadata, "glbTextureIndex", -1) >= 0 &&
            asset.Path.EndsWith(".gltf", StringComparison.OrdinalIgnoreCase))
        {
            using var source = WorldChunkGeometry.OpenGltf(asset.Path, out _);
            IncludeGltf(asset.Path, source.RootElement, includeImages: true);
        }
        IncludeFile(ContentPath(asset.Path), asset.Path);
        if (panorama || !_package.Children.ContainsKey(id.ToString()))
        {
            _package.Children[id.ToString()] = CatalogAsset(panorama ? "panorama" : "texture", asset);
        }
    }

    Texture ReadTexture(Guid id)
    {
        var asset = Resolve(id, "Texture");
        if (asset.Path.EndsWith(".rendertexture", StringComparison.OrdinalIgnoreCase))
        {
            AddTarget(id);
            return new(ContentPath(asset.Path), false, false, false, false, true, id);
        }
        if (Bool(asset.Metadata, "bShouldKeepCpuBuffers", false))
        {
            IncludeCpuTexture(id);
        }
        else if (!_package.Children.ContainsKey(id.ToString()))
        {
            _package.Add(id.ToString(), CatalogAsset("texture", asset));
        }
        var meta = asset.Metadata;
        return new(CopyImage(id), Text(meta, "format", "R8G8B8A8_SRGB").Contains("SRGB", StringComparison.OrdinalIgnoreCase),
            Bool(meta, "bShouldGenerateMips", true), Text(meta, "clamping", "Repeat") == "Repeat", Text(meta, "filtration") == "Nearest", FileId: id);
    }

    string CopyImage(Guid id)
    {
        if (_files.TryGetValue(id, out var file))
        {
            return file;
        }
        var asset = Resolve(id, "Texture");
        var extension = Path.GetExtension(asset.Path).ToLowerInvariant();
        ReadOnlyMemory<byte> bytes;
        int texture = Integer(asset.Metadata, "glbTextureIndex", -1);
        if (texture >= 0)
        {
            bytes = ReadEmbeddedImage(asset.Path, texture);
            extension = bytes.Span.StartsWith(new byte[] { 0x89, 0x50, 0x4e, 0x47 }) ? ".png" :
                bytes.Span.StartsWith(new byte[] { 0xff, 0xd8 }) ? ".jpg" : "";
        }
        else
        {
            bytes = File.ReadAllBytes(asset.Path);
        }
        if (extension is not (".jpg" or ".jpeg" or ".png" or ".webp"))
        {
            throw new InvalidDataException("Unsupported browser image format in " + Path.GetFileName(asset.Path));
        }
        file = id.ToString("N") + extension;
        File.WriteAllBytes(Path.Combine(output, file), bytes.Span);
        _files.Add(id, file);
        return file;
    }

    static ReadOnlyMemory<byte> ReadEmbeddedImage(string path, int texture)
    {
        using var document = WorldChunkGeometry.OpenGltf(path, out var buffers);
        var root = document.RootElement;
        var image = root.GetProperty("images")[root.GetProperty("textures")[texture].GetProperty("source").GetInt32()];
        var directory = Path.GetDirectoryName(path)!;
        if (image.TryGetProperty("uri", out var uri))
        {
            return WorldChunkGeometry.ReadGltfUri(directory, uri.GetString());
        }
        var view = root.GetProperty("bufferViews")[image.GetProperty("bufferView").GetInt32()];
        int buffer = view.GetProperty("buffer").GetInt32();
        var bytes = buffer < buffers.Count ? buffers[buffer] :
            WorldChunkGeometry.ReadGltfUri(directory, root.GetProperty("buffers")[buffer].GetProperty("uri").GetString());
        return bytes.Slice(view.TryGetProperty("byteOffset", out var offset) ? offset.GetInt32() : 0, view.GetProperty("byteLength").GetInt32());
    }

    internal static Map ReadShader(string path)
    {
        // yaml-cpp accepts indented blank lines at the beginning of GLSL
        // blocks. Keep line numbers intact for glslc diagnostics.
        var lines = File.ReadLines(path).Select(line => string.IsNullOrWhiteSpace(line) ? "" : line);
        using var reader = new StringReader(string.Join("\n", lines));
        return ReadMapping(path, reader);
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
