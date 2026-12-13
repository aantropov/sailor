using System.Net;
using System.Text.Json;
using SailorEditor.Workspace;
using YamlDotNet.RepresentationModel;

namespace SailorEditor.Tests;

public sealed class WebGpuBuildTests : IDisposable
{
    readonly string root = Directory.CreateTempSubdirectory("sailor-webgpu-").FullName;
    string Content => Path.Combine(root, "Content");
    string Jobs => Path.Combine(root, "jobs.json");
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
        loaded.Platforms[GameBuildPlatform.WebGPU] = new() { OutputDirectory = "Web build Я" };
        GameBuildSettingsStore.Save(root, loaded);
        var saved = GameBuildSettingsStore.Load(root);
        Assert.Equal("Web build Я", saved.Platforms[GameBuildPlatform.WebGPU].OutputDirectory);
        Assert.Equal(GameAssetPackaging.Zip, saved.Platforms[GameBuildPlatform.Windows].Assets);
        Assert.True(saved.Platforms[GameBuildPlatform.MacOS].IncludeInitialCache);
        Assert.Equal("Island.world", saved.StartupScene);
    }

    [Fact]
    public void ManifestLookupMatchesNativeWorkspaceSelection()
    {
        Assert.Null(WebGpuBuild.FindManifest(root));
        File.WriteAllText(Path.Combine(root, "Game.SAILOR"), "");
        Assert.Equal("Game.SAILOR", Path.GetFileName(WebGpuBuild.FindManifest(root)));
        File.WriteAllText(Path.Combine(root, "Other.sailor"), "");
        Assert.Throws<InvalidDataException>(() => WebGpuBuild.FindManifest(root));
        File.WriteAllText(Path.Combine(root, "workspace.sailor"), "");
        Assert.Equal("workspace.sailor", Path.GetFileName(WebGpuBuild.FindManifest(root)));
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

    void Export(string engine, CancellationToken token = default) =>
        WebGpuAssets.Export(Content, engine, "Probe.world", Output, Jobs, _ => { }, token);

    [Fact]
    public void ExporterCanReadEveryEngineShader()
    {
        var files = Directory.GetFiles(Path.Combine(PrepareProbe(), "Shaders"), "*.shader");
        Assert.NotEmpty(files);
        foreach (var file in files)
        {
            var shader = WebGpuAssets.ReadShader(file);
            Assert.True(shader.Children.ContainsKey("glslCompute") ||
                shader.Children.ContainsKey("glslVertex") && shader.Children.ContainsKey("glslFragment"), file);
        }
    }

    [Theory]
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
        using var manifest = JsonDocument.Parse(File.ReadAllText(Path.Combine(Output, "game.json")));
        var game = manifest.RootElement;
        Assert.Equal(2, game.GetProperty("objects").GetInt32());
        Assert.True(game.GetProperty("sky").GetProperty("srgb").GetBoolean());
        Assert.True(game.GetProperty("sky").GetProperty("mips").GetBoolean());
        var passes = game.GetProperty("screenPasses");
        Assert.Equal(1.5f, passes[0].GetProperty("uniforms").GetProperty("occlusionRadius")[0].GetSingle());
        Assert.True(game.GetProperty("screenTextures").GetProperty("g_noiseSampler").GetProperty("nearest").GetBoolean());
        Assert.Equal(5, passes[1].GetProperty("uniforms").GetProperty("radius")[0].GetInt32());
        Assert.Equal("g_AO", passes[2].GetProperty("target").GetString());
        Assert.False(game.GetProperty("bloom").GetProperty("dirt").GetProperty("mips").GetBoolean());
        Assert.Equal(.35f, game.GetProperty("bloom").GetProperty("intensity").GetSingle());
        Assert.Equal("AGX", game.GetProperty("exposure").GetProperty("tone").GetString());
        var draw = Assert.Single(game.GetProperty("draws").EnumerateArray());
        Assert.Equal(1, Assert.Single(draw.GetProperty("objects").EnumerateArray()).GetInt32());
        Assert.Equal(36, draw.GetProperty("count").GetInt32());
        Assert.Equal(draw.GetProperty("indexOffset").GetInt64() + 36 * 4, new FileInfo(Path.Combine(Output, "geometry.bin")).Length);
        var material = Assert.Single(game.GetProperty("materials").EnumerateArray());
        var sampler = material.GetProperty("textures").GetProperty("baseColorSampler");
        Assert.True(sampler.GetProperty("srgb").GetBoolean());
        Assert.True(sampler.GetProperty("repeat").GetBoolean());
        Assert.True(sampler.GetProperty("nearest").GetBoolean());
        Assert.True(File.Exists(Path.Combine(Output, sampler.GetProperty("file").GetString()!)));
        var tint = material.GetProperty("uniforms").GetProperty("tint");
        Assert.Equal(1f, tint[useOverride ? 0 : 1].GetSingle());
        using var jobs = JsonDocument.Parse(File.ReadAllText(Jobs));
        Assert.Equal("ImGuiUI.shader", jobs.RootElement.GetProperty("ui").GetProperty("name").GetString());
        var source = jobs.RootElement.GetProperty(material.GetProperty("program").GetString()!);
        Assert.Equal("Probe.shader TINT", source.GetProperty("name").GetString());
        Assert.Equal(new[] { "frag", "vert" }, source.GetProperty("stages").EnumerateObject().Select(s => s.Name).Order());
        var world = new YamlStream();
        using var reader = File.OpenText(Path.Combine(Output, "scene.world"));
        world.Load(reader);
        var box = world.Documents.Single().RootNode["prefabs"][1];
        var component = Assert.Single(((YamlSequenceNode)box["components"]).Children);
        Assert.Equal("WebProbe::Spinner", component["typename"].ToString());
        var index = Assert.Single(((YamlSequenceNode)box["gameObjects"][0]["components"]).Children);
        Assert.Equal("0", index.ToString());
        var texture = sampler.GetProperty("file").GetString();
        Assert.Equal(Path.GetFileName(texture), texture);
    }

    [Fact]
    public void CameraGraphResolvesDepthInputsAndRepeatedTargetWritesInExecutionOrder()
    {
        var engine = PrepareProbe();
        File.WriteAllText(Path.Combine(Content, "DefaultRenderer.renderer"), """
            renderTargets:
            - {name: Contact, format: R16G16_SFLOAT, width: RenderWidth/2, height: RenderHeight/2}
            - {name: Temp, format: R16G16_SFLOAT, width: RenderWidth/2, height: RenderHeight/2}
            frame:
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
        using var game = JsonDocument.Parse(File.ReadAllText(Path.Combine(Output, "game.json")));
        Assert.Equal("Contact", game.RootElement.GetProperty("sceneDepth").GetString());
        var passes = game.RootElement.GetProperty("screenPasses");
        Assert.Equal(new[] { "Contact", "Temp", "Contact" },
            passes.EnumerateArray().Select(pass => pass.GetProperty("target").GetString()));
        Assert.Equal("rg16float", passes[0].GetProperty("format").GetString());
        Assert.Equal(.5f, passes[0].GetProperty("scale").GetSingle());
        using var jobs = JsonDocument.Parse(File.ReadAllText(Jobs));
        Assert.True(jobs.RootElement.TryGetProperty("linearize", out _));
        Assert.False(jobs.RootElement.TryGetProperty("ui", out _));
    }

    [Fact]
    public void FilmUsesItsDeclaredSamplersAndPostProcessingEvenWithACustomTag()
    {
        var engine = PrepareProbe();
        File.WriteAllText(Path.Combine(Content, "DefaultRenderer.renderer"), """
            samplers:
            - {name: Dirt, path: Textures/Bokeh__Lens_Dirt_9.jpg}
            renderTargets:
            - {name: Near, format: R16G16B16A16_SFLOAT, width: RenderWidth/2, height: RenderHeight/2}
            frame:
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
        using var game = JsonDocument.Parse(File.ReadAllText(Path.Combine(Output, "game.json")));
        var root = game.RootElement;
        Assert.Empty(root.GetProperty("screenPasses").EnumerateArray());
        var pass = Assert.Single(root.GetProperty("postPasses").EnumerateArray());
        Assert.Equal("Near", pass.GetProperty("target").GetString());
        Assert.Equal(1.35f, pass.GetProperty("uniforms").GetProperty("lens")[0].GetSingle());
        Assert.Equal(.1f, root.GetProperty("fog").GetProperty("sceneSun")[1].GetSingle());
        var exposure = root.GetProperty("exposure");
        Assert.Equal(.38f, exposure.GetProperty("uniforms").GetProperty("exposureCompensation")[0].GetSingle());
        Assert.False(exposure.GetProperty("inputs").TryGetProperty("depthStencil", out _));
        Assert.True(root.GetProperty("screenTextures").TryGetProperty("Dirt", out _));
        using var jobs = JsonDocument.Parse(File.ReadAllText(Jobs));
        Assert.True(jobs.RootElement.TryGetProperty("linearize", out _));
        Assert.True(jobs.RootElement.TryGetProperty("fog", out _));
        Assert.Equal("Tonemapping.shader FILM FILM_NEAR_DOF FILM_LENS_DIRT",
            jobs.RootElement.GetProperty("tone").GetProperty("name").GetString());
    }

    [Fact]
    public void InvalidTextureReferencesDoNotSilentlyBecomeWhite()
    {
        var engine = PrepareProbe();
        var path = Path.Combine(Content, "Probe.mat");
        File.WriteAllText(path, File.ReadAllText(path).Replace("D6731B68", "invalid"));
        Assert.Contains("baseColorSampler", Assert.Throws<InvalidDataException>(() => Export(engine)).Message);
        Assert.False(File.Exists(Jobs));
    }

    [Fact]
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
        File.WriteAllText(Path.Combine(root, "Renderer.mjs"), "");
        File.WriteAllText(Path.Combine(root, "secret.json"), "unrelated");
        File.WriteAllText(Path.Combine(root, "secret.png"), "unrelated");
        using var preview = new WebGpuPreview(root);
        Assert.Equal("127.0.0.1", preview.Address.Host);
        using var client = new HttpClient(new HttpClientHandler { UseProxy = false }) { BaseAddress = preview.Address };
        Assert.Equal("game", await client.GetStringAsync("/"));
        using var wasm = await client.GetAsync("SailorWeb.wasm?cache=1");
        Assert.Equal("application/wasm", wasm.Content.Headers.ContentType?.MediaType);
        Assert.Equal(4, wasm.Content.Headers.ContentLength);
        using var script = await client.SendAsync(new HttpRequestMessage(HttpMethod.Head, "Renderer.mjs"));
        Assert.Equal("text/javascript", script.Content.Headers.ContentType?.MediaType);
        foreach (var file in new[] { "secret.json", "secret.png", "sub/index.html", "..%2findex.html", "missing" })
        {
            using var missing = await client.GetAsync(file);
            Assert.Equal(HttpStatusCode.NotFound, missing.StatusCode);
        }
        preview.Dispose();
        await Assert.ThrowsAsync<HttpRequestException>(() => client.GetAsync("/"));
    }
}
