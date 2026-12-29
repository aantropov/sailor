using System.Diagnostics;
using System.Net;
using System.Numerics;
using System.Text.Json;
using System.Text.Json.Nodes;
using SailorEditor.Workspace;
using YamlDotNet.RepresentationModel;

namespace SailorEditor.Tests;

public sealed class WebGpuBuildTests : IDisposable
{
    readonly string root = Directory.CreateTempSubdirectory("sailor-webgpu-").FullName;
    string Content => Path.Combine(root, "Content");
    string Jobs => Path.Combine(Output, "shader-sources.json");
    string Output => Path.Combine(root, "website");

    public void Dispose() => Directory.Delete(root, recursive: true);

    [Fact]
    public void DesktopSettingsGetAnIndependentWebTargetWithoutModifyingTheProject()
    {
        var file = Path.Combine(root, "BuildSettings.json");
        const string settings = """
            {"schemaVersion":1,"configuration":"Debug","startupScene":"Island.world","platforms":{
                "Windows":{"assets":"Zip"},"Linux":{},"MacOS":{"includeInitialCache":true}}}
            """;
        File.WriteAllText(file, settings);
        var loaded = GameBuildSettingsStore.Load(root);
        Assert.Equal(settings, File.ReadAllText(file));
        Assert.Equal(new GamePlatformBuildSettings(), loaded.Platforms[GameBuildPlatform.WebGPU]);
        Assert.Equal(new GamePlatformBuildSettings(), loaded.Platforms[GameBuildPlatform.iOS]);
        loaded.Platforms[GameBuildPlatform.iOS] = new() { OutputDirectory = "iPhone Я" };
        loaded.Platforms[GameBuildPlatform.WebGPU] = new() { OutputDirectory = "Web build Я" };
        GameBuildSettingsStore.Save(root, loaded);
        var saved = GameBuildSettingsStore.Load(root);
        Assert.Equal("Web build Я", saved.Platforms[GameBuildPlatform.WebGPU].OutputDirectory);
        Assert.Equal("iPhone Я", saved.Platforms[GameBuildPlatform.iOS].OutputDirectory);
        Assert.Equal(GameAssetPackaging.Zip, saved.Platforms[GameBuildPlatform.Windows].Assets);
        Assert.True(saved.Platforms[GameBuildPlatform.MacOS].IncludeInitialCache);
        Assert.Equal("Island.world", saved.StartupScene);
    }

    [Fact]
    public void ManifestLookupMatchesNativeWorkspaceSelection()
    {
        Assert.Null(GameBuildService.FindManifest(root));
        File.WriteAllText(Path.Combine(root, "Game.SAILOR"), "");
        Assert.Equal("Game.SAILOR", Path.GetFileName(GameBuildService.FindManifest(root)));
        File.WriteAllText(Path.Combine(root, "Other.sailor"), "");
        Assert.Throws<InvalidDataException>(() => GameBuildService.FindManifest(root));
        File.WriteAllText(Path.Combine(root, "workspace.sailor"), "");
        Assert.Equal("workspace.sailor", Path.GetFileName(GameBuildService.FindManifest(root)));
    }

    [Fact]
    public void ToolchainRequiresAnActualCompiler()
    {
        const string fake = "Emscripten.cmake";
        File.WriteAllText(Path.Combine(root, fake), "# Empty");
        var capability = WebGpuBuild.CheckToolchain(root, fake);
        Assert.False(capability.CanBuild);
        Assert.Contains("emsdk", capability.Detail);
    }

    [Fact]
    public void GltfBuffersCanBeEmbeddedOrContainedLocalFiles()
    {
        byte[] bytes = [1, 2, 3];
        File.WriteAllBytes(Path.Combine(root, "test buffer.bin"), bytes);
        Assert.Equal(bytes, WorldChunkGeometry.ReadGltfUri(root, "test%20buffer.bin").ToArray());
        Assert.Equal(bytes, WorldChunkGeometry.ReadGltfUri(root, "data:application/octet-stream;base64,AQID").ToArray());
        Assert.Throws<InvalidDataException>(() => WorldChunkGeometry.ReadGltfUri(root, "https://example.invalid/mesh.bin"));
        Assert.Throws<InvalidOperationException>(() => WorldChunkGeometry.ReadGltfUri(root, "%2E%2E/mesh.bin"));
        Assert.Throws<InvalidDataException>(() => WorldChunkGeometry.ReadGltfUri(root, "data:,example"));
    }

    string PrepareProbe()
    {
        var current = new DirectoryInfo(AppContext.BaseDirectory);
        while (current != null && !Directory.Exists(Path.Combine(current.FullName, "Tests", "Fixtures", "WebGPU")))
        {
            current = current.Parent;
        }
        Assert.NotNull(current);
        Directory.CreateDirectory(Content);
        Directory.CreateDirectory(Output);
        foreach (var source in Directory.EnumerateFiles(Path.Combine(current.FullName, "Tests", "Fixtures", "WebGPU", "Content")))
        {
            File.Copy(source, Path.Combine(Content, Path.GetFileName(source)));
        }
        return Path.Combine(current.FullName, "Content");
    }

    // Package tests consume an engine request. Smoke.mjs exercises the real
    // collector and player, including linked instances, overrides and new children.
    const string BoxModel = "A1450002-0000-4000-8000-000000000002";
    const string BoxMaterial = "29CB5BF7-2FDC-42CD-ADC4-5F47ED26BC44";
    void Export(string engine, CancellationToken token = default, string? workspace = null,
        string model = BoxModel, string extra = "", string? secondMaterial = null)
    {
        string models = $"- model: {model}\n  overrideMaterials: [{BoxMaterial}]";
        if (secondMaterial != null)
        {
            models += $"\n- model: {model}\n  overrideMaterials: [{secondMaterial}]";
        }
        string requests = $"name: Shader probe\nobjects: 2\ncamera: true\nrenderers: [NullFileId]\nmodels:\n{models}\n{extra}";
        token.ThrowIfCancellationRequested();
        string input = Path.Combine(root, "requests.yaml");
        File.WriteAllText(input, requests);
        File.Copy(Path.Combine(Content, "Probe.world"), Path.Combine(Output, "scene.world"), true);
        RunWriter(Content, engine, Output, input, Path.Combine(workspace ?? root, "ProjectSettings.yaml"));
    }

    static string? FindWriter()
    {
        if (Environment.GetEnvironmentVariable("SAILOR_ASSET_PACKAGE_FIXTURE") is { Length: > 0 } path)
        {
            return path;
        }
        var name = OperatingSystem.IsWindows() ? "AssetPackageFixture.exe" : "AssetPackageFixture";
        for (var dir = new DirectoryInfo(AppContext.BaseDirectory); dir != null; dir = dir.Parent)
        {
            foreach (var config in new[] { "", "Release", "Debug" })
            {
                var file = Path.Combine(dir.FullName, "Binaries", config, name);
                if (File.Exists(file))
                {
                    return file;
                }
            }
        }
        return null;
    }

