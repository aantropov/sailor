using System.Numerics;
using System.Text.Json;
using SailorEditor.Workspace;
using YamlDotNet.RepresentationModel;

namespace SailorEditor.Tests;

public sealed class WorldChunkPreparationTests : IDisposable
{
    const string Model = "{84237115-CA1B-4AD1-9AB4-06F518AFF001}";
    const string Material = "{84237115-CA1B-4AD1-9AB4-06F518AFF002}";
    readonly string _root = Directory.CreateTempSubdirectory("sailor-chunks-").FullName;
    readonly WorldChunkPreparationService _service = new((indices, _, _, _) => indices);
    string Content => Path.Combine(_root, "Content");

    public WorldChunkPreparationTests()
    {
        Directory.CreateDirectory(Content);
        WorldChunkGeometry.WriteGlb(Path.Combine(Content, "Mesh.glb"),
        [
            new(Material,
            [
                new(Vector3.Zero, Vector3.UnitY, Vector2.Zero, Vector4.One),
                new(Vector3.UnitZ, Vector3.UnitY, Vector2.UnitY, Vector4.One),
                new(Vector3.UnitX, Vector3.UnitY, Vector2.UnitX, Vector4.One),
            ], [0, 1, 2]),
        ]);
        File.WriteAllText(Path.Combine(Content, "Mesh.glb.asset"),
            $"fileId: '{Model}'\nmaterials: ['{Material}']\nbGenerateBLAS: false\n");
        File.WriteAllText(Path.Combine(Content, "Source.world"), $$$"""
            name: Test World
            prefabs:
            - gameObjects: [{name: First, instanceId: "1A000000000000000000", mobilityType: Static}]
              components:
              - typename: Sailor::MeshRendererComponent
                overrideProperties: {model: {fileId: '{{{Model}}}'}}
            - gameObjects: [{name: Second, instanceId: "2A000000000000000000", mobilityType: Static, position: [10, 0, 0, 1]}]
              components:
              - typename: Sailor::MeshRendererComponent
                overrideProperties: {model: {fileId: '{{{Model}}}'}}
            - gameObjects: [{name: Resident, instanceId: "3A000000000000000000", mobilityType: Dynamic}]
              components: []
            """);
    }

    [Fact]
    public void HlodTiersShareWeldedVerticesAndPreserveSeams()
    {
        var a = new WorldChunkGeometry.Vertex(Vector3.One, Vector3.UnitY, Vector2.Zero, Vector4.One);
        var b = a with { Position = a.Position + Vector3.UnitX };
        var c = a with { Position = a.Position + Vector3.UnitZ };
        var seam = a with { Uv = Vector2.One };
        var merged = WorldChunkGeometry.Merge(Material,
        [
            new(Material, [a, b, c], [2, 0, 1]),
            new(Material, [c, b, seam], [0, 1, 2])
        ], Vector3.One);

        Assert.Equal(new uint[] { 0, 1, 2, 0, 2, 3 }, merged.Indices);
        Assert.Equal(4, merged.Vertices.Length);
        Assert.Equal(Vector3.Zero, merged.Vertices[1].Position);
        var far = WorldChunkGeometry.Reduce(merged, .5f, .01f, (indices, vertices, target, _) =>
        {
            Assert.Same(merged.Vertices, vertices);
            Assert.Equal(3, target);
            return [indices[5], indices[3], indices[4]];
        });
        var near = WorldChunkGeometry.Reduce(merged, 1, 0, (indices, _, _, _) => indices);
        Assert.Equal(new uint[] { 0, 1, 2 }, far.Indices);
        Assert.Equal(new[] { merged.Vertices[3], merged.Vertices[0], merged.Vertices[2] }, far.Vertices);
        Assert.Equal(new uint[] { 0, 1, 2, 0, 2, 3 }, near.Indices);
        Assert.Equal(merged.Vertices, near.Vertices);
        Assert.Throws<InvalidDataException>(() =>
            WorldChunkGeometry.Reduce(merged, .5f, .01f, (_, _, _, _) => [0, 1, 4]));
    }

