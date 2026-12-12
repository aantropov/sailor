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
internal sealed class WebGpuAssets(string output, string content, string engineContent, Stream geometry, Action<string> report, CancellationToken token)
{
    [StructLayout(LayoutKind.Sequential)]
    readonly record struct WebVertex(WorldChunkGeometry.Vertex Vertex, Vector3 Tangent, Vector3 Bitangent);
    readonly Dictionary<string, string> _programs = [];
    readonly Dictionary<string, Map> _shaders = [];
    readonly Dictionary<string, object> _jobs = [];
    sealed record Asset(string Path, Map Metadata);
    sealed record Draw(long VertexOffset, long IndexOffset, int Count, int Material, List<int> Objects);
    sealed record Exposure(float[] Metering, float[] Adaptation, float[] WhitePoint, float[] Compensation, string Tone);
    sealed record Texture(string File, bool Srgb, bool Mips, bool Repeat, bool Nearest);
    sealed record Bloom(float Intensity, float Scatter, float Threshold, float Knee, float DirtIntensity, Texture? Dirt);
    sealed record ScreenPass(string Program, string Target, string Format, float Scale,
        Dictionary<string, string> Inputs, Dictionary<string, float[]> Uniforms);
    readonly Dictionary<Guid, Asset> _assets = [];
    readonly Dictionary<string, List<Draw>> _models = [];
    readonly Dictionary<Guid, int> _materialIds = [];
    readonly Dictionary<Guid, string> _files = [];
    readonly List<object> _audio = [];
    Texture? _clouds;
    int _objectCount;
    Exposure? _exposure;
    Bloom? _bloom;
    readonly List<ScreenPass> _screenPasses = [];
    readonly Dictionary<string, Texture> _screenTextures = [];
    string? _sceneDepth;
    bool _directionalShadows;