    sealed class PackageFactAttribute : FactAttribute
    {
        public PackageFactAttribute()
        {
            if (FindWriter() == null)
            {
                Skip = "Build the AssetPackageFixture CMake target to test the engine package writer.";
            }
        }
    }

    sealed class PackageTheoryAttribute : TheoryAttribute
    {
        public PackageTheoryAttribute()
        {
            if (FindWriter() == null)
            {
                Skip = "Build the AssetPackageFixture CMake target to test the engine package writer.";
            }
        }
    }

    static void RunWriter(params string[] arguments)
    {
        var start = new ProcessStartInfo(FindWriter()!) { UseShellExecute = false, RedirectStandardError = true };
        foreach (var arg in arguments)
        {
            start.ArgumentList.Add(arg);
        }
        using var process = Process.Start(start)!;
        var diagnostic = process.StandardError.ReadToEnd();
        process.WaitForExit();
        if (process.ExitCode != 0)
        {
            throw new InvalidDataException($"AssetPackageFixture exited with {process.ExitCode}. {diagnostic}");
        }
    }

    [PackageFact]
    public void ExporterCanReadEveryEngineShader() => RunWriter(Path.Combine(PrepareProbe(), "Shaders"));

    [PackageFact]
    public void LandscapeMapsUseTextureMetadataAndMountTheSourceByFileId()
    {
        var engine = PrepareProbe();
        const string height = "11929c18-dfdd-40a0-bdd8-50f05412345c";
        const string mask = "d6731b68-efc1-43f7-ad03-af253166bad2";
        var source = Path.Combine(Content, "Heights.png");
        File.Copy(Path.Combine(engine, "Textures", "DitherPattern.png"), source);
        File.WriteAllText(source + ".asset", $"""
            assetInfoType: Sailor::TextureAssetInfo
            filename: Heights.png
            fileId: {height}
            format: R32G32B32A32_SFLOAT
            """);
        var scene = Path.Combine(Content, "Probe.world");
        var world = File.ReadAllText(scene).Replace("WebProbe::Spinner", "Sailor::LandscapeComponent");
        File.WriteAllText(scene, world.TrimEnd() + $"\n      heightmapTexture: {height}\n      materialMasks: [{mask}]\n");

        Export(engine, extra: $"cpuTextures: [{height}, {mask}]\nlandscapes: [{{owner: 382D847023214C53910F}}]");

        var landscape = ReadWorld()["prefabs"][1]["components"][1]["overrideProperties"];
        Assert.Equal(height, landscape["heightmapTexture"].ToString());
        Assert.Equal(mask, landscape["materialMasks"][0].ToString());
        var catalog = ReadCatalog();
        Assert.Equal("Heights.png", catalog["assets"][height]["path"].ToString());
        Assert.Equal("Textures/DitherPattern.png", catalog["assets"][mask]["path"].ToString());
        Assert.False(((YamlMappingNode)catalog).Children.ContainsKey("landscapes"));
        Assert.Equal("R32G32B32A32_SFLOAT", catalog["assets"][height]["metadata"]["format"].ToString());
        using var game = JsonDocument.Parse(File.ReadAllText(Path.Combine(Output, "files.json")));
        var files = game.RootElement;
        string Mounted(string id) => files.GetProperty(catalog["assets"][id]["path"].ToString()).GetString()!;
        Assert.Equal(File.ReadAllBytes(source), File.ReadAllBytes(Path.Combine(Output, Mounted(height))));
        Assert.Equal(Mounted(height), Mounted(mask));
    }

    [PackageTheory]
    [InlineData(false)]
    [InlineData(true)]
    public void AudioComponentsKeepTheirClipAndPlaybackSettings(bool autoPlay)
    {
        var engine = PrepareProbe();
        const string path = "Tests/Audio/TestTone440Hz.wav";
        const string id = "a1390002-0000-4000-8000-000000000002";
        string sample = File.ReadAllText(Path.Combine(engine, "Tests/Audio/AudioPlayback.world"));
        File.WriteAllText(Path.Combine(Content, "Probe.world"),
            autoPlay ? sample : sample.Replace("autoPlay: true", "autoPlay: false"));

        Export(engine, extra: $"required: [{id}]");

        var prefabs = ReadWorld()["prefabs"];
        Assert.Equal("Sailor::AudioListenerComponent", prefabs[0]["components"][1]["typename"].ToString());
        var source = prefabs[1]["components"][0];
        Assert.Equal("Sailor::AudioSourceComponent", source["typename"].ToString());
        var properties = source["overrideProperties"];
        Assert.Equal(Guid.Parse(id), Guid.Parse(properties["clip"]["fileId"].ToString()));
        Assert.Equal(autoPlay, bool.Parse(properties["autoPlay"].ToString()));
        var catalog = (YamlMappingNode)ReadCatalog();
        Assert.Equal(path, catalog["assets"][id]["path"].ToString());
        Assert.False(catalog.Children.ContainsKey("audioOwners"));
        using var game = JsonDocument.Parse(File.ReadAllText(Path.Combine(Output, "files.json")));
        Assert.False(game.RootElement.TryGetProperty("audio", out _));
        string file = game.RootElement.GetProperty(path).GetString()!;
        Assert.Equal(File.ReadAllBytes(Path.Combine(engine, path)), File.ReadAllBytes(Path.Combine(Output, file)));
    }

    [PackageTheory]
    [InlineData(true)]
    [InlineData(false)]
    public void ColliderRetainsCpuDataWithoutAddingRenderBindings(bool shared)
    {
        string engine = PrepareProbe();
        var scene = Path.Combine(Content, "Probe.world");
        string world = File.ReadAllText(scene);
        var id = Guid.Parse("A1450002-0000-4000-8000-000000000002");
        if (!shared)
        {
            id = Guid.NewGuid();
            string source = Path.Combine(engine, "Models", "PhysicsBox", "PhysicsBox.gltf");
            File.Copy(source, Path.Combine(Content, "Surface.gltf"));
            File.WriteAllText(Path.Combine(Content, "Surface.gltf.asset"),
                $"assetInfoType: Sailor::ModelAssetInfo\nfileId: '{id}'\nfilename: Surface.gltf\nmaterials: []\n");
        }
        File.WriteAllText(scene, world.Replace("components: [0, 1]", "components: [0, 1, 2]") +
            "\n  - typename: Sailor::ConvexCollisionComponent\n    overrideProperties:\n" +
            "      instanceId: 08B3586B7C354E01932CD63D2955BF77_382D847023214C53910F\n" +
            $"      collisionMesh: '{id}'\n      convex: false\n");
        Export(engine, extra: $"cpuModels: [{id}]");
        Assert.Equal(shared ? 1 : 2, AssetsOfType("model").Count());
        Assert.Equal(shared ? 1 : 2, Directory.GetFiles(Output, "*.glb").Length);
        Assert.Equal("true", ReadCatalog()["assets"][id.ToString()]["metadata"]["bShouldKeepCpuBuffers"].ToString());
        if (!shared)
        {
            var sidecar = Path.Combine(Content, "Surface.gltf.asset");
            Assert.DoesNotContain("bShouldKeepCpuBuffers", File.ReadAllText(sidecar));
            Assert.Equal(File.ReadAllBytes(scene), File.ReadAllBytes(Path.Combine(Output, "scene.world")));
        }
    }