    [Fact]
    public async Task GeneratesLoadableGeometryAndBothProxyTiersWithoutChangingTheSource()
    {
        string source = File.ReadAllText(Path.Combine(Content, "Source.world"));
        var result = await _service.PrepareAsync(Content, null,
            new() { World = "Source.world", Output = "Generated/Chunks", MaxConcurrentLoads = 3, MaxPublicationsPerFrame = 2, PathTracing = true });
        Assert.Equal(source, File.ReadAllText(Path.Combine(Content, "Source.world")));
        Assert.Equal(1, result.Chunks);
        Assert.Equal(2, result.StreamedPrefabs);
        Assert.Equal(1, result.ResidentPrefabs);
        Assert.Equal(2, result.SourceTriangles);
        var manifest = Read(result.Manifest);
        Assert.Equal("1", manifest["version"].ToString());
        Assert.False(manifest.Children.ContainsKey("gridCellSize"));
        Assert.Equal("256", manifest["fullDistance"].ToString());
        Assert.Equal("768", manifest["proxySwitchDistance"].ToString());
        Assert.Equal("1600", manifest["proxyDistance"].ToString());
        Assert.Equal("3", manifest["maxConcurrentLoads"].ToString());
        Assert.Equal("2", manifest["maxPublicationsPerFrame"].ToString());
        var chunk = (YamlMappingNode)((YamlSequenceNode)manifest["chunks"])[0];
        Assert.NotEqual(((YamlMappingNode)chunk["proxy"])["world"], ((YamlMappingNode)chunk["proxyFar"])["world"]);
        var root = Read(result.StreamedWorld);
        Assert.Equal(2, ((YamlSequenceNode)root["prefabs"]).Children.Count);
        Assert.Equal("true", Read("Generated/Chunks/cell-0-0.proxy.hlod.glb.asset")["bGenerateBLAS"].ToString());
        foreach (var file in Directory.GetFiles(Path.Combine(Content, "Generated", "Chunks"), "*.glb"))
        {
            var surface = Assert.Single(WorldChunkGeometry.Read(file, Matrix4x4.Identity, [Material], -1, false, default));
            Assert.Equal(6, surface.Indices.Length);
        }
        using var report = JsonDocument.Parse(File.ReadAllText(Path.Combine(Content, result.Report)));
        Assert.Equal(2, report.RootElement.GetProperty("proxyTriangles").GetInt32());
        await Assert.ThrowsAsync<InvalidOperationException>(() => _service.PrepareAsync(Content, null,
            new() { World = "Source.world", Output = "Generated/Chunks" }));
    }

    [Theory]
    [InlineData(0)]
    [InlineData(3)]
    public async Task GridStreamingUsesPartitionSizeAndOmitsDistanceThresholds(int hysteresis)
    {
        var result = await _service.PrepareAsync(Content, null, new()
        {
            World = "Source.world", UseGridStreaming = true, CellSize = 8, Hysteresis = hysteresis,
            FullDistance = 0, ProxySwitchDistance = 0, ProxyDistance = float.NaN,
            MaxConcurrentLoads = 4, MaxPublicationsPerFrame = 2,
        });
        var manifest = Read(result.Manifest);
        Assert.Equal("1", manifest["version"].ToString());
        Assert.Equal("8", manifest["gridCellSize"].ToString());
        Assert.Equal(hysteresis.ToString(), manifest["hysteresis"].ToString());
        Assert.Equal("4", manifest["maxConcurrentLoads"].ToString());
        Assert.Equal("2", manifest["maxPublicationsPerFrame"].ToString());
        Assert.False(manifest.Children.ContainsKey("fullDistance"));
        Assert.False(manifest.Children.ContainsKey("proxySwitchDistance"));
        Assert.False(manifest.Children.ContainsKey("proxyDistance"));
        var chunks = (YamlSequenceNode)manifest["chunks"];
        Assert.Equal(2, chunks.Children.Count);
        Assert.Equal("cell-1-0", chunks[1]["name"].ToString());
    }

