#nullable enable

using System.Globalization;
using YamlDotNet.RepresentationModel;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;
using Sequence = YamlDotNet.RepresentationModel.YamlSequenceNode;

namespace SailorEditor.Workspace;

internal sealed partial class GameAssets
{
    readonly Dictionary<string, string> _programs = [];
    readonly Dictionary<string, Map> _shaders = [];
    readonly HashSet<string> _generatedDepth = [];
    readonly Dictionary<string, object> _jobs = [];
    readonly HashSet<(string Shader, string Defines, string Inputs)> _screenPrograms = [];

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
        int source = AddModel(CollectModel(new Map { { "model", FileIdAt(options["particleModel"]).ToString() } }));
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

    object Material(Guid id, bool skinned, int landscape, bool particle)
    {
        token.ThrowIfCancellationRequested();
        var data = new Map();
        if (id != Guid.Empty)
        {
            var material = Resolve(id, "Material");
            var (text, source) = CollectMaterial(id);
            data = source;
            if (!_package.Children.ContainsKey(id.ToString()))
            {
                _package.Add(id.ToString(), CatalogAsset("material", material));
                // Mount short .mat files without issuing a separate HTTP request for every material.
                _contentFiles.Add(ContentPath(material.Path), new { text });
            }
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
        var samplers = new Map(Mapping(data, "samplers").Children);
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

    Guid FileIdAt(string path) => Reference(Read(Find(path + ".asset")), "fileId") ??
        throw new InvalidDataException("Missing fileId for " + path);

    internal static Map ReadShader(string path)
    {
        // yaml-cpp accepts indented blank lines at the beginning of GLSL
        // blocks. Keep line numbers intact for glslc diagnostics.
        var lines = File.ReadLines(path).Select(line => string.IsNullOrWhiteSpace(line) ? "" : line);
        using var reader = new StringReader(string.Join("\n", lines));
        return ReadMapping(path, reader);
    }
}