    [PackageTheory]
    [InlineData(2)]
    [InlineData(1)]
    [InlineData(9)]
    public void AuthoredLodsHaveOneRenderBindingAndRequireASeparateMesh(int alternative)
    {
        var engine = PrepareProbe();
        var id = Guid.NewGuid();
        var scene = Path.Combine(Content, "Probe.world");
        File.WriteAllText(scene, File.ReadAllText(scene).Replace("A1450002-0000-4000-8000-000000000002", id.ToString()));
        string box = Path.Combine(engine, "Models", "PhysicsBox", "PhysicsBox.gltf");
        var model = JsonNode.Parse(File.ReadAllText(box))!;
        model["extensionsUsed"] = new JsonArray("MSFT_lod");
        model["meshes"]!.AsArray().Add(model["meshes"]![0]!.DeepClone());
        model["nodes"]!.AsArray().Add(new JsonObject { ["mesh"] = 1 });
        model["nodes"]![1]!["extensions"] = new JsonObject
        {
            ["MSFT_lod"] = new JsonObject { ["ids"] = new JsonArray(alternative) }
        };
        var path = Path.Combine(Content, "Levels.gltf");
        File.WriteAllText(path, model.ToJsonString());
        File.WriteAllText(path + ".asset",
            $"assetInfoType: Sailor::ModelAssetInfo\nfileId: '{id}'\nfilename: Levels.gltf\nmaterials: ['29CB5BF7-2FDC-42CD-ADC4-5F47ED26BC44']\n");
        if (alternative != 2)
        {
            Assert.Throws<InvalidDataException>(() => Export(engine, model: id.ToString()));
            return;
        }
        Export(engine, model: id.ToString());
        var mesh = Assert.Single(AssetsOfType("model"));
        Assert.False(mesh.Children.ContainsKey("parts"));
        Assert.Single(((YamlSequenceNode)mesh["meshSlots"][0]).Children);
        using var packed = WorldChunkGeometry.OpenGltf(Assert.Single(Directory.GetFiles(Output, "*.glb")), out _);
        Assert.Equal(2, packed.RootElement.GetProperty("meshes").GetArrayLength());
    }

    [PackageFact]
    public void MaterialOverridesReuseTheGeometryAndAllItsLods()
    {
        var engine = PrepareProbe();
        var scene = Path.Combine(Content, "Probe.world");
        var world = File.ReadAllText(scene);
        const string original = "29CB5BF7-2FDC-42CD-ADC4-5F47ED26BC44";
        const string second = "55031254-8DA6-4243-AF21-C1417053303F";
        File.Copy(Path.Combine(Content, "Probe.mat"), Path.Combine(Content, "Second.mat"));
        File.WriteAllText(Path.Combine(Content, "Second.mat.asset"), File.ReadAllText(Path.Combine(Content, "Probe.mat.asset"))
            .Replace(original, second).Replace("Probe.mat", "Second.mat"));
        var copy = world[world.LastIndexOf("- gameObjects:", StringComparison.Ordinal)..];
        File.AppendAllText(scene, Environment.NewLine + copy.Replace(original, second)
            .Replace("382D847023214C53910F", "DEAD847023214C53910F"));

        Export(engine, secondMaterial: second);
        var mesh = Assert.Single(AssetsOfType("model"));
        Assert.Equal(Path.GetFileName(Assert.Single(Directory.GetFiles(Output, "*.glb"))), mesh["file"].ToString());
        Assert.False(File.Exists(Path.Combine(Output, "geometry.bin")));
        Assert.Empty(Directory.GetFiles(Output, "*.mesh"));
        Assert.False(mesh.Children.ContainsKey("parts"));
        Assert.False(mesh.Children.ContainsKey("variants"));
        var materials = AssetsOfType("material").Select(m => Guid.Parse(m["metadata"]["fileId"].ToString())).ToArray();
        Assert.Contains(Guid.Parse(original), materials);
        Assert.Contains(Guid.Parse(second), materials);
        Assert.Equal(File.ReadAllBytes(scene), File.ReadAllBytes(Path.Combine(Output, "scene.world")));
    }

    [PackageTheory]
    [InlineData(false, true, 1)]
    [InlineData(false, false, 1)]
    [InlineData(false, false, -2)]
    [InlineData(true, true, 1)]
    [InlineData(true, true, -2)]
    public void GlbPreservesNodeScaleUvAndOptionalTangentAttributes(bool authored, bool collapsed, int scale)
    {
        var engine = PrepareProbe();
        const string id = "026B6356-57B0-45AD-B189-96503921533D";
        var world = Path.Combine(Content, "Probe.world");
        File.WriteAllText(world, File.ReadAllText(world).Replace("A1450002-0000-4000-8000-000000000002", id));
        File.WriteAllText(Path.Combine(Content, "Frame.gltf.asset"),
            $"assetInfoType: Sailor::ModelAssetInfo\nfileId: '{id}'\nfilename: Frame.gltf\nbFlipTexcoordY: true\nmaterials: ['29CB5BF7-2FDC-42CD-ADC4-5F47ED26BC44']\n");
        // Horizontal roof. Only a missing frame with collapsed UVs needs the fallback axis.
        float span = collapsed ? 0 : 1;
        float[] data =
        [
            0, 0, 0,  0, 1, 0,     0, 1,         1, 0, 0, -1,
            0, 0, 1,  0, 1, 0,     0, 1 - span,  1, 0, 0, -1,
            1, 0, 0,  0, 1, 0,  span, 1,         1, 0, 0, -1
        ];
        var buffer = Convert.ToBase64String(System.Runtime.InteropServices.MemoryMarshal.AsBytes(data.AsSpan()));
        var attributes = new Dictionary<string, int> { ["POSITION"] = 0, ["NORMAL"] = 1, ["TEXCOORD_0"] = 2 };
        if (authored)
        {
            attributes["TANGENT"] = 3;
        }
        object Accessor(int byteOffset, string type) => new { bufferView = 0, componentType = 5126, byteOffset, count = 3, type };
        File.WriteAllText(Path.Combine(Content, "Frame.gltf"), JsonSerializer.Serialize(new
        {
            asset = new { version = "2.0" },
            nodes = new[] { new { mesh = 0, scale = new[] { scale, 1, 1 } } },
            meshes = new[] { new { primitives = new[] { new { attributes } } } },
            buffers = new[] { new { byteLength = 144, uri = "data:application/octet-stream;base64," + buffer } },
            bufferViews = new[] { new { buffer = 0, byteLength = 144, byteStride = 48 } },
            accessors = new[] { Accessor(0, "VEC3"), Accessor(12, "VEC3"), Accessor(24, "VEC2"), Accessor(32, "VEC4") }
        }));

        Export(engine, model: id);
        var file = Assert.Single(Directory.GetFiles(Output, "*.glb"));
        using var doc = WorldChunkGeometry.OpenGltf(file, out var binary);
        var gltf = doc.RootElement;
        Assert.Equal(scale, gltf.GetProperty("nodes")[0].GetProperty("scale")[0].GetInt32());
        var exported = gltf.GetProperty("meshes")[0].GetProperty("primitives")[0].GetProperty("attributes");
        Assert.Equal(authored, exported.TryGetProperty("TANGENT", out _));
        Assert.False(gltf.GetProperty("buffers")[0].TryGetProperty("uri", out _));
        Assert.Equal(Convert.FromBase64String(buffer), Assert.Single(binary).ToArray());
    }