    public static bool Export(string content, string engineContent, string scene, string output, string jobFile,
        Action<string> report, CancellationToken token)
    {
        try
        {
            using var geometry = File.Create(Path.Combine(output, "geometry.bin"));
            var exporter = new WebGpuAssets(output, content, engineContent, geometry, report, token);
            exporter.Index(content);
            if (!WorkspacePathPolicy.IsSamePath(content, engineContent) && Directory.Exists(engineContent))
            {
                exporter.Index(engineContent);
            }
            exporter.WriteWorld(Read(WorkspacePathPolicy.ResolveOwnedPath(content, scene, "Startup scene")));
            exporter.AddCompute("brdf", "ComputeBrdfLut");
            exporter.AddCompute("histogram", "ComputeHistogram");
            exporter.AddCompute("luminance", "ComputeAverageLuminance");
            exporter.AddProgram("tone", exporter.Find("Shaders/Tonemapping.shader"), exporter._exposure!.Tone);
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
                exporter.AddCompute("irradiance", "ComputeIrradianceMap");
                exporter.AddCompute("specular", "ComputeEnvMap_IBL");
                exporter.AddCompute("sheen", "ComputeSheenEnvMap");
            }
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
        var prefabs = Items(world, "prefabs");
        foreach (Map prefab in prefabs)
        {
            token.ThrowIfCancellationRequested();
            if (Bool(prefab, "linkedPrefabSnapshot") || Reference(prefab, "fileId") != null)
            {
                throw new InvalidDataException("Expand linked prefabs before exporting this scene to WebGPU.");
            }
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
        using (var writer = File.CreateText(Path.Combine(output, "scene.world")))
        {
            var scene = new Map { { "name", name }, { "prefabs", prefabs } };
            new YamlStream(new YamlDocument(scene)).Save(writer, false);
        }
        var draws = _models.Values.SelectMany(model => model).ToArray();
        var materials = _materialIds.OrderBy(pair => pair.Value).Select(pair => Material(pair.Key)).ToArray();
        var manifest = new
        {
            name, objects = _objectCount, draws, materials, audio = _audio,
            shadows = _directionalShadows, sky = _clouds, exposure = _exposure, bloom = _bloom,
            screenPasses = _screenPasses, screenTextures = _screenTextures, sceneDepth = _sceneDepth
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
        if (passes.Any(pass => Text(pass, "name") == "Sky"))
        {
            _clouds = ReadTexture(FindTexture("Textures/CloudsMap.png"));
        }
        if (passes.Any(pass => Text(pass, "name") == "RenderImGui"))
        {
            AddProgram("ui", Find("Shaders/ImGuiUI.shader"));
        }
        var eye = passes.FirstOrDefault(pass => Text(pass, "name") == "EyeAdaptation");
        var tone = passes.FirstOrDefault(pass => Text(pass, "tag") == "Tonemapping");
        static Map Option(Map? pass, string name, string section = "vec4") => pass is null ? new() :
            Items(pass, section).Cast<Map>().FirstOrDefault(map => Get(map, name) != null) ?? new();
        Texture? Sampler(string name)
        {
            var sampler = Items(graph, "samplers").Cast<Map>().FirstOrDefault(map => Text(map, "name") == name);
            return sampler == null ? null : ReadTexture(Reference(sampler, "fileId") ?? FindTexture(Text(sampler, "path")));
        }
        ReadScreenPasses(graph, passes, Sampler);
        if (passes.FirstOrDefault(pass => Text(pass, "name") == "Bloom") is { } bloom)
        {
            float Amount(string name) => Vector(Option(bloom, name), name, 0)[0];
            float intensity = Amount("bloomIntensity");
            if (intensity > 0)
            {
                var dirt = Amount("dirtIntensity") > 0 ? Sampler("g_lensDirtSampler") : null;
                _bloom = new(intensity, Amount("scatter"), Amount("threshold"), Amount("knee"), Amount("dirtIntensity"), dirt);
            }
        }
        var op = Text(Option(tone, "defines", "string"), "defines", "AGX");
        return new(Vector(Option(eye, "metering"), "metering", 1.5f, .45f, .98f, 0),
            Vector(Option(eye, "adaptation"), "adaptation", 0, 16, 3.6f, 1.2f),
            Vector(Option(tone, "data.whitePoint"), "data.whitePoint", 11.2f, 11.2f, 11.2f, 0),
            Vector(Option(tone, "data.exposureCompensation"), "data.exposureCompensation", .15f, 0, 0, 0),
            op is "ACES" or "UNCHARTED2" ? op : "AGX");
    }

    // Trace the camera's depth and occlusion inputs back through the full-screen
    // passes before the first geometry pass. A blur may write the same target twice.
    void ReadScreenPasses(Map graph, Map[] passes, Func<string, Texture?> sampler)
    {
        static Dictionary<string, string> Links(Map pass, string section) => Items(pass, section).Cast<Map>()
            .SelectMany(map => map.Children).ToDictionary(pair => pair.Key.ToString(), pair => pair.Value.ToString());
        var scene = Array.FindIndex(passes, pass => Text(pass, "name") == "RenderScene");
        if (scene < 0) return;
        var depth = Links(passes[scene], "renderTargets").GetValueOrDefault("sceneDepth");
        _sceneDepth = depth is "" or "~" or "null" ? null : depth;
        var needed = new HashSet<string> { "g_AO" };
        if (_sceneDepth != null) needed.Add(_sceneDepth);
        for (int i = scene - 1; i >= 0; i--)
        {
            var pass = passes[i];
            if (Text(pass, "name") != "PostProcess") continue;
            var inputs = Links(pass, "renderTargets");
            if (!inputs.Remove("color", out var target) || !needed.Remove(target)) continue;
            needed.UnionWith(inputs.Values);
            var info = Items(graph, "renderTargets").Cast<Map>().FirstOrDefault(map => Text(map, "name") == target)
                ?? throw new InvalidDataException($"Missing render target {target}.");
            var scale = (Text(info, "width"), Text(info, "height")) switch
            {
                ("RenderWidth", "RenderHeight") => 1f,
                ("RenderWidth/2", "RenderHeight/2") => .5f,
                _ => throw new InvalidDataException($"Unsupported dimensions for {target}.")
            };
            var format = Text(info, "format") switch
            {
                "R8_UNORM" => "r8unorm",
                "R16_SFLOAT" => "r16float",
                "R16G16_SFLOAT" => "rg16float",
                "R16G16B16A16_SFLOAT" => "rgba16float",
                _ => throw new InvalidDataException($"Unsupported render target format for {target}.")
            };
            var uniforms = new[] { "float", "vec4" }.SelectMany(section => Items(pass, section).Cast<Map>())
                .SelectMany(map => map.Children).ToDictionary(pair => pair.Key.ToString().Split('.').Last(),
                    pair => pair.Value is Sequence vector ? vector.Children.Select(Parse).ToArray() : [Parse(pair.Value)]);
            var options = Links(pass, "string");
            var defines = options.GetValueOrDefault("defines");
            var program = "screen" + i;
            AddProgram(program, Find(options["shader"]), defines is null or "~" or "null"
                ? [] : defines.Split(' ', StringSplitOptions.RemoveEmptyEntries));
            _screenPasses.Add(new(program, target, format, scale, inputs, uniforms));
        }
        _screenPasses.Reverse();
        if (needed.Contains("LinearDepth"))
        {
            AddProgram("linearize", Find("Shaders/LinearizeDepth.shader"));
        }
        foreach (var name in needed.Except(["LinearDepth", "DepthBuffer", "HalfDepth", "g_AO"]))
        {
            _screenTextures[name] = sampler(name) ?? throw new InvalidDataException($"Unresolved screen input {name}.");
        }
    }

    // Return true for components instantiated in WebAssembly. Browser-only data is cooked separately.
    bool PrepareComponent(string type, Map properties)
    {
        switch (type)
        {
            case "Sailor::EditorComponent":
                return false;
            case "Sailor::CameraComponent":
                if (Reference(properties, "renderTarget") != null)
                {
                    throw new InvalidDataException("WebGPU cameras currently render to the canvas only.");
                }
                _exposure ??= ReadExposure(properties);
                return true;
            case "Sailor::MeshRendererComponent":
                AddModel(properties);
                return false;
            case "Sailor::LightComponent":
                _directionalShadows |= Text(properties, "lightType", "Point") == "Directional" &&
                    Text(properties, "shadowType", "PCF") != "None";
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

    void AddModel(Map properties)
    {
        if (Reference(properties, "model") is not { } id)
        {
            return;
        }
        var asset = Resolve(id, "Model");
        int mesh = Integer(properties, "meshIndex", -1);
        var materials = Items(asset.Metadata, "materials").Select(item => item.ToString()).ToList();
        int slot = 0;
        foreach (var replacement in Items(properties, "overrideMaterials"))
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
        string key = $"{id}/{mesh}/" + string.Join("/", materials);
        if (!_models.TryGetValue(key, out var draws))
        {
            if (Path.GetExtension(asset.Path).ToLowerInvariant() is not (".gltf" or ".glb"))
            {
                throw new InvalidDataException($"WebGPU requires a glTF or GLB model. {Path.GetFileName(asset.Path)}");
            }
            var scale = Matrix4x4.CreateScale(Float(asset.Metadata, "unitScale", 1));
            var surfaces = WorldChunkGeometry.Read(asset.Path, scale, materials, mesh, Bool(asset.Metadata, "bFlipTexcoordY"), token);
            _models[key] = draws = [];
            foreach (var surface in surfaces)
            {
                long vertexOffset = geometry.Position;
                WriteVertices(surface);
                long indexOffset = geometry.Position;
                geometry.Write(MemoryMarshal.AsBytes(surface.Indices.AsSpan()));
                var material = Guid.Parse(surface.Material);
                _materialIds.TryAdd(material, _materialIds.Count);
                draws.Add(new(vertexOffset, indexOffset, surface.Indices.Length, _materialIds[material], []));
            }
        }
        foreach (var draw in draws)
        {
            draw.Objects.Add(_objectCount);
        }
    }

    object Material(Guid id)
    {
        token.ThrowIfCancellationRequested();
        var data = Read(Resolve(id, "Material").Path);
        var shader = Reference(data, "shaderUid") is { } uid ? Resolve(uid, "Shader").Path : Find("Shaders/Standard_glTF.shader");
        string[] defines = Items(data, "defines").Select(define => define.ToString()).Order(StringComparer.Ordinal).ToArray();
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
        foreach (var name in samplers.Children.Keys.Select(node => node.ToString()))
        {
            if (Reference(samplers, name) is { } texture)
            {
                textures[name.Split('.').Last()] = ReadTexture(texture);
            }
        }
        string queue = Text(data, "renderQueue", "Opaque");
        if (queue == "Transparent" && !_jobs.ContainsKey("linearize"))
        {
            AddProgram("linearize", Find("Shaders/LinearizeDepth.shader"));
        }
        string? shadow = null;
        string? depth = null;
        bool masked = queue == "Masked" || defines.Contains("ALPHA_CUTOUT");
        if ((_screenPasses.Count != 0 || _sceneDepth != null) && (queue is "Opaque" or "Masked") && Bool(data, "bEnableZWrite", true))
        {
            depth = masked ? "depthMasked" : "depth";
            if (!_jobs.ContainsKey(depth))
            {
                AddProgram(depth, Find("Shaders/DepthOnly.shader"), masked ? ["MASKED"] : []);
            }
        }
        if (_directionalShadows && queue is "Opaque" or "Masked")
        {
            var supported = Items(_shaders[shader], "defines").Select(node => node.ToString()).ToArray();
            string? variant = supported.Contains("PACKED_SHADOW_CASTER") ? "PACKED_SHADOW_CASTER" :
                supported.Contains("SHADOW_CASTER") ? "SHADOW_CASTER" : null;
            shadow = (variant == null ? "shadow" : program + "Shadow") + (masked ? "Masked" : "");
            if (!_jobs.ContainsKey(shadow))
            {
                if (variant == null)
                {
                    AddProgram(shadow, Find("Shaders/ShadowCaster.shader"), masked ? ["MASKED"] : []);
                }
                else
                {
                    var options = defines.Append(variant).ToList();
                    if (masked && supported.Contains("ALPHA_CUTOUT")) options.Add("ALPHA_CUTOUT");
                    AddProgram(shadow, shader, options.Distinct().ToArray());
                }
            }
        }
        return new
        {
            program, shadow, depth, uniforms, textures, queue, cull = Text(data, "cullMode", "Back"),
            blend = Text(data, "blendMode", "None"), depthWrite = Bool(data, "bEnableZWrite", queue != "Transparent"),
            depthTest = Bool(data, "bEnableDepthTest", true)
        };
    }

    static float Parse(YamlNode node) => float.Parse(node.ToString(), CultureInfo.InvariantCulture);

    string Find(string relative)
    {
        foreach (var root in new[] { content, engineContent })
        {
            var path = WorkspacePathPolicy.ResolveOwnedPath(root, relative, "Shader dependency");
            if (File.Exists(path)) return path;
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

    void WriteVertices(WorldChunkGeometry.Surface surface)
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
            if (Math.Abs(determinant) < 1e-10f) continue;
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
            if (n.LengthSquared() < 1e-10f) n = Vector3.UnitY;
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
        geometry.Write(MemoryMarshal.AsBytes(packed.AsSpan()));
    }

    Guid FindTexture(string path) => Reference(Read(Find(path + ".asset")), "fileId") ??
        throw new InvalidDataException("Missing texture fileId for " + path);

    Texture ReadTexture(Guid id)
    {
        var meta = Resolve(id, "Texture").Metadata;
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
        if (text is null or "" or "NullFileId" or "null" or "~") return null;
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