    [Fact]
    public async Task StartupScenePickerKeepsAuthoredWorldsAndSkipsGeneratedCellTiers()
    {
        var source = Path.Combine(Content, "Source.world");
        File.WriteAllText(source, File.ReadAllText(source).Replace("[10, 0, 0, 1]", "[-160, 0, -10, 1]"));
        var result = await _service.PrepareAsync(Content, null,
            new() { World = "Source.world", Output = "Generated/City" });
        Assert.Equal(2, result.Chunks);
        Assert.Equal("Generated/City/Streamed.world", result.StreamedWorld);
        var controller = Read(result.StreamedWorld)["prefabs"][1]["components"][0];
        Assert.Equal("Generated/City/chunks.yaml", controller["overrideProperties"]["manifestPath"].ToString());
        File.Copy(source, Path.Combine(Content, "cell-0-0.full.world"));
        File.Copy(source, Path.Combine(Content, "Generated", "City", "cell-garden.proxy.world"));
        Assert.Equal(["cell-0-0.full.world", "Generated/City/cell-garden.proxy.world", "Generated/City/Streamed.world", "Source.world"],
            WorldChunkPreparationService.ListStartupScenes(Content));
        Assert.True(File.Exists(Path.Combine(Content, "Generated", "City", "cell--2--1.proxyFar.world")));
    }

    [Fact]
    public async Task OnlyIndependentStaticMeshesAreStreamed()
    {
        const string animated = "{84237115-CA1B-4AD1-9AB4-06F518AFF003}";
        File.WriteAllText(Path.Combine(Content, "Animated.gltf"), """{"animations":[{}]}""");
        File.WriteAllText(Path.Combine(Content, "Animated.gltf.asset"), $"fileId: '{animated}'\nmaterials: ['{Material}']\n");
        var world = Read("Source.world");
        var prefabs = (YamlSequenceNode)world["prefabs"];
        void Add(string name, string mobility = "Static", string model = Model, string parent = "4294967295",
            string? flag = null, string? extraComponent = null)
        {
            var obj = new YamlMappingNode { { "name", name }, { "mobilityType", mobility }, { "parentIndex", parent } };
            var components = new YamlSequenceNode(new YamlMappingNode
            {
                { "typename", "Sailor::MeshRendererComponent" },
                { "overrideProperties", new YamlMappingNode { { "model", new YamlMappingNode { { "fileId", model } } } } },
            });
            if (extraComponent != null)
            {
                components.Add(new YamlMappingNode { { "typename", extraComponent } });
            }
            var prefab = new YamlMappingNode { { "gameObjects", new YamlSequenceNode(obj) }, { "components", components } };
            if (flag != null)
            {
                prefab.Add(flag, flag == "fileId" ? Model : "true");
            }
            prefabs.Add(prefab);
        }
        Add("Moving", "Dynamic");
        Add("Fixed", "Stationary");
        Add("Child", parent: "0");
        Add("Animated", model: animated);
        Add("Linked", flag: "fileId");
        Add("Snapshot", flag: "linkedPrefabSnapshot");
        Add("Detached", flag: "detachedFromPrefab");
        Add("Physics", extraComponent: "Sailor::RigidBodyComponent");
        Add("Script", extraComponent: "Game::Controller");
        using (var writer = File.CreateText(Path.Combine(Content, "Source.world")))
        {
            new YamlStream(new YamlDocument(world)).Save(writer, false);
        }
        var result = await _service.PrepareAsync(Content, null,
            new() { World = "Source.world", Output = "Static", ResidentNamePrefixes = ["Sec"] });
        Assert.Equal(1, result.StreamedPrefabs);
        Assert.Equal(11, result.ResidentPrefabs);
        string[] Names(string path) => ((YamlSequenceNode)Read(path)["prefabs"]).Children
            .Select(prefab => prefab["gameObjects"][0]["name"].ToString()).ToArray();
        Assert.Equal(["First"], Names("Static/cell-0-0.full.world"));
        Assert.Equal(["Second", "Resident", "Moving", "Fixed", "Child", "Animated", "Linked", "Snapshot",
            "Detached", "Physics", "Script", "World chunk streaming"], Names(result.StreamedWorld));
    }