    [PackageFact]
    public void StartupAnimationMountsItsSourceWithoutADrawnModel()
    {
        var engine = PrepareProbe();
        var id = Guid.NewGuid();
        const string source = "Idle.gltf";
        var path = Path.Combine(Content, source);
        File.WriteAllText(path, """
            {"asset":{"version":"2.0"},"nodes":[{"name":"Joint"}],"skins":[{"joints":[0]}],
             "buffers":[{"uri":"Idle.bin","byteLength":16}],
             "bufferViews":[{"buffer":0,"byteLength":4},{"buffer":0,"byteOffset":4,"byteLength":12}],
             "accessors":[{"bufferView":0,"componentType":5126,"count":1,"type":"SCALAR","min":[0],"max":[0]},
                          {"bufferView":1,"componentType":5126,"count":1,"type":"VEC3"}],
             "animations":[{"samplers":[{"input":0,"output":1}],
                            "channels":[{"sampler":0,"target":{"node":0,"path":"translation"}}]}]}
            """);
        File.WriteAllBytes(Path.Combine(Content, "Idle.bin"), new byte[16]);
        File.WriteAllText(path + "_animation_0.anim.asset",
            $"assetInfoType: Sailor::AnimationAssetInfo\nfileId: '{id}'\nfilename: {source}\nanimationIndex: 0\nskinIndex: 0\n");

        Export(engine, extra: $"clips: ['{id}']\n");
        var clip = Assert.Single(AssetsOfType("clip"));
        Assert.Equal(id, Guid.Parse(clip["metadata"]["fileId"].ToString()));
        using var files = JsonDocument.Parse(File.ReadAllText(Path.Combine(Output, "files.json")));
        var mounted = files.RootElement.GetProperty(clip["path"].ToString()).GetString()!;
        var glb = File.ReadAllBytes(Path.Combine(Output, mounted));
        Assert.True(glb.AsSpan().StartsWith("glTF"u8));
        using var model = JsonDocument.Parse(glb.AsMemory(20, BitConverter.ToInt32(glb, 12)));
        Assert.Equal("translation", model.RootElement.GetProperty("animations")[0]
            .GetProperty("channels")[0].GetProperty("target").GetProperty("path").GetString());
    }

    [PackageFact]
    public void ModelSourcesAreIndividualGlbsAndKeepTheirOriginalGeometry()
    {
        var engine = PrepareProbe();
        const string material = "{607948CB-4F49-4EF8-8B49-57E350DB38B1}";
        var box = Path.Combine(engine, "Models", "PhysicsBox", "PhysicsBox.gltf");
        var surface = Assert.Single(WorldChunkGeometry.Read(box, Matrix4x4.Identity, [material], -1, false, default));
        var id = Guid.NewGuid();
        var path = Path.Combine(Content, "Standalone.glb");
        WorldChunkGeometry.WriteGlb(path, [surface]);
        File.WriteAllText(path + ".asset",
            $"assetInfoType: Sailor::ModelAssetInfo\nfileId: '{id}'\nfilename: Standalone.glb\nmaterials: ['{material}']\n");
        Export(engine);
        using var game = JsonDocument.Parse(File.ReadAllText(Path.Combine(Output, "files.json")));
        var meshes = AssetsOfType("model").ToArray();
        Assert.Equal(2, meshes.Length);
        Assert.Equal(File.ReadAllBytes(path), File.ReadAllBytes(Path.Combine(Output, $"{id:N}.glb")));
        Assert.False(game.RootElement.TryGetProperty("Standalone.glb", out _));
        var converted = meshes.Single(mesh => Guid.Parse(mesh["metadata"]["fileId"].ToString()) != id);
        var model = Path.Combine(Output, converted["file"].ToString());
        var result = Assert.Single(WorldChunkGeometry.Read(model, Matrix4x4.Identity, [material], -1, false, default));
        Assert.Equal(surface.Vertices, result.Vertices);
        Assert.Equal(surface.Indices, result.Indices);
    }

