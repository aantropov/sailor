#nullable enable

using System.Globalization;
using System.Numerics;
using System.Runtime.InteropServices;
using System.Text.Json;
using YamlDotNet.RepresentationModel;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;
using Sequence = YamlDotNet.RepresentationModel.YamlSequenceNode;

namespace SailorEditor.Workspace;

// The .world keeps the engine's prefab, instance ID and component semantics.
// Draws and audio reference its object order, so repeated models share GPU storage.
internal sealed partial class WebGpuAssets(string output, string content, string engineContent, Stream geometry,
    Stream assets, Action<string> report, CancellationToken token)
{
    [StructLayout(LayoutKind.Sequential)]
    readonly record struct WebVertex(WorldChunkGeometry.Vertex Vertex, Vector3 Tangent, Vector3 Bitangent);
    readonly Dictionary<string, string> _programs = [];
    readonly Dictionary<string, Map> _shaders = [];
    readonly Dictionary<string, object> _jobs = [];
    sealed record Asset(string Path, Map Metadata);
    sealed record Mesh(string? File, long Bytes, int Lods, float Reduction);
    sealed record Draw(int Source, long VertexOffset, long SkinOffset, long IndexOffset, int Count, int Material,
        float[] Bounds, List<int> Objects);
    sealed record Exposure(float[] Metering, float[] Adaptation, string Tone,
        Dictionary<string, string> Inputs, Dictionary<string, float[]> Uniforms);
    sealed record Texture(string File, bool Srgb, bool Mips, bool Repeat, bool Nearest, int Target = -1);
    sealed record CameraTarget(string Name, int Width, int Height, string Format);
    readonly Dictionary<Guid, int> _targetIds = [];
    readonly List<CameraTarget> _targets = [];
    sealed record Bloom(float Intensity, float Scatter, float Threshold, float Knee, float DirtIntensity, Texture? Dirt);
    sealed record Fog(float[] Density, float[] Scattering, float[] SceneSun);
    sealed record ScreenPass(string Program, string Target, string Format, float Scale,
        Dictionary<string, string> Inputs, Dictionary<string, float[]> Uniforms);
    readonly Dictionary<Guid, Asset> _assets = [];
    readonly Dictionary<string, int> _models = [];
    readonly List<List<Draw>> _draws = [];
    readonly List<Mesh> _meshes = [];
    readonly Dictionary<(Guid Id, bool Skinned, int Landscape), int> _materialIds = [];
    readonly Map _package = new();
    readonly Dictionary<Guid, string> _files = [];
    readonly List<object> _audio = [];
    Texture? _clouds;
    Texture? _dither;
    int _objectCount;
    Exposure? _exposure;
    Bloom? _bloom;
    Fog? _fog;
    readonly List<ScreenPass> _screenPasses = [];
    readonly List<string> _queues = [];
    bool _sortTransparent;
    readonly List<ScreenPass> _geometryPasses = [];
    readonly List<ScreenPass> _postPasses = [];
    ScreenPass? _motion;
    string? _surface, _fallback;
    readonly Dictionary<string, Texture> _screenTextures = [];
    string? _sceneDepth;
    bool _hasPanoramas;
    bool _shadows;
    string _quality = "High";
    Map _profile = new();

    public static bool Export(string content, string engineContent, string scene, string output, string jobFile,
        Action<string> report, CancellationToken token, string? workspace = null)
    {
        try
        {
            using var geometry = File.Create(Path.Combine(output, "geometry.bin"));
            using var assets = File.Create(Path.Combine(output, "assets.bin"));
            var exporter = new WebGpuAssets(output, content, engineContent, geometry, assets, report, token);
            if (workspace != null)
            {
                var path = WorkspacePathPolicy.ResolveOwnedPath(workspace, "ProjectSettings.yaml", "Graphics profile");
                if (File.Exists(path))
                {
                    var graphics = Mapping(Read(path), "graphics");
                    exporter._quality = Text(graphics, "defaultQuality", "High");
                    exporter._profile = Mapping(Mapping(graphics, "presets"), exporter._quality);
                    exporter.ReadTextureBudget();
                }
            }
            exporter.Index(content);
            if (!WorkspacePathPolicy.IsSamePath(content, engineContent) && Directory.Exists(engineContent))
            {
                exporter.Index(engineContent);
            }
            exporter.WriteWorld(Read(WorkspacePathPolicy.ResolveOwnedPath(content, scene, "Startup scene")));
            exporter.AddCompute("brdf", "ComputeBrdfLut");
            exporter.AddCompute("histogram", "ComputeHistogram");
            exporter.AddCompute("luminance", "ComputeAverageLuminance");
            exporter.AddProgram("blit", exporter.Find("Shaders/Blit.shader"));
            if (exporter._bloom != null)
            {
                exporter.AddCompute("downscale", "ComputeBloomDownscale");
                exporter.AddCompute("upscale", "ComputeBloomUpscale");
            }
            if (exporter._clouds != null)
            {
                var sky = exporter.Find("Shaders/Sky.shader");
                foreach (var pass in new[] { "FILL", "CLOUDS", "SUN", "COMPOSE" })
                {
                    exporter.AddProgram("sky" + pass, sky, pass);
                }
                if (exporter._dither != null)
                {
                    exporter.AddProgram("skyDither", sky, "CLOUDS", "DITHER");
                }
                exporter.AddCompute("irradiance", "ComputeIrradianceMap");
            }
            exporter.AddCompute("specular", "ComputeEnvMap_IBL");
            exporter.AddCompute("sheen", "ComputeSheenEnvMap");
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
                    if (PrepareComponent(type, properties))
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
        if (_exposure == null)
        {
            throw new InvalidDataException("The startup scene needs a game camera.");
        }
        WriteStreams();
        IncludeRuntimeModels();
        var materials = _materialIds.OrderBy(pair => pair.Value)
            .Select(pair => Material(pair.Key.Id, pair.Key.Skinned, pair.Key.Landscape)).ToArray();
        var files = new Sequence();
        var options = new EnumerationOptions { RecurseSubdirectories = true, AttributesToSkip = FileAttributes.ReparsePoint };
        foreach (var path in Directory.EnumerateFiles(content, "*", options).Order(StringComparer.Ordinal))
        {
            var relative = Path.GetRelativePath(content, path).Replace('\\', '/');
            if (!relative.StartsWith("StreamingAssets/", StringComparison.Ordinal) &&
                (!relative.EndsWith(".bin", StringComparison.OrdinalIgnoreCase) || File.Exists(Path.ChangeExtension(path, ".gltf"))))
            {
                continue;
            }
            token.ThrowIfCancellationRequested();
            using var input = File.OpenRead(path);
            files.Add(new Map { { "path", relative }, { "offset", Number(assets.Position) }, { "size", Number(input.Length) } });
            input.CopyTo(assets);
        }
        using (var writer = File.CreateText(Path.Combine(output, "scene.world")))
        {
            var scene = new Map { { "name", name }, { "prefabs", prefabs }, { "assets", _package }, { "streams", _streams }, { "landscapes", _landscapes },
                { "meshes", Number(_meshes.Count) }, { "quality", _quality }, { "graphics", _profile }, { "files", files } };
            new YamlStream(new YamlDocument(scene)).Save(writer, false);
        }
        var draws = _draws.SelectMany(model => model).ToArray();
        var manifest = new
        {
            name, objects = _objectCount, draws, meshes = _meshes, materials, audio = _audio, assetBytes = assets.Length,
            streams = _streamFiles, images = _images, terrainMaterials = _terrainMaterials, renderTargets = _targets, queues = _queues,
            hasPanoramas = _hasPanoramas, shadows = _shadows, sky = _clouds, exposure = _exposure, bloom = _bloom, fog = _fog,
            sortTransparent = _sortTransparent, dither = _dither, cacheSkyEnvironmentMaps = Bool(_profile, "cacheSkyEnvironmentMaps"),
            textureBudgetMiB = _textureBudget, textureHysteresisMiB = _textureHysteresis,
            screenPasses = _screenPasses, postPasses = _postPasses, screenTextures = _screenTextures, sceneDepth = _sceneDepth,
            geometryPasses = _geometryPasses, surface = _surface, fallback = _fallback, motion = _motion
        };
        File.WriteAllText(Path.Combine(output, "game.json"), JsonSerializer.Serialize(manifest, JsonSerializerOptions.Web));
        report($"WebGPU prepared {_objectCount} objects, {draws.Length} draw groups, {materials.Length} materials and {_audio.Count} sound sources.");
    }

    Exposure ReadExposure(Map camera)
    {
        var renderer = Reference(camera, "rendererConfig") is { } id
            ? Resolve(id, "FrameGraph").Path : Find("DefaultRenderer.renderer");
        var graph = Read(renderer);
        var passes = Items(graph, "frame").Cast<Map>().ToArray();
        _shadows |= passes.Any(pass => Text(pass, "name") == "ShadowPrepass");
        if (passes.Any(pass => Text(pass, "name") == "LightCulling"))
        {
            AddCompute("lightCulling", "ComputeLightCulling");
        }
        if (passes.Any(pass => Text(pass, "name") == "Sky"))
        {
            _clouds = ReadTexture(FindTexture("Textures/CloudsMap.png"));
            if (Bool(_profile, "cloudsDithering"))
            {
                _dither = ReadTexture(FindTexture("Textures/DitherPattern.png")) with { Srgb = false, Mips = false };
            }
        }
        if (passes.Any(pass => Text(pass, "name") == "RenderImGui"))
        {
            AddProgram("ui", Find("Shaders/ImGuiUI.shader"));
        }
        var eye = passes.FirstOrDefault(pass => Text(pass, "name") == "EyeAdaptation");
        static float[] Option(Map? pass, string name, params float[] fallback) =>
            pass != null && Items(pass, "vec4").Cast<Map>().FirstOrDefault(map => Get(map, name) != null) is { } map
                ? Vector(map, name, fallback) : fallback;
        Texture? Sampler(string name)
        {
            var sampler = Items(graph, "samplers").Cast<Map>().FirstOrDefault(map => Text(map, "name") == name);
            return sampler == null ? null : ReadTexture(Reference(sampler, "fileId") ?? FindTexture(Text(sampler, "path")));
        }
        if (passes.FirstOrDefault(pass => Text(pass, "name") == "AtmosphericFog") is { } fog)
        {
            var density = Option(fog, "fog", 0, 0, 0, 0);
            var scattering = Option(fog, "scattering", .9f, .3f, .95f, .35f);
            if (density[0] > 0 && scattering[2] > 0)
            {
                _fog = new(density, scattering, Option(fog, "sceneSunScattering", 0, 0, 0));
                AddProgram("fog", Find("Shaders/AtmosphericFog.shader"));
            }
        }
        if (passes.FirstOrDefault(pass => Text(pass, "name") == "Bloom") is { } bloom)
        {
            float Amount(string name) => Option(bloom, name, 0)[0];
            float intensity = Amount("bloomIntensity");
            if (intensity > 0)
            {
                var dirt = Amount("dirtIntensity") > 0 ? Sampler("g_lensDirtSampler") : null;
                _bloom = new(intensity, Amount("scatter"), Amount("threshold"), Amount("knee"), Amount("dirtIntensity"), dirt);
            }
        }
        // Tags are project-defined. Identify the final color pass by its shader.
        var toneIndex = Array.FindLastIndex(passes, pass => Text(pass, "name") == "PostProcess" &&
            (Text(pass, "tag") == "Tonemapping" ||
                Path.GetFileName(Links(pass, "string").GetValueOrDefault("shader")) == "Tonemapping.shader"));
        var tone = toneIndex >= 0 ? passes[toneIndex] : new Map();
        var options = Links(tone, "string");
        var defines = Defines(options);
        if (defines.Length == 0)
        {
            defines = ["AGX"];
        }
        AddProgram("tone", Find(options.GetValueOrDefault("shader", "Shaders/Tonemapping.shader")), defines);
        var uniforms = Uniforms(tone);
        uniforms.TryAdd("whitePoint", [11.2f, 11.2f, 11.2f, 0]);
        uniforms.TryAdd("exposureCompensation", [.15f, 0, 0, 0]);
        var inputs = Inputs(tone);
        inputs.Remove("color");
        inputs.TryAdd("colorSampler", "Main");
        inputs.TryAdd("averageLuminanceSampler", "AverageLuminance");

        int scene = Array.FindIndex(passes, pass => Text(pass, "name") == "RenderScene");
        foreach (var pass in passes.Where(pass => Text(pass, "name") == "RenderScene"))
        {
            var controls = Links(pass, "string");
            var queue = controls.GetValueOrDefault("Tag");
            _sortTransparent |= queue == "Transparent" && controls.GetValueOrDefault("Sorting") == "BackToFront";
            if (queue == "OpaqueAndMasked")
            {
                _queues.AddRange(["Opaque", "Masked"]);
            }
            else if (!string.IsNullOrEmpty(queue))
            {
                _queues.Add(queue);
            }
        }
        var needed = new HashSet<string>();
        if (scene >= 0)
        {
            var targets = Links(passes[scene], "renderTargets");
            var depth = targets.GetValueOrDefault("sceneDepth");
            _surface = targets.GetValueOrDefault("reflectionSurface");
            _fallback = targets.GetValueOrDefault("reflectionFallback");
            int transparent = Array.FindIndex(passes, scene, pass => Text(pass, "name") == "RenderScene" &&
                Links(pass, "string").GetValueOrDefault("Tag") == "Transparent");
            if (transparent > scene)
            {
                var between = new HashSet<string> { "Main" };
                TracePasses(graph, passes.AsSpan(scene + 1, transparent - scene - 1), between, _geometryPasses);
                between.ExceptWith(["Main", "Secondary", "DepthBuffer", "MotionVectors", _surface ?? "", _fallback ?? ""]);
                needed.UnionWith(between);
            }
            _sceneDepth = depth is "" or "~" or "null" ? null : depth;
            if (_sceneDepth != null)
            {
                needed.Add(_sceneDepth);
            }
            needed.Add("g_AO");
            TracePasses(graph, passes.AsSpan(0, scene), needed, _screenPasses);
            needed.ExceptWith(["DepthBuffer", "HalfDepth", "g_AO"]);
        }
        if (passes.FirstOrDefault(pass => Text(pass, "name") == "MotionBlur") is { } motion)
        {
            var settings = Links(motion, "string");
            var uniform = Uniforms(motion);
            if (!uniform.TryGetValue("intensity", out var intensity) || intensity[0] > 0)
            {
                AddProgram("motion", Find(settings.GetValueOrDefault("shader", "Shaders/MotionBlur.shader")), Defines(settings));
                _motion = new("motion", "Motion blur", "rgba16float", 1, new()
                {
                    ["depthSampler"] = "DepthBuffer", ["motionSampler"] = "MotionVectors", ["colorSampler"] = "Main"
                }, uniform);
            }
        }
        int start = Array.FindLastIndex(passes, pass => Text(pass, "name") == "RenderScene") + 1;
        var post = inputs.Values.ToHashSet();
        if (toneIndex > start)
        {
            TracePasses(graph, passes.AsSpan(start, toneIndex - start), post, _postPasses);
        }
        post.ExceptWith(["Main", "AverageLuminance"]);
        needed.UnionWith(post);
        if (needed.Remove("LinearDepth") || _jobs.ContainsKey("lightCulling"))
        {
            AddProgram("linearize", Find("Shaders/LinearizeDepth.shader"));
        }
        foreach (var name in needed)
        {
            _screenTextures[name] = Sampler(name) ?? throw new InvalidDataException($"Unresolved screen input {name}.");
        }
        return new(Option(eye, "metering", 1.5f, .45f, .98f, 0), Option(eye, "adaptation", 0, 16, 3.6f, 1.2f),
            string.Join(" ", defines), inputs, uniforms);
    }

    static Dictionary<string, string> Links(Map pass, string section) => Items(pass, section).Cast<Map>()
        .SelectMany(map => map.Children).ToDictionary(pair => pair.Key.ToString(), pair => pair.Value.ToString());

    static Dictionary<string, string> Inputs(Map pass)
    {
        var inputs = Links(pass, "renderTargets");
        inputs.Remove("depthStencil");
        return inputs;
    }

    static string[] Defines(Dictionary<string, string> options) => options.GetValueOrDefault("defines") is { } value
        && value is not ("~" or "null") ? value.Split(' ', StringSplitOptions.RemoveEmptyEntries) : [];

    static Dictionary<string, float[]> Uniforms(Map pass) => new[] { "float", "vec4" }
        .SelectMany(section => Items(pass, section).Cast<Map>()).SelectMany(map => map.Children)
        .ToDictionary(pair => pair.Key.ToString().Split('.').Last(),
            pair => pair.Value is Sequence vector ? vector.Children.Select(Parse).ToArray() : [Parse(pair.Value)]);

    // Walk backwards so each input resolves to the most recent write, even when a blur reuses a target.
    void TracePasses(Map graph, ReadOnlySpan<Map> passes, HashSet<string> needed, List<ScreenPass> chain)
    {
        for (int i = passes.Length - 1; i >= 0; i--)
        {
            var pass = passes[i];
            if (Text(pass, "name") != "PostProcess")
            {
                continue;
            }
            var inputs = Inputs(pass);
            if (!inputs.Remove("color", out var target) || !needed.Remove(target))
            {
                continue;
            }
            needed.UnionWith(inputs.Values);
            var info = Items(graph, "renderTargets").Cast<Map>().FirstOrDefault(map => Text(map, "name") == target)
                ?? throw new InvalidDataException($"Missing render target {target}.");
            var scale = (Text(info, "width"), Text(info, "height")) switch
            {
                ("RenderWidth", "RenderHeight") => 1f,
                ("RenderWidth/2", "RenderHeight/2") => .5f,
                ("RenderWidth/4", "RenderHeight/4") => .25f,
                ("RenderWidth/8", "RenderHeight/8") => .125f,
                _ => throw new InvalidDataException($"Unsupported dimensions for {target}.")
            };
            var format = Text(info, "format") switch
            {
                "R8_UNORM" => "r8unorm",
                "R16_SFLOAT" => "r16float",
                "R16G16_SFLOAT" => "rg16float",
                "R8G8B8A8_UNORM" => "rgba8unorm",
                "R16G16B16A16_SFLOAT" => "rgba16float",
                _ => throw new InvalidDataException($"Unsupported render target format for {target}.")
            };
            var options = Links(pass, "string");
            var program = "screen" + _jobs.Count;
            AddProgram(program, Find(options["shader"]), Defines(options));
            chain.Add(new(program, target, format, scale, inputs, Uniforms(pass)));
        }
        chain.Reverse();
    }

    // Return true for components instantiated in WebAssembly. Browser-only data is cooked separately.
    bool PrepareComponent(string type, Map properties)
    {
        switch (type)
        {
            case "Sailor::EditorComponent":
                return false;
            case "Sailor::CameraComponent":
                if (Reference(properties, "renderTarget") is { } target)
                {
                    AddTarget(target);
                    NormalizeReference(properties, "renderTarget");
                }
                else
                {
                    _exposure ??= ReadExposure(properties);
                }
                return true;
            case "Sailor::ReflectionProbeComponent":
                if (Reference(properties, "reflectionMap") is { } panorama)
                {
                    if (!_package.Children.ContainsKey(panorama.ToString()))
                    {
                        _hasPanoramas = true;
                        using var source = File.OpenRead(Resolve(panorama, "Texture").Path);
                        _package.Add(panorama.ToString(), new Map { { "type", "panorama" },
                            { "offset", Number(assets.Position) }, { "size", Number(source.Length) } });
                        source.CopyTo(assets);
                    }
                    NormalizeReference(properties, "reflectionMap");
                }
                return true;
            case "Sailor::LandscapeComponent":
                AddLandscape(properties);
                return true;
            case "Sailor::WorldStreamingComponent":
                _streamRequests.Add((_objectCount, Text(properties, "manifestPath")));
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
                if (Reference(properties, "clip") is { } clip && Bool(properties, "autoPlay"))
                {
                    _audio.Add(new
                    {
                        node = _objectCount, file = CopyMedia(clip, true), loop = Bool(properties, "loop"),
                        spatial = Bool(properties, "spatial"), volume = Float(properties, "volume", 1),
                        pitch = Float(properties, "pitch", 1), minDistance = Float(properties, "minDistance", 1),
                        maxDistance = Float(properties, "maxDistance", 100)
                    });
                }
                return false;
            case "Sailor::AudioListenerComponent":
                return false;
            default:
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
        var materials = Items(asset.Metadata, "materials").Select(item => item.ToString()).ToList();
        int slot = 0;
        var overrides = Items(properties, "overrideMaterials");
        foreach (var replacement in overrides)
        {
            if (slot >= materials.Count)
            {
                materials.Add("");
            }
            if (AssetId(replacement, "overrideMaterials") is { } material)
            {
                materials[slot] = material.ToString();
            }
            slot++;
        }
        var replacements = overrides.Select(item => AssetId(item, "overrideMaterials")?.ToString() ?? "NullFileId").ToArray();
        string key = $"{id}/{mesh}/" + string.Join("/", replacements);
        if (!_models.TryGetValue(key, out int source))
        {
            if (Path.GetExtension(asset.Path).ToLowerInvariant() is not (".gltf" or ".glb"))
            {
                throw new InvalidDataException($"WebGPU requires a glTF or GLB model. {Path.GetFileName(asset.Path)}");
            }
            var scale = Matrix4x4.CreateScale(Float(asset.Metadata, "unitScale", 1));
            var surfaces = WorldChunkGeometry.Read(asset.Path, scale, materials, mesh, Bool(asset.Metadata, "bFlipTexcoordY"), token,
                gltf => AddModelAsset(id, asset, gltf));
            source = _meshes.Count;
            _models.Add(key, source);
            var variant = new Map
            {
                { "source", Number(source) }, { "mesh", Number(mesh) },
                { "overrides", new Sequence(replacements.Select(value => (YamlNode)new YamlScalarNode(value))) }
            };
            Items(Mapping(_package, id.ToString()), "variants").Add(variant);
            var lower = new Vector3(float.MaxValue);
            var upper = new Vector3(float.MinValue);
            var draws = new List<Draw>();
            _draws.Add(draws);
            string? file = lazy ? MeshName(key) : null;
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
                lower = Vector3.Min(lower, min);
                upper = Vector3.Max(upper, max);
                long vertexOffset = target.Position;
                WriteVertices(surface, target);
                long skinOffset = target.Position;
                if (surface.Skin != null)
                {
                    target.Write(MemoryMarshal.AsBytes(surface.Skin.AsSpan()));
                }
                long indexOffset = target.Position;
                target.Write(MemoryMarshal.AsBytes(surface.Indices.AsSpan()));
                var material = (Guid.Parse(surface.Material), surface.Skin != null, -1);
                _materialIds.TryAdd(material, _materialIds.Count);
                var center = (min + max) * .5f;
                draws.Add(new(source, vertexOffset, skinOffset, indexOffset, surface.Indices.Length, _materialIds[material],
                    [center.X, center.Y, center.Z, Vector3.Distance(min, center)], []));
            }
            int lods = Bool(asset.Metadata, "bGenerateLods", true)
                ? Math.Clamp(Integer(asset.Metadata, "numGeneratedLods", 2), 0, 8) : 0;
            variant.Add("min", new Sequence(Number(lower.X), Number(lower.Y), Number(lower.Z)));
            variant.Add("max", new Sequence(Number(upper.X), Number(upper.Y), Number(upper.Z)));
            variant.Add("lods", Number(lods));
            _meshes.Add(new(file, target.Position - start, lods,
                Math.Clamp(Float(asset.Metadata, "lodReductionFactor", .5f), .05f, .95f)));
        }
        if (!lazy)
        {
            foreach (var draw in _draws[source])
            {
                draw.Objects.Add(_objectCount);
            }
        }
        return source;
    }

    object Material(Guid id, bool skinned, int landscape)
    {
        token.ThrowIfCancellationRequested();
        var data = id == Guid.Empty ? new Map() : Read(Resolve(id, "Material").Path);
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
        if (_motion != null && supported.Contains("MOTIONS"))
        {
            keywords.Add("MOTIONS");
        }
        if (_surface != null && queue != "Transparent" && supported.Contains("SSLR_SURFACE"))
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
        var uniforms = new Dictionary<string, float[]>();
        foreach (var section in new[] { "defaultUniformsFloat", "defaultUniformsVec4", "uniformsFloat", "uniformsVec4" })
        {
            var source = section.StartsWith("default", StringComparison.Ordinal) ? _shaders[shader] : data;
            foreach (var (property, value) in Mapping(source, section))
            {
                var values = value is Sequence vector ? vector.Children.Select(Parse).ToArray() : [Parse(value)];
                uniforms[property.ToString().Split('.').Last()] = values;
            }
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
                if (image.Target < 0)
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
        bool masked = queue == "Masked" || defines.Contains("ALPHA_CUTOUT");
        string[] depthDefines = masked ? [..skin, "MASKED"] : skin;
        string depthSuffix = (skinned ? "Skin" : "") + (masked ? "Masked" : "");
        bool contact = Float(Mapping(_profile, "contactShadows"), "strength", 0) > 0;
        if (contact && !_jobs.ContainsKey("linearize"))
        {
            AddProgram("linearize", Find("Shaders/LinearizeDepth.shader"));
        }
        bool depthWrite = Bool(data, "bEnableZWrite", queue != "Transparent");
        bool depthTest = Bool(data, "bEnableDepthTest", true);
        bool depth = (queue is "Opaque" or "Masked") && depthTest && depthWrite &&
            (contact || _jobs.ContainsKey("lightCulling") || _screenPasses.Count != 0 || _sceneDepth != null);
        if (_shadows && queue is "Opaque" or "Masked")
        {
            string? variant = supported.Contains("PACKED_SHADOW_CASTER") ? "PACKED_SHADOW_CASTER" :
                supported.Contains("SHADOW_CASTER") ? "SHADOW_CASTER" : null;
            shadow = (variant == null ? "shadow" : program + "Shadow") + depthSuffix;
            if (!_jobs.ContainsKey(shadow))
            {
                if (variant == null)
                {
                    AddProgram(shadow, Find("Shaders/ShadowCaster.shader"), depthDefines);
                }
                else
                {
                    var options = defines.Where(d => d is not ("MOTIONS" or "SSLR_SURFACE")).Append(variant).ToList();
                    if (masked && supported.Contains("ALPHA_CUTOUT"))
                    {
                        options.Add("ALPHA_CUTOUT");
                    }
                    AddProgram(shadow, shader, options.Distinct().ToArray());
                }
            }
        }
        return new
        {
            program, shadow, depth, skinned, uniforms, textures, queue, cull = Text(data, "cullMode", "Back"),
            motion = defines.Contains("MOTIONS"), surface = defines.Contains("SSLR_SURFACE"),
            blend = Text(data, "blendMode", "None"), depthWrite, depthTest
        };
    }

    static float Parse(YamlNode node) => float.Parse(node.ToString(), CultureInfo.InvariantCulture);

    string Find(string relative)
    {
        foreach (var root in new[] { content, engineContent })
        {
            var path = WorkspacePathPolicy.ResolveOwnedPath(root, relative, "Shader dependency");
            if (File.Exists(path))
            {
                return path;
            }
        }
        throw new InvalidDataException("Missing shader dependency " + relative);
    }

    void AddCompute(string id, string shader) => AddShader(id, Find("Shaders/" + shader + ".shader"), true, []);

    void AddProgram(string id, string path, params string[] defines) => AddShader(id, path, false, defines);

    void AddShader(string id, string path, bool compute, string[] defines)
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
        _jobs.Add(id, new { name, stages });
    }

    static void WriteVertices(WorldChunkGeometry.Surface surface, Stream target)
    {
        // The desktop forward vertex layout requires a tangent frame. Derive it from
        // the same indexed UVs and normals used by the glTF reader.
        var vertices = surface.Vertices;
        var tangent = new Vector3[vertices.Length];
        var bitangent = new Vector3[vertices.Length];
        var indices = surface.Indices;
        for (int i = 0; i < indices.Length; i += 3)
        {
            var a = vertices[indices[i]];
            var b = vertices[indices[i + 1]];
            var c = vertices[indices[i + 2]];
            var u = b.Uv - a.Uv;
            var v = c.Uv - a.Uv;
            var determinant = u.X * v.Y - u.Y * v.X;
            if (Math.Abs(determinant) < 1e-10f)
            {
                continue;
            }
            var t = ((b.Position - a.Position) * v.Y - (c.Position - a.Position) * u.Y) / determinant;
            var b2 = ((c.Position - a.Position) * u.X - (b.Position - a.Position) * v.X) / determinant;
            for (int j = i; j < i + 3; ++j)
            {
                tangent[indices[j]] += t;
                bitangent[indices[j]] += b2;
            }
        }
        var packed = new WebVertex[vertices.Length];
        for (int i = 0; i < vertices.Length; i++)
        {
            var n = vertices[i].Normal;
            if (n.LengthSquared() < 1e-10f)
            {
                n = Vector3.UnitY;
            }
            var t = tangent[i] - n * Vector3.Dot(tangent[i], n);
            if (t.LengthSquared() < 1e-10f)
            {
                t = Vector3.Cross(n, Math.Abs(n.Y) > .99f ? Vector3.UnitX : Vector3.UnitY);
            }
            t = Vector3.Normalize(t);
            var perpendicular = Vector3.Cross(n, t);
            packed[i] = new(vertices[i] with { Normal = n }, t,
                Vector3.Dot(perpendicular, bitangent[i]) < 0 ? -perpendicular : perpendicular);
        }
        target.Write(MemoryMarshal.AsBytes(packed.AsSpan()));
    }

    Guid FindTexture(string path) => Reference(Read(Find(path + ".asset")), "fileId") ??
        throw new InvalidDataException("Missing texture fileId for " + path);

    int AddTarget(Guid id)
    {
        if (_targetIds.TryGetValue(id, out int index))
        {
            return index;
        }
        var asset = Resolve(id, "Texture");
        if (!asset.Path.EndsWith(".rendertexture", StringComparison.OrdinalIgnoreCase))
        {
            throw new InvalidDataException($"Camera output {id} must be a render texture.");
        }
        var descriptor = Read(asset.Path);
        string format = Text(descriptor, "format", "R8G8B8A8_UNORM") switch
        {
            "R8G8B8A8_UNORM" => "rgba8unorm",
            "R8G8B8A8_SRGB" => "rgba8unorm-srgb",
            "R16G16B16A16_SFLOAT" => "rgba16float",
            _ => throw new InvalidDataException($"Unsupported render texture format in {asset.Path}.")
        };
        index = _targets.Count;
        _targetIds.Add(id, index);
        _targets.Add(new(Path.GetFileName(asset.Path), Integer(descriptor, "width", 512),
            Integer(descriptor, "height", 512), format));
        _package.Add(id.ToString(), new Map { { "type", "target" }, { "index", Number(index) }, { "descriptor", descriptor } });
        return index;
    }

    Texture ReadTexture(Guid id)
    {
        var asset = Resolve(id, "Texture");
        if (asset.Path.EndsWith(".rendertexture", StringComparison.OrdinalIgnoreCase))
        {
            int index = AddTarget(id);
            return new(_targets[index].Name, _targets[index].Format.EndsWith("-srgb"), false, false, false, index);
        }
        var meta = asset.Metadata;
        return new(CopyMedia(id, false), Text(meta, "format", "R8G8B8A8_SRGB").Contains("SRGB", StringComparison.OrdinalIgnoreCase),
            Bool(meta, "bShouldGenerateMips", true), Text(meta, "clamping", "Repeat") == "Repeat", Text(meta, "filtration") == "Nearest");
    }

    string CopyMedia(Guid id, bool audio)
    {
        if (_files.TryGetValue(id, out var file))
        {
            return file;
        }
        var asset = Resolve(id, audio ? "Audio" : "Texture");
        var extension = Path.GetExtension(asset.Path).ToLowerInvariant();
        ReadOnlyMemory<byte> bytes;
        int texture = Integer(asset.Metadata, "glbTextureIndex", -1);
        if (!audio && texture >= 0)
        {
            bytes = ReadEmbeddedImage(asset.Path, texture);
            extension = bytes.Span.StartsWith(new byte[] { 0x89, 0x50, 0x4e, 0x47 }) ? ".png" :
                bytes.Span.StartsWith(new byte[] { 0xff, 0xd8 }) ? ".jpg" : "";
        }
        else
        {
            bytes = File.ReadAllBytes(asset.Path);
        }
        if (audio ? extension is not (".mp3" or ".ogg" or ".wav" or ".m4a") :
            extension is not (".jpg" or ".jpeg" or ".png" or ".webp"))
        {
            throw new InvalidDataException("Unsupported browser media format in " + Path.GetFileName(asset.Path));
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