    [Fact]
    public async Task InvalidBudgetsDistancesAndOutputPathsAreRejectedBeforeWriting()
    {
        var options = new WorldChunkOptions { World = "Source.world", Output = "Invalid" };
        foreach (var invalid in new[]
        {
            options with { MaxConcurrentLoads = 33 },
            options with { MaxPublicationsPerFrame = 0 },
            options with { ProxyDistance = 768 },
            options with { Hysteresis = 256 },
            options with { UseGridStreaming = true, CellSize = 8, Hysteresis = 4 },
            options with { UseGridStreaming = true, Hysteresis = -1 },
            options with { UseGridStreaming = true, Hysteresis = float.NaN },
            options with { UseGridStreaming = true, CellSize = 0, Hysteresis = 0 },
            options with { UseGridStreaming = true, MaxConcurrentLoads = 0 },
            options with { World = "Missing.world" },
            options with { Output = "../Outside" },
        })
        {
            await Assert.ThrowsAsync<InvalidOperationException>(() => _service.PrepareAsync(Content, null, invalid));
        }
        Assert.False(Directory.Exists(Path.Combine(Content, "Invalid")));
        Assert.False(Directory.Exists(Path.Combine(_root, "Outside")));
    }

    sealed class PreparationProgress : IProgress<WorldChunkProgress>
    {
        public List<double> Fractions { get; } = [];
        public void Report(WorldChunkProgress value) => Fractions.Add(value.Fraction);
    }

    [Fact]
    public async Task PreservedMaterialQueuesUseOriginalInstancesAndReportProgress()
    {
        File.WriteAllText(Path.Combine(Content, "Leaves.mat"), "renderQueue: Masked\n");
        File.WriteAllText(Path.Combine(Content, "Leaves.mat.asset"), $"fileId: '{Material}'\n");
        var progress = new PreparationProgress();
        var result = await _service.PrepareAsync(Content, null,
            new() { World = "Source.world", Output = "Leaves", PreserveRenderQueues = ["Masked"] }, progress);
        Assert.Equal(2, result.FarProxyTriangles);
        Assert.Empty(Directory.GetFiles(Path.Combine(Content, "Leaves"), "*.glb"));
        Assert.Equal(0, progress.Fractions.First());
        Assert.Equal(1, progress.Fractions.Last());
        Assert.Equal(progress.Fractions.Order(), progress.Fractions);
    }

    [Fact]
    public async Task PreservesRepeatedSourceInstancesInBothProxyTiers()
    {
        var result = await _service.PrepareAsync(Content, null,
            new() { World = "Source.world", Output = "Preserved", PreserveInstancingMinCount = 2 });
        Assert.Equal(2, result.ProxyTriangles);
        Assert.Empty(Directory.GetFiles(Path.Combine(Content, "Preserved"), "*.glb"));
        var near = (YamlSequenceNode)Read("Preserved/cell-0-0.proxy.world")["prefabs"];
        var far = (YamlSequenceNode)Read("Preserved/cell-0-0.proxyFar.world")["prefabs"];
        Assert.Equal(2, near.Children.Count);
        Assert.Equal(2, far.Children.Count);
        Assert.NotEqual(near[0].ToString(), far[0].ToString());
    }

    [Fact]
    public async Task CancellationBeforePublicationLeavesNoOutput()
    {
        using var cancellation = new CancellationTokenSource();
        var service = new WorldChunkPreparationService((indices, _, _, _) =>
        {
            cancellation.Cancel();
            return indices;
        });
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => service.PrepareAsync(Content, null,
            new() { World = "Source.world", Output = "Cancelled" }, cancellationToken: cancellation.Token));
        Assert.False(Directory.Exists(Path.Combine(Content, "Cancelled")));
        Assert.Empty(Directory.GetDirectories(_root, ".sailor-world-chunks-*"));
    }

    YamlMappingNode Read(string file)
    {
        var yaml = new YamlStream();
        using var reader = File.OpenText(Path.Combine(Content, file));
        yaml.Load(reader);
        return (YamlMappingNode)yaml.Documents[0].RootNode;
    }

    public void Dispose() => Directory.Delete(_root, recursive: true);
}