    [PackageTheory]
    [InlineData(true)]
    [InlineData(false)]
    public void CookPreservesObjectIndicesAndCompilesTheReferencedProjectShader(bool useOverride)
    {
        var engine = PrepareProbe();
        if (!useOverride)
        {
            var file = Path.Combine(Content, "Probe.mat");
            File.WriteAllText(file, File.ReadAllText(file).Split("uniformsVec4:")[0]);
        }
        Export(engine);
        using var manifest = JsonDocument.Parse(File.ReadAllText(Path.Combine(Output, "files.json")));
        var game = manifest.RootElement;
        Assert.Equal(2, ((YamlSequenceNode)ReadWorld()["prefabs"]).Children.Count);
        var world = ReadWorld();
        var catalog = ReadCatalog();
        Assert.Equal(new[] { "name", "prefabs" }, ((YamlMappingNode)world).Children.Keys.Select(key => key.ToString()).Order());
        Assert.Empty(((YamlMappingNode)ReadDocument("ProjectSettings.yaml")["graphics"]["presets"]).Children);
        Assert.Equal("High", ReadDocument("ProjectSettings.yaml")["graphics"]["defaultQuality"].ToString());
        var clouds = AssetsOfType("texture").Single(entry => entry["path"].ToString() == "Textures/CloudsMap.png");
        Assert.Equal("true", clouds["metadata"]["bShouldGenerateMips"].ToString());
        var frame = ((YamlSequenceNode)ReadRenderer()["frame"]).Children;
        Assert.DoesNotContain(frame, p => p["name"].ToString() is "EditorReadback" or "CopyTextureToRam" or "GlobalIlluminationResolve" or "CPUPathTracerNode");
        var passes = frame.Where(pass => pass["name"].ToString() == "PostProcess").ToArray();
        Assert.Equal("Nearest", GraphTexture("g_noiseSampler")["metadata"]["filtration"].ToString());
        Assert.Equal("false", GraphTexture("g_lensDirtSampler")["metadata"]["bShouldGenerateMips"].ToString());
        var sourceFrame = ((YamlSequenceNode)ReadDocument(Path.Combine(engine, "DefaultRenderer.renderer"))["frame"]).Children;
        var sourcePasses = sourceFrame.Where(pass => pass["name"].ToString() == "PostProcess").ToArray();
        Assert.Equal(Parameter(sourcePasses[0], "float", "data.occlusionRadius").ToString(),
            Parameter(passes[0], "float", "data.occlusionRadius").ToString());
        Assert.Equal(new[] { "BLUR_HORIZONTAL", "BLUR_VERTICAL", "UPSAMPLE" },
            passes.Skip(1).Take(3).Select(p => Parameter(p, "string", "defines").ToString()));
        Assert.Equal("g_AO", Parameter(passes[3], "renderTargets", "color").ToString());
        var bloom = frame.Single(pass => pass["name"].ToString() == "Bloom");
        var sourceBloom = sourceFrame.Single(pass => pass["name"].ToString() == "Bloom");
        Assert.Equal(Parameter(sourceBloom, "vec4", "bloomIntensity")[0].ToString(),
            Parameter(bloom, "vec4", "bloomIntensity")[0].ToString());
        Assert.Equal(Parameter(sourcePasses[^1], "string", "defines").ToString(),
            Parameter(passes[^1], "string", "defines").ToString());
        var mesh = Assert.Single(AssetsOfType("model"));
        using var document = WorldChunkGeometry.OpenGltf(Path.Combine(Output, mesh["file"].ToString()), out _);
        var primitive = document.RootElement.GetProperty("meshes")[0].GetProperty("primitives")[0];
        var indices = primitive.GetProperty("indices").GetInt32();
        Assert.Equal(36, document.RootElement.GetProperty("accessors")[indices].GetProperty("count").GetInt32());
        var material = Assert.Single(AssetsOfType("material"));
        var sampler = catalog["assets"]["d6731b68-efc1-43f7-ad03-af253166bad2"];
        Assert.Equal("Repeat", sampler["metadata"]["clamping"].ToString());
        Assert.Equal("Nearest", sampler["metadata"]["filtration"].ToString());
        Assert.True(File.Exists(Path.Combine(Output, sampler["file"].ToString())));
        Assert.False(material.Children.ContainsKey("textures"));
        var sourceFile = game.GetProperty("Probe.mat").GetProperty("text").GetString();
        Assert.Equal(File.ReadAllText(Path.Combine(Content, "Probe.mat")), sourceFile);
        var shader = (YamlMappingNode)ReadInline("Probe.shader");
        Assert.Equal("1", shader["defaultUniformsVec4"]["material.tint"][1].ToString());
        Assert.DoesNotContain(shader.Children.Keys, field => field.ToString().StartsWith("glsl", StringComparison.Ordinal));
        using var jobs = JsonDocument.Parse(File.ReadAllText(Jobs));
        Assert.Equal("ImGuiUI.shader", jobs.RootElement.GetProperty("ui").GetProperty("name").GetString());
        var source = jobs.RootElement.GetProperty(material["program"].ToString());
        Assert.Equal("Probe.shader TINT", source.GetProperty("name").GetString());
        Assert.Equal(new[] { "frag", "vert" }, source.GetProperty("stages").EnumerateObject().Select(s => s.Name).Order());
        var box = world["prefabs"][1];
        var components = (YamlSequenceNode)box["components"];
        var model = Guid.Parse(components[0]["overrideProperties"]["model"].ToString());
        Assert.False(((YamlMappingNode)catalog["assets"][model.ToString()]).Children.ContainsKey("variants"));
        Assert.Equal(model, Guid.Parse(mesh["metadata"]["fileId"].ToString()));
        Assert.False(mesh.Children.ContainsKey("parts"));
        Assert.Equal("0", mesh["meshSlots"][0][0].ToString());
        Assert.Equal(new[] { "Sailor::MeshRendererComponent", "WebProbe::Spinner" },
            components.Children.Select(component => component["typename"].ToString()));
        Assert.Equal(new[] { "0", "1" }, ((YamlSequenceNode)box["gameObjects"][0]["components"]).Children.Select(i => i.ToString()));
        var texture = sampler["file"].ToString();
        Assert.Equal(Path.GetFileName(texture), texture);
    }

    [PackageTheory]
    [InlineData(0, 1)]
    [InlineData(32, 5)]
    [InlineData(512, 5)]
    public void ExportOnlyPackagesIndependentMipLevelsWhenBudgeted(int budget, int count)
    {
        var engine = PrepareProbe();
        var material = Path.Combine(Content, "Probe.mat");
        const string logo = "D3D69C78-0BB4-495C-9C00-8AF8083ECA28";
        File.WriteAllText(material, File.ReadAllText(material).Replace("D6731B68-EFC1-43F7-AD03-AF253166BAD2", logo));
        File.WriteAllText(Path.Combine(root, "ProjectSettings.yaml"),
            $"graphics:\n  presets:\n    High:\n      textureStreamingBudgetMiB: {budget}\n");
        this.Export(engine, workspace: root);

        using var manifest = JsonDocument.Parse(File.ReadAllText(Path.Combine(Output, "files.json")));
        var game = manifest.RootElement;
        Assert.False(game.TryGetProperty("textureBudgetMiB", out _));
        Assert.False(game.TryGetProperty("textureHysteresisMiB", out _));
        var profile = (YamlMappingNode)ReadDocument("ProjectSettings.yaml")["graphics"]["presets"]["High"];
        Assert.Equal(budget.ToString(), profile["textureStreamingBudgetMiB"].ToString());
        Assert.False(profile.Children.ContainsKey("textureStreamingHysteresisMiB"));
        var levels = (YamlSequenceNode)ReadCatalog()["assets"][logo.ToLowerInvariant()]["levels"];
        Assert.Equal(count, levels.Children.Count);
        for (int i = 0; i < count; i++)
        {
            using var image = SkiaSharp.SKCodec.Create(Path.Combine(Output, levels[i].ToString()));
            Assert.Equal(1024 >> i, image.Info.Width);
            Assert.Equal(1024 >> i, image.Info.Height);
        }
    }

    [PackageFact]
    public void RejectsHysteresisAtTheTextureBudget()
    {
        var engine = PrepareProbe();
        File.WriteAllText(Path.Combine(root, "ProjectSettings.yaml"), """
            graphics:
              presets:
                High: { textureStreamingBudgetMiB: 32, textureStreamingHysteresisMiB: 32 }
            """);
        var error = Assert.Throws<InvalidDataException>(() =>
            this.Export(engine, workspace: root));
        Assert.Contains("textureStreamingHysteresisMiB", error.Message);
    }

    [PackageFact]
    public void ExportUsesTheActiveProfileAndPacksOnlyGameData()
    {
        var engine = PrepareProbe();
        File.WriteAllText(Path.Combine(root, "ProjectSettings.yaml"), """
            graphics:
              defaultQuality: Low
              presets:
                High: { textureStreamingBudgetMiB: 256 }
                Low:
                  textureStreamingBudgetMiB: 90
                  textureStreamingHysteresisMiB: 12
                  cloudsDithering: true
                  cacheSkyEnvironmentMaps: true
                  shadowCascadeCount: 2
            webGPU:
              maxResolution: { width: 1920, height: 1080 }
            """);
        var directory = Directory.CreateDirectory(Path.Combine(Content, "StreamingAssets")).FullName;
        File.WriteAllText(Path.Combine(directory, "таблица.txt"), "sample");
        File.WriteAllText(Path.Combine(Content, "level.bin"), "level");
        File.WriteAllText(Path.Combine(Content, "private.txt"), "ignore");
        this.Export(engine, workspace: root);

        using var manifest = JsonDocument.Parse(File.ReadAllText(Path.Combine(Output, "files.json")));
        var game = manifest.RootElement;
        Assert.Equal("Textures/DitherPattern.png", GraphTexture("g_ditherPatternSampler")["path"].ToString());
        using var jobs = JsonDocument.Parse(File.ReadAllText(Jobs));
        Assert.Equal("Sky.shader CLOUDS DITHER", jobs.RootElement.GetProperty("skyDither").GetProperty("name").GetString());
        var catalog = ReadCatalog();
        Assert.Equal("Low", ReadDocument("ProjectSettings.yaml")["graphics"]["defaultQuality"].ToString());
        var presets = ReadDocument("ProjectSettings.yaml")["graphics"]["presets"];
        foreach (var quality in new[] { "High", "Low" })
        {
            Assert.Equal("1920", presets[quality]["maxResolution"]["width"].ToString());
            Assert.Equal("1080", presets[quality]["maxResolution"]["height"].ToString());
        }
        Assert.Equal("256", presets["High"]["textureStreamingBudgetMiB"].ToString());
        Assert.Equal("90", presets["Low"]["textureStreamingBudgetMiB"].ToString());
        Assert.Equal("12", presets["Low"]["textureStreamingHysteresisMiB"].ToString());
        Assert.Equal("true", presets["Low"]["cacheSkyEnvironmentMaps"].ToString());
        Assert.Equal("2", presets["Low"]["shadowCascadeCount"].ToString());
        Assert.False(File.Exists(Path.Combine(Output, "assets.bin")));
        var contents = game.EnumerateObject().Where(item => item.Value.ValueKind == JsonValueKind.String).ToDictionary(item => item.Name, item =>
            File.ReadAllBytes(Path.Combine(Output, item.Value.GetString()!)));
        Assert.Equal(4, contents.Count);
        Assert.Equal(File.ReadAllBytes(Path.Combine(engine, "StarsColor.yaml")), contents["StarsColor.yaml"]);
        Assert.Equal(File.ReadAllBytes(Path.Combine(engine, "BSC5")), contents["BSC5"]);
        Assert.Equal("level"u8.ToArray(), contents["level.bin"]);
        Assert.Equal("sample"u8.ToArray(), contents["StreamingAssets/таблица.txt"]);
    }

    [PackageFact]
    public void ChangingStreamingFilesLeavesTheWorldAndAssetReferencesIntact()
    {
        var engine = PrepareProbe();
        var directory = Directory.CreateDirectory(Path.Combine(Content, "StreamingAssets")).FullName;
        string Export()
        {
            this.Export(engine, workspace: root);
            using var manifest = JsonDocument.Parse(File.ReadAllText(Path.Combine(Output, "files.json")));
            return manifest.RootElement.GetRawText();
        }

        var file = Path.Combine(directory, "data.txt");
        File.WriteAllText(file, "before");
        var first = Export();
        var scene = File.ReadAllBytes(Path.Combine(Output, "scene.world"));
        var catalog = File.ReadAllBytes(Path.Combine(Output, "assets.yaml"));
        File.WriteAllText(file, "different game data with a different size");
        File.WriteAllText(Path.Combine(directory, "01.txt"), "new first file");
        Assert.NotEqual(first, Export());
        Assert.Equal(scene, File.ReadAllBytes(Path.Combine(Output, "scene.world")));
        Assert.Equal(catalog, File.ReadAllBytes(Path.Combine(Output, "assets.yaml")));
    }

    static YamlNode Parameter(YamlNode pass, string group, string name) =>
        ((YamlSequenceNode)pass[group]).Children.Cast<YamlMappingNode>().Single(item => item.Children.ContainsKey(name))[name];

    IEnumerable<YamlMappingNode> AssetsOfType(string type) =>
        ((YamlMappingNode)ReadCatalog()["assets"]).Children.Values.Cast<YamlMappingNode>()
            .Where(entry => entry["type"].ToString() == type);

    YamlNode GraphTexture(string name)
    {
        var catalog = (YamlMappingNode)ReadCatalog();
        Assert.Equal("1", catalog["version"].ToString());
        Assert.False(catalog.Children.ContainsKey("renderers"));
        var assets = ((YamlMappingNode)catalog["assets"]).Children;
        var graph = assets.Single(entry => entry.Value["path"].ToString() == "DefaultRenderer.renderer");
        var metadata = graph.Value["metadata"];
        Assert.Equal("Sailor::FrameGraphAssetInfo", metadata["assetInfoType"].ToString());
        Assert.Equal(Guid.Parse(graph.Key.ToString()), Guid.Parse(metadata["fileId"].ToString()));
        Assert.Equal(new[] { "assets", "version" }, catalog.Children.Keys.Select(k => k.ToString()).Order());
        var samplers = ((YamlSequenceNode)ReadRenderer()["samplers"]).Children;
        var sampler = samplers.Single(s => s["name"].ToString() == name);
        return assets.Values.Single(s => s["path"].ToString() == sampler["path"].ToString());
    }

    YamlNode ReadRenderer() => ReadInline("DefaultRenderer.renderer");

    YamlNode ReadInline(string path)
    {
        using var game = JsonDocument.Parse(File.ReadAllText(Path.Combine(Output, "files.json")));
        var graph = new YamlStream();
        graph.Load(new StringReader(game.RootElement
            .GetProperty(path).GetProperty("text").GetString()!));
        return graph.Documents.Single().RootNode;
    }

    YamlNode ReadWorld() => ReadDocument("scene.world");
    YamlNode ReadCatalog() => ReadDocument("assets.yaml");

    YamlNode ReadDocument(string file)
    {
        var world = new YamlStream();
        using var reader = File.OpenText(Path.Combine(Output, file));
        world.Load(reader);
        return world.Documents.Single().RootNode;
    }

    [PackageFact]
    public void LinkedInstancesKeepTheirSourceAndOverridesInThePublishedWorld()
    {
        var engine = PrepareProbe();
        const string asset = "5DB661E3-F343-4707-B29B-8496B65BAC12";
        var scene = Path.Combine(Content, "Probe.world");
        string world = File.ReadAllText(scene);
        int split = world.LastIndexOf("- gameObjects:", StringComparison.Ordinal);
        var file = Path.Combine(Content, "Box.prefab");
        File.WriteAllText(file + ".asset", $"filename: Box.prefab\nfileId: {asset}\nassetInfoType: Sailor::PrefabAssetInfo\n");
        File.WriteAllText(file, world[split..].Replace("- gameObjects:", "  gameObjects:"));
        File.WriteAllText(scene, world[..split] + $$"""
            - fileId: {{asset}}
              instanceIds: {382D847023214C53910F: D23568D313B943B2AE06}
              gameObjectOverrides:
                382D847023214C53910F: {name: Live box}
              componentOverrides: {}
            """);
        Export(engine, extra: $"prefabs: [{asset}]");
        Assert.Equal(File.ReadAllBytes(scene), File.ReadAllBytes(Path.Combine(Output, "scene.world")));
        using var manifest = JsonDocument.Parse(File.ReadAllText(Path.Combine(Output, "files.json")));
        var source = manifest.RootElement.GetProperty("Box.prefab").GetString()!;
        Assert.Equal(File.ReadAllBytes(file), File.ReadAllBytes(Path.Combine(Output, source)));
        Assert.Equal("prefab", ReadCatalog()["assets"][asset.ToLowerInvariant()]["type"].ToString());
    }

    [PackageFact]
    public void CameraGraphResolvesDepthInputsAndRepeatedTargetWritesInExecutionOrder()
    {
        var engine = PrepareProbe();
        File.WriteAllText(Path.Combine(Content, "DefaultRenderer.renderer"), """
            renderTargets:
            - {name: Contact, format: R16G16_SFLOAT, width: RenderWidth/2, height: RenderHeight/2}
            - {name: Temp, format: R16G16_SFLOAT, width: RenderWidth/2, height: RenderHeight/2}
            - {name: DepthBuffer, format: D32_SFLOAT}
            - {name: LinearDepth, format: R32_SFLOAT}
            frame:
            - name: LinearizeDepth
              renderTargets: [{depthStencil: DepthBuffer}, {color: LinearDepth}]
            - name: PostProcess
              string: [{shader: Shaders/Blit.shader}]
              renderTargets: [{color: Contact}, {colorSampler: LinearDepth}]
            - name: PostProcess
              string: [{shader: Shaders/Blit.shader}]
              renderTargets: [{color: Temp}, {colorSampler: Contact}]
            - name: PostProcess
              string: [{shader: Shaders/Blit.shader}]
              renderTargets: [{color: Contact}, {colorSampler: Temp}]
            - name: RenderScene
              renderTargets: [{sceneDepth: Contact}]
            """);
        Export(engine);
        using var input = JsonDocument.Parse(File.ReadAllText(Jobs));
        Assert.True(input.RootElement.GetProperty("$validation").GetProperty("sceneDepth").GetBoolean());
        var renderer = ReadRenderer();
        var passes = ((YamlSequenceNode)renderer["frame"]).Children;
        Assert.Equal(new[] { "LinearizeDepth", "PostProcess", "PostProcess", "PostProcess", "RenderScene" },
            passes.Select(p => p["name"].ToString()));
        Assert.Equal(new[] { "Contact", "Temp", "Contact" },
            passes.Skip(1).Take(3).Select(p => Parameter(p, "renderTargets", "color").ToString()));
        Assert.Equal("Contact", Parameter(passes[^1], "renderTargets", "sceneDepth").ToString());
        var target = renderer["renderTargets"][0];
        Assert.Equal("R16G16_SFLOAT", target["format"].ToString());
        Assert.Equal("RenderWidth/2", target["width"].ToString());
        using var jobs = JsonDocument.Parse(File.ReadAllText(Jobs));
        Assert.True(jobs.RootElement.TryGetProperty("linearize", out _));
        Assert.False(jobs.RootElement.TryGetProperty("ui", out _));
    }

    [PackageFact]
    public void FilmUsesItsDeclaredSamplersAndPostProcessingEvenWithACustomTag()
    {
        var engine = PrepareProbe();
        File.WriteAllText(Path.Combine(Content, "DefaultRenderer.renderer"), """
            samplers:
            - {name: Dirt, path: Textures/Bokeh__Lens_Dirt_9.jpg}
            renderTargets:
            - {name: Near, format: R16G16B16A16_SFLOAT, width: RenderWidth/2, height: RenderHeight/2}
            - {name: DepthBuffer, format: D32_SFLOAT}
            - {name: LinearDepth, format: R32_SFLOAT}
            - {name: Main, format: R16G16B16A16_SFLOAT}
            - {name: Output, format: R8G8B8A8_SRGB}
            frame:
            - name: LinearizeDepth
              renderTargets: [{depthStencil: DepthBuffer}, {color: LinearDepth}]
            - name: RenderScene
            - name: AtmosphericFog
              vec4: [{fog: [0.001, 0.05, 30, 100]}, {sceneSunScattering: [0.05, 0.1, 0.08, 0]}]
            - name: PostProcess
              string: [{shader: Shaders/DepthOfField.shader}, {defines: PREFILTER NEAR_ONLY}]
              vec4: [{data.lens: [1.35, 0.35, 0, 16]}]
              renderTargets: [{color: Near}, {colorSampler: Main}, {depthSampler: LinearDepth}]
            - name: PostProcess
              tag: Film
              string: [{shader: Shaders/Tonemapping.shader}, {defines: FILM FILM_NEAR_DOF FILM_LENS_DIRT}]
              vec4: [{data.exposureCompensation: [0.38, 0, 0, 0]}, {data.filmGrade: [0.16, 0.89, 0.55, 0]}]
              renderTargets: [{color: Output}, {nearBlurSampler: Near}, {lensDirtSampler: Dirt}, {depthStencil: DepthBuffer}]
            """);
        Export(engine);
        var passes = ((YamlSequenceNode)ReadRenderer()["frame"]).Children;
        Assert.Equal("Near", Parameter(passes[3], "renderTargets", "color").ToString());
        Assert.Equal("1.35", Parameter(passes[3], "vec4", "data.lens")[0].ToString());
        Assert.Equal("0.1", Parameter(passes[2], "vec4", "sceneSunScattering")[1].ToString());
        Assert.Equal("Film", passes[4]["tag"].ToString());
        Assert.Equal("0.38", Parameter(passes[4], "vec4", "data.exposureCompensation")[0].ToString());
        Assert.Equal("DepthBuffer", Parameter(passes[4], "renderTargets", "depthStencil").ToString());
        Assert.Equal("Dirt", Parameter(passes[4], "renderTargets", "lensDirtSampler").ToString());
        Assert.Equal("texture", GraphTexture("Dirt")["type"].ToString());
        using var jobs = JsonDocument.Parse(File.ReadAllText(Jobs));
        Assert.True(jobs.RootElement.TryGetProperty("linearize", out _));
        Assert.True(jobs.RootElement.TryGetProperty("fog", out _));
        Assert.Equal("Tonemapping.shader FILM FILM_NEAR_DOF FILM_LENS_DIRT",
            jobs.RootElement.EnumerateObject().Where(e => e.Name != "$validation").Select(entry => entry.Value.GetProperty("name").GetString())
                .Single(name => name!.StartsWith("Tonemapping.shader", StringComparison.Ordinal)));
    }

    [PackageFact]
    public void DuplicateIdsAcrossProjectAndEngineFailBeforePublication()
    {
        var engine = PrepareProbe();
        File.WriteAllText(Path.Combine(Content, "Other.mat"), "{}");
        File.WriteAllText(Path.Combine(Content, "Other.mat.asset"),
            $"assetInfoType: Sailor::MaterialAssetInfo\nfilename: Other.mat\nfileId: '{BoxModel.ToLowerInvariant()}'\n");
        var error = Assert.Throws<InvalidDataException>(() => Export(engine));
        Assert.Contains("duplicate FileId", error.Message);
        Assert.False(File.Exists(Jobs));
    }

    [PackageFact]
    public void InvalidTextureReferencesDoNotSilentlyBecomeWhite()
    {
        var engine = PrepareProbe();
        var path = Path.Combine(Content, "Probe.mat");
        File.WriteAllText(path, File.ReadAllText(path).Replace("D6731B68", "invalid"));
        var error = Assert.Throws<InvalidDataException>(() => Export(engine));
        Assert.Contains("baseColorSampler", error.Message);
        Assert.False(File.Exists(Jobs));
    }

    [PackageFact]
    public void MissingShaderVariantsDoNotSilentlyUseADifferentMaterial()
    {
        var engine = PrepareProbe();
        var path = Path.Combine(Content, "Probe.mat");
        File.WriteAllText(path, File.ReadAllText(path).Replace("TINT", "MISSING"));
        var error = Assert.Throws<InvalidDataException>(() => Export(engine));
        Assert.Contains("Probe.shader MISSING", error.Message);
        Assert.False(File.Exists(Jobs));
    }

    [Fact]
    public void CancelledCookStopsBeforeProcessingAssets()
    {
        var engine = PrepareProbe();
        Assert.Throws<OperationCanceledException>(() => Export(engine, new CancellationToken(true)));
        Assert.False(File.Exists(Jobs));
    }

    [Fact]
    public async Task PreviewServesOnlyBuildAssetsOnLoopbackAndStopsWithItsOwner()
    {
        Assert.Throws<InvalidDataException>(() => new WebGpuPreview(root));
        File.WriteAllText(Path.Combine(root, "index.html"), "game");
        File.WriteAllBytes(Path.Combine(root, "SailorWeb.wasm"), [0, 97, 115, 109]);
        File.WriteAllText(Path.Combine(root, "Assets.mjs"), "");
        File.WriteAllText(Path.Combine(root, "Cache.mjs"), "");
        File.WriteAllText(Path.Combine(root, "Controls.mjs"), "export function setup() { return {}; }");
        File.WriteAllText(Path.Combine(root, "hashes.json"), "{}");
        const string mesh = "cfccff90a045470799a34ad2fd8b0c87.glb";
        const string cell = "cfccff90a045470799a34ad2fd8b0c87.world";
        File.WriteAllText(Path.Combine(root, mesh), "glb");
        File.WriteAllText(Path.Combine(root, cell), "world");
        File.WriteAllText(Path.Combine(root, "secret.glb"), "private");
        File.WriteAllText(Path.Combine(root, "secret.json"), "unrelated");
        File.WriteAllText(Path.Combine(root, "secret.png"), "unrelated");
        using var preview = new WebGpuPreview(root);
        Assert.Equal("127.0.0.1", preview.Address.Host);
        using var client = new HttpClient(new HttpClientHandler { UseProxy = false }) { BaseAddress = preview.Address };
        Assert.Equal("game", await client.GetStringAsync("/"));
        Assert.Equal("game", await client.GetStringAsync($"http://localhost:{preview.Address.Port}/"));
        Assert.Equal("{}", await client.GetStringAsync("hashes.json"));
        Assert.Equal("", await client.GetStringAsync("Cache.mjs"));
        Assert.Equal("export function setup() { return {}; }", await client.GetStringAsync("Controls.mjs"));
        using (var concurrent = new WebGpuPreview(root))
        {
            Assert.NotEqual(preview.Address, concurrent.Address);
        }
        using var wasm = await client.GetAsync("SailorWeb.wasm?cache=1");
        Assert.Equal("application/wasm", wasm.Content.Headers.ContentType?.MediaType);
        Assert.Equal(4, wasm.Content.Headers.ContentLength);
        using var script = await client.SendAsync(new HttpRequestMessage(HttpMethod.Head, "Assets.mjs"));
        Assert.Equal("text/javascript", script.Content.Headers.ContentType?.MediaType);
        foreach (var resource in new[] { mesh, cell })
        {
            using var response = await client.GetAsync(resource);
            Assert.Equal(resource == mesh ? "model/gltf-binary" : "text/plain", response.Content.Headers.ContentType?.MediaType);
            Assert.Equal(Path.GetExtension(resource)[1..], await response.Content.ReadAsStringAsync());
        }
        foreach (var file in new[] { "secret.glb", "secret.json", "secret.png", "sub/index.html", "..%2findex.html", "missing" })
        {
            using var missing = await client.GetAsync(file);
            Assert.Equal(HttpStatusCode.NotFound, missing.StatusCode);
        }
        preview.Dispose();
        await Assert.ThrowsAsync<HttpRequestException>(() => client.GetAsync("/"));
    }
}
