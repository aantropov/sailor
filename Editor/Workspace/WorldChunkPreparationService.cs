#nullable enable

using System.Globalization;
using System.Numerics;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using YamlDotNet.RepresentationModel;
using YamlDotNet.Serialization;
using WorldGeometry = SailorEditor.Workspace.WorldChunkGeometry;

namespace SailorEditor.Workspace;

public sealed record WorldChunkOptions
{
    public string World { get; init; } = "";
    public string Output { get; init; } = "Generated/WorldChunks";
    public string? ReuseFrom { get; init; }
    public float CellSize { get; init; } = 128;
    public float Ratio { get; init; } = .25f;
    public float Error { get; init; } = .002f;
    public float FarRatio { get; init; } = .1f;
    public float FarError { get; init; } = .008f;
    public bool UseGridStreaming { get; init; }
    public float FullDistance { get; init; } = 256;
    public float ProxySwitchDistance { get; init; } = 768;
    public float ProxyDistance { get; init; } = 1600;
    public float Hysteresis { get; init; } = 48;
    public int MaxConcurrentLoads { get; init; } = 2;
    public int MaxPublicationsPerFrame { get; init; } = 1;
    public bool PathTracing { get; init; }
    public int PreserveInstancingMinCount { get; init; }
    public string[] ResidentNamePrefixes { get; init; } = [];
    public string[] PreserveRenderQueues { get; init; } = [];
}

internal sealed record WorldChunkProgress(string Stage, int Completed, int Total, string? Detail = null)
{
    internal double Fraction => Stage switch
    {
        "Partitioning world" => .05 + .4 * Completed / Total,
        "Building HLOD" => .45 + .5 * Completed / Total,
        "Publishing world" => .95,
        "Complete" => 1,
        _ => 0,
    };
}
internal sealed record WorldChunkResult(string StreamedWorld, string Manifest, string Report, int Chunks,
    int StreamedPrefabs, int ResidentPrefabs, long SourceTriangles, long ProxyTriangles, long FarProxyTriangles);

internal sealed class WorldChunkPreparationService(
    Func<uint[], WorldGeometry.Vertex[], int, float, uint[]> simplify)
{
    internal static uint[] SimplifyNative(uint[] indices, WorldGeometry.Vertex[] vertices, int targetIndexCount, float error)
    {
        var output = new uint[indices.Length];
        var pinned = GCHandle.Alloc(vertices, GCHandleType.Pinned);
        try
        {
            nuint count = Protocol.EngineProtocolNative.SailorSimplifyWorldChunk(output, indices, (nuint)indices.Length,
                pinned.AddrOfPinnedObject(), (nuint)vertices.Length, (nuint)targetIndexCount, error);
            return output[..checked((int)count)];
        }
        finally
        {
            pinned.Free();
        }
    }

    static readonly Guid AssetNamespace = new("7cfba947-e89d-4ca5-a117-f262eec28a45");
    static readonly ISerializer Yaml = new SerializerBuilder().DisableAliases().Build();
    static readonly JsonSerializerOptions ReportJson = new(JsonSerializerDefaults.Web) { WriteIndented = true };
    static readonly EnumerationOptions ContentEnumeration = new()
    {
        RecurseSubdirectories = true,
        AttributesToSkip = FileAttributes.ReparsePoint,
    };

    sealed record Model(string Path, string[] Materials, float UnitScale, bool FlipUv, bool Blas, bool Cpu);
    sealed record Instance(YamlMappingNode Prefab, string Model, WorldGeometry.Surface[] Surfaces, string[] Materials)
    {
        internal long Triangles => Surfaces.Sum(p => p.Indices.LongLength / 3);
    }
    sealed class Chunk
    {
        internal Vector3 Min = new(float.PositiveInfinity);
        internal Vector3 Max = new(float.NegativeInfinity);
        internal bool Blas;
        internal bool Cpu;
        internal List<Instance> Instances { get; } = [];
    }
    sealed record Representation(string world, string[] models, string[] materials);
    sealed record ChunkReport(string Name, int Prefabs, long SourceTriangles, long ProxyTriangles, long FarProxyTriangles,
        int MaterialBatches, int PreservedInstances, int PreservedInstanceModels, long PreservedInstanceTriangles,
        long SolidSourceTriangles, long SolidProxyTriangles, long SolidFarProxyTriangles, bool GenerateBLAS, bool KeepCpuBuffers);

    internal static List<string> ListStartupScenes(string content)
    {
        if (!Directory.Exists(content))
        {
            return [];
        }
        var scenes = new List<string>();
        var files = Directory.EnumerateFiles(content, "*.world", ContentEnumeration);
        foreach (var folder in files.GroupBy(Path.GetDirectoryName))
        {
            bool prepared = folder.Any(file => Path.GetFileName(file) == "Streamed.world") &&
                File.Exists(Path.Combine(folder.Key!, "chunks.yaml"));
            foreach (string file in folder)
            {
                if (prepared && Regex.IsMatch(Path.GetFileName(file), @"^cell--?[0-9]+--?[0-9]+\.(full|proxy|proxyFar)\.world$"))
                {
                    continue;
                }
                scenes.Add(Relative(content, file));
            }
        }
        scenes.Sort(StringComparer.OrdinalIgnoreCase);
        return scenes;
    }

    public Task<WorldChunkResult> PrepareAsync(string contentRoot, string? engineContentRoot, WorldChunkOptions options,
        IProgress<WorldChunkProgress>? progress = null, CancellationToken cancellationToken = default) =>
        Task.Run(() => Prepare(contentRoot, engineContentRoot, options, progress, cancellationToken), cancellationToken);

    WorldChunkResult Prepare(string content, string? engineContent, WorldChunkOptions options,
        IProgress<WorldChunkProgress>? progress, CancellationToken cancellationToken)
    {
        Validate(options);
        content = WorkspacePathPolicy.NormalizePhysicalPath(content);
        string worldPath = WorkspacePathPolicy.ResolveOwnedPath(content, options.World, "Source world");
        string output = WorkspacePathPolicy.ResolveOwnedPath(content, options.Output, "Chunk output");
        string prefix = Relative(content, output);
        if (!worldPath.EndsWith(".world", StringComparison.OrdinalIgnoreCase) || !File.Exists(worldPath))
        {
            throw new InvalidOperationException("Select an existing .world asset inside Content.");
        }
        if (prefix == "." || Path.Exists(output))
        {
            throw new InvalidOperationException("Chunk output must be a new directory inside Content.");
        }
        string? reuse = string.IsNullOrWhiteSpace(options.ReuseFrom) ? null :
            WorkspacePathPolicy.ResolveOwnedPath(content, options.ReuseFrom, "Previous preparation");
        if (reuse is not null && !Directory.Exists(reuse))
        {
            throw new InvalidOperationException("Previous preparation directory does not exist.");
        }

        var sourceBytes = File.ReadAllBytes(worldPath);
        var world = LoadMapping(new StringReader(Encoding.UTF8.GetString(sourceBytes).TrimStart('\uFEFF')));
        var prefabs = Sequence(world, "prefabs");
        var models = new Dictionary<string, Model>(StringComparer.OrdinalIgnoreCase);
        var queues = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        progress?.Report(new("Indexing assets", 0, 0));
        foreach (var root in new[] { engineContent, content })
        {
            if (string.IsNullOrEmpty(root) || !Directory.Exists(root))
            {
                continue;
            }
            foreach (string sidecar in Directory.EnumerateFiles(root, "*.asset", ContentEnumeration))
            {
                cancellationToken.ThrowIfCancellationRequested();
                string path = sidecar[..^6];
                string extension = Path.GetExtension(path).ToLowerInvariant();
                if (extension is not (".glb" or ".gltf") &&
                    (extension != ".mat" || options.PreserveRenderQueues.Length == 0))
                {
                    continue;
                }
                if (!File.Exists(path) || !WorkspacePathPolicy.IsInsideRoot(root, path))
                {
                    continue;
                }
                try
                {
                    var metadata = LoadMapping(sidecar);
                    string id = Read(metadata, "fileId");
                    if (!Guid.TryParse(id, out _))
                    {
                        continue;
                    }
                    if (extension == ".mat")
                    {
                        queues[id] = Read(LoadMapping(path), "renderQueue", "Opaque");
                    }
                    else
                    {
                        models[id] = new(path, Strings(metadata, "materials"), Float(metadata, "unitScale", 1),
                            Bool(metadata, "bFlipTexcoordY"), Bool(metadata, "bGenerateBLAS", true),
                            Bool(metadata, "bShouldKeepCpuBuffers"));
                    }
                }
                catch (Exception error) when (error is IOException or YamlDotNet.Core.YamlException or InvalidDataException or FormatException)
                {
                    // Invalid metadata leaves its source instance in the resident world.
                }
            }
        }

        var cells = new SortedDictionary<(int X, int Z), Chunk>();
        var resident = new List<YamlNode>();
        var reasons = new Dictionary<string, int>();
        for (int i = 0; i < prefabs.Children.Count; i++)
        {
            cancellationToken.ThrowIfCancellationRequested();
            if (i % 16 == 0)
            {
                progress?.Report(new("Partitioning world", i, prefabs.Children.Count));
            }
            var prefab = prefabs[i];
            try
            {
                AddInstance((YamlMappingNode)prefab);
            }
            catch (Exception error) when (error is IOException or InvalidDataException or JsonException or
                InvalidOperationException or ArgumentException or KeyNotFoundException or FormatException or
                OverflowException or IndexOutOfRangeException or InvalidCastException)
            {
                resident.Add(prefab);
                reasons[error.Message] = reasons.GetValueOrDefault(error.Message) + 1;
            }
        }
        if (cells.Count == 0)
        {
            throw new InvalidOperationException("No eligible static meshes were found.");
        }

        var frequency = cells.Values.SelectMany(chunk => chunk.Instances).GroupBy(instance => instance.Model,
            StringComparer.OrdinalIgnoreCase).ToDictionary(group => group.Key, group => group.Count(), StringComparer.OrdinalIgnoreCase);
        var chunks = new List<object>();
        var reports = new List<ChunkReport>();
        var allPreservedModels = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        int reusedFiles = 0;
        long reusedBytes = 0;
        int residentCount = resident.Count;
        string staging = Path.Combine(Path.GetDirectoryName(content)!, $".sailor-world-chunks-{Guid.NewGuid():N}");
        Directory.CreateDirectory(staging);
        try
        {
            foreach (var (cell, chunk) in cells)
            {
                cancellationToken.ThrowIfCancellationRequested();
                string name = FormattableString.Invariant($"cell-{cell.X}-{cell.Z}");
                progress?.Report(new("Building HLOD", chunks.Count, cells.Count, name));
                string key = prefix + "/" + name;
                var origin = (chunk.Min + chunk.Max) / 2;
                var kept = chunk.Instances.Where(Preserve).ToArray();
                var keptModels = SortedIds(kept.Select(item => item.Model));
                allPreservedModels.UnionWith(keptModels);
                var keptMaterials = SortedIds(kept.SelectMany(item => item.Materials));
                var near = new List<WorldGeometry.Surface>();
                var far = new List<WorldGeometry.Surface>();
                long original = 0;
                foreach (var group in chunk.Instances.Where(instance => !Preserve(instance)).SelectMany(instance => instance.Surfaces)
                    .GroupBy(part => part.Material).OrderBy(group => group.Key, StringComparer.Ordinal))
                {
                    cancellationToken.ThrowIfCancellationRequested();
                    var merged = WorldGeometry.Merge(group.Key, group.ToArray(), origin);
                    original += merged.Indices.LongLength / 3;
                    near.Add(WorldGeometry.Reduce(merged, options.Ratio, options.Error, simplify));
                    far.Add(WorldGeometry.Reduce(merged, options.FarRatio, options.FarError, simplify));
                }
                bool blas = chunk.Blas || options.PathTracing;
                bool cpu = chunk.Cpu || options.PathTracing;
                var nearTier = Proxy("proxy", near);
                var farTier = Proxy("proxyFar", far);
                var full = new Representation(
                    WriteWorld(staging, name + ".full.world", NewWorld(name + " full", chunk.Instances.Select(i => i.Prefab)), key + "/full-world"),
                    SortedIds(chunk.Instances.Select(i => i.Model)), SortedIds(chunk.Instances.SelectMany(i => i.Materials)));
                chunks.Add(new { name, min = WorldGeometry.AsArray(chunk.Min), max = WorldGeometry.AsArray(chunk.Max), full, proxy = nearTier, proxyFar = farTier });
                long preserved = kept.Sum(i => i.Triangles);
                long nearTriangles = near.Sum(i => i.Indices.LongLength / 3);
                long farTriangles = far.Sum(i => i.Indices.LongLength / 3);
                reports.Add(new(name, chunk.Instances.Count, original + preserved, nearTriangles + preserved, farTriangles + preserved,
                    near.Count, kept.Length, keptModels.Length, preserved, original, nearTriangles, farTriangles, blas, cpu));

                Representation Proxy(string tier, List<WorldGeometry.Surface> parts)
                {
                    var instances = kept.Select((item, index) => CloneWithIds(item.Prefab, key + "/" + tier + "-instance/" +
                        Read((YamlMappingNode)Sequence(item.Prefab, "gameObjects")[0], "instanceId", index.ToString(CultureInfo.InvariantCulture)))).ToList();
                    var modelIds = keptModels.AsEnumerable();
                    var materialIds = keptMaterials.AsEnumerable();
                    if (parts.Count > 0)
                    {
                        string filename = $"{name}.{tier}.hlod.glb";
                        string glb = Path.Combine(staging, filename);
                        WorldGeometry.WriteGlb(glb, parts);
                        if (reuse is not null && TryReuse(Path.Combine(reuse, filename), glb))
                        {
                            reusedFiles++;
                            reusedBytes += new FileInfo(glb).Length;
                        }
                        string model = AssetId(key + "/" + tier + "-model");
                        WriteData(Path.Combine(staging, filename + ".asset"), new
                        {
                            assetInfoType = "Sailor::ModelAssetInfo", fileId = model, filename,
                            bShouldGenerateMaterials = false, bShouldBatchByMaterial = true,
                            bShouldKeepCpuBuffers = cpu, bGenerateBLAS = blas, bGenerateLods = false, unitScale = 1,
                            materials = parts.Select(part => part.Material).ToArray(), animations = (object?)null,
                        });
                        instances.Add(GeneratedPrefab(name + " " + tier + " HLOD", key + "/" + tier + "-object",
                            "Static", WorldGeometry.AsArray(origin), "Sailor::MeshRendererComponent",
                            new YamlMappingNode { { "model", new YamlMappingNode { { "fileId", model }, { "instanceId", "NullInstanceId" } } } }));
                        modelIds = modelIds.Append(model);
                        materialIds = materialIds.Concat(parts.Select(p => p.Material));
                    }
                    string worldId = WriteWorld(staging, $"{name}.{tier}.world",
                        NewWorld(name + " " + tier + " HLOD", instances), key + "/" + tier + "-world");
                    return new(worldId, SortedIds(modelIds), SortedIds(materialIds));
                }
            }
            cancellationToken.ThrowIfCancellationRequested();
            progress?.Report(new("Publishing world", cells.Count, cells.Count));
            resident.Add(GeneratedPrefab("World chunk streaming", prefix + "/controller", "Stationary", [0, 0, 0],
                "Sailor::WorldStreamingComponent", new YamlMappingNode { { "manifestPath", prefix + "/chunks.yaml" } },
                prefix + "/controller-component"));
            world.Children["name"] = Read(world, "name", "World") + " streamed";
            world.Children["prefabs"] = new YamlSequenceNode(resident);
            WriteWorld(staging, "Streamed.world", world, prefix + "/streamed-world");
            WriteData(Path.Combine(staging, "chunks.yaml"), options.UseGridStreaming ? new
            {
                version = 1, gridCellSize = options.CellSize, hysteresis = options.Hysteresis,
                maxConcurrentLoads = options.MaxConcurrentLoads, maxPublicationsPerFrame = options.MaxPublicationsPerFrame, chunks,
            } : new
            {
                version = 1, fullDistance = options.FullDistance, proxySwitchDistance = options.ProxySwitchDistance,
                proxyDistance = options.ProxyDistance, hysteresis = options.Hysteresis, maxConcurrentLoads = options.MaxConcurrentLoads,
                maxPublicationsPerFrame = options.MaxPublicationsPerFrame, chunks,
            });
            long sourceTriangles = reports.Sum(row => row.SourceTriangles);
            long proxyTriangles = reports.Sum(row => row.ProxyTriangles);
            long farProxyTriangles = reports.Sum(row => row.FarProxyTriangles);
            var result = new WorldChunkResult(prefix + "/Streamed.world", prefix + "/chunks.yaml", prefix + "/preparation-report.json",
                chunks.Count, prefabs.Children.Count - residentCount, residentCount, sourceTriangles, proxyTriangles, farProxyTriangles);
            File.WriteAllText(Path.Combine(staging, "preparation-report.json"), JsonSerializer.Serialize(new
            {
                version = 1, source = worldPath, sourceSha256 = Convert.ToHexStringLower(SHA256.HashData(sourceBytes)),
                cellSize = options.CellSize, targetRatio = options.Ratio, relativeError = options.Error,
                sourcePrefabs = prefabs.Children.Count, streamedPrefabs = result.StreamedPrefabs, residentPrefabs = residentCount,
                sourceTriangles, proxyTriangles, farProxyTriangles, farTargetRatio = options.FarRatio, farRelativeError = options.FarError,
                reusedGeometryFiles = reusedFiles, reusedGeometryBytes = reusedBytes, chunks = reports, residentReasons = reasons,
                preserveInstancingMinCount = options.PreserveInstancingMinCount, preserveRenderQueues = options.PreserveRenderQueues,
                preservedInstancePrefabs = reports.Sum(row => row.PreservedInstances),
                preservedInstanceTriangles = reports.Sum(row => row.PreservedInstanceTriangles), preservedInstanceModels = allPreservedModels.Count,
                pureInstanceChunks = reports.Count(row => row.MaterialBatches == 0),
                solidSourceTriangles = reports.Sum(row => row.SolidSourceTriangles),
                solidProxyTriangles = reports.Sum(row => row.SolidProxyTriangles),
                solidFarProxyTriangles = reports.Sum(row => row.SolidFarProxyTriangles),
                proxyTriangleRatio = (double)proxyTriangles / sourceTriangles, farProxyTriangleRatio = (double)farProxyTriangles / sourceTriangles,
            }, ReportJson) + "\n");
            cancellationToken.ThrowIfCancellationRequested();
            Directory.CreateDirectory(Path.GetDirectoryName(output)!);
            Directory.Move(staging, output);
            progress?.Report(new("Complete", cells.Count, cells.Count));
            return result;
        }
        finally
        {
            if (Directory.Exists(staging))
            {
                Directory.Delete(staging, recursive: true);
            }
        }

        bool Preserve(Instance instance) =>
            (options.PreserveInstancingMinCount > 0 && frequency[instance.Model] >= options.PreserveInstancingMinCount) ||
            instance.Surfaces.Any(surface => queues.TryGetValue(surface.Material, out string? queue) && options.PreserveRenderQueues.Contains(queue));

        void AddInstance(YamlMappingNode prefab)
        {
            var objects = Sequence(prefab, "gameObjects");
            var components = Sequence(prefab, "components");
            if (HasReference(Read(prefab, "fileId")) || Bool(prefab, "linkedPrefabSnapshot") ||
                Bool(prefab, "detachedFromPrefab") || objects.Children.Count != 1 || components.Children.Count != 1)
            {
                throw new InvalidDataException("Linked or multi-object prefab remains resident.");
            }
            var obj = (YamlMappingNode)objects[0];
            var component = (YamlMappingNode)components[0];
            if (Read(obj, "mobilityType") != "Static" || Read(obj, "parentIndex", "4294967295") != "4294967295" ||
                Read(component, "typename") != "Sailor::MeshRendererComponent" ||
                options.ResidentNamePrefixes.Any(prefix => Read(obj, "name").StartsWith(prefix, StringComparison.Ordinal)))
            {
                throw new InvalidDataException("Gameplay or nonstatic prefab remains resident.");
            }
            var properties = (YamlMappingNode)component.Children["overrideProperties"];
            string id = Read((YamlMappingNode)properties.Children["model"], "fileId");
            if (!models.TryGetValue(id, out var model))
            {
                throw new InvalidDataException("Missing source model metadata.");
            }
            var overrides = Strings(properties, "overrideMaterials");
            if (model.Materials.Concat(overrides).Any(value => HasReference(value) && !Guid.TryParse(value, out _)))
            {
                throw new InvalidDataException("Invalid source material asset identity.");
            }
            var effective = model.Materials.ToList();
            for (int i = 0; i < overrides.Length; i++)
            {
                if (!HasReference(overrides[i]))
                {
                    continue;
                }
                while (effective.Count <= i)
                {
                    effective.Add(effective.LastOrDefault() ?? overrides[i]);
                }
                effective[i] = overrides[i];
            }
            var transform = WorldGeometry.Transform(Numbers(obj, "position", [0, 0, 0]),
                Numbers(obj, "rotation", [0, 0, 0, 1]), Numbers(obj, "scale", [1, 1, 1]));
            int meshIndex = int.TryParse(Read(properties, "meshIndex"), CultureInfo.InvariantCulture, out int mesh) ? mesh : -1;
            var surfaces = WorldGeometry.Read(model.Path, Matrix4x4.CreateScale(model.UnitScale) * transform,
                effective, meshIndex, model.FlipUv, cancellationToken).ToArray();
            var positions = surfaces.SelectMany(part => part.Vertices).Select(vertex => vertex.Position);
            var minimum = positions.Aggregate(Vector3.Min);
            var maximum = positions.Aggregate(Vector3.Max);
            var size = maximum - minimum;
            if (size.X > options.CellSize * 2 || size.Z > options.CellSize * 2)
            {
                throw new InvalidDataException("Oversized geometry remains resident.");
            }
            var midpoint = (minimum + maximum) / 2;
            var cell = (checked((int)MathF.Floor(midpoint.X / options.CellSize)), checked((int)MathF.Floor(midpoint.Z / options.CellSize)));
            if (!cells.TryGetValue(cell, out var chunk))
            {
                cells.Add(cell, chunk = new());
            }
            chunk.Min = Vector3.Min(chunk.Min, minimum);
            chunk.Max = Vector3.Max(chunk.Max, maximum);
            chunk.Blas |= model.Blas;
            chunk.Cpu |= model.Cpu;
            chunk.Instances.Add(new(prefab, id, surfaces,
                SortedIds(model.Materials.Concat(overrides).Concat(surfaces.Select(part => part.Material)).Where(HasReference))));
        }
    }

    static void Validate(WorldChunkOptions o)
    {
        if (!float.IsFinite(o.CellSize) || o.CellSize <= 0 || !(o.Ratio is > 0 and < 1) ||
            !(o.FarRatio > 0 && o.FarRatio <= o.Ratio) || !(o.Error is > 0 and < 1) || !(o.FarError >= o.Error && o.FarError < 1))
        {
            throw new InvalidOperationException("Cell size and HLOD reduction parameters are invalid.");
        }
        if (o.UseGridStreaming)
        {
            if (!(o.Hysteresis >= 0 && o.Hysteresis < o.CellSize / 2))
            {
                throw new InvalidOperationException("Grid hysteresis must be nonnegative and less than half the cell size.");
            }
        }
        else if (!float.IsFinite(o.ProxyDistance) || !(o.Hysteresis >= 0 && o.FullDistance > o.Hysteresis &&
            o.ProxySwitchDistance > o.FullDistance + o.Hysteresis && o.ProxyDistance > o.ProxySwitchDistance + o.Hysteresis))
        {
            throw new InvalidOperationException("Streaming distances and hysteresis are invalid.");
        }
        if (o.MaxConcurrentLoads is < 1 or > 32 || o.MaxPublicationsPerFrame is < 1 or > 32 ||
            o.PreserveInstancingMinCount < 0 || o.PreserveInstancingMinCount == 1 ||
            o.PreserveRenderQueues.Any(queue => queue is not ("Opaque" or "Masked" or "Transparent")) ||
            o.ResidentNamePrefixes.Any(string.IsNullOrWhiteSpace))
        {
            throw new InvalidOperationException("Streaming budgets or instance preservation settings are invalid.");
        }
    }

    static string Relative(string root, string child) => Path.GetRelativePath(root, child).Replace('\\', '/');
    static bool HasReference(string value) => !string.IsNullOrEmpty(value) && value is not ("NullFileId" or "null" or "~");
    static string[] SortedIds(IEnumerable<string> ids) => ids.Select(id => Guid.Parse(id).ToString("B").ToUpperInvariant())
        .Distinct(StringComparer.Ordinal).Order(StringComparer.Ordinal).ToArray();
    static string AssetId(string key) => Version5(key).ToString("B").ToUpperInvariant();
    static string ObjectId(string key) => Version5(key).ToString("N").ToUpperInvariant()[..20];

    static Guid Version5(string key)
    {
        byte[] bytes = Encoding.UTF8.GetBytes(key);
        byte[] input = new byte[16 + bytes.Length];
        AssetNamespace.TryWriteBytes(input, bigEndian: true, out _);
        bytes.CopyTo(input, 16);
        Span<byte> digest = stackalloc byte[20];
        SHA1.HashData(input, digest);
        digest[6] = (byte)((digest[6] & 15) | 0x50);
        digest[8] = (byte)((digest[8] & 63) | 0x80);
        return new Guid(digest[..16], bigEndian: true);
    }

    static YamlMappingNode LoadMapping(string path)
    {
        using var reader = File.OpenText(path);
        return LoadMapping(reader);
    }
    static YamlMappingNode LoadMapping(TextReader reader)
    {
        var yaml = new YamlStream();
        yaml.Load(reader);
        if (yaml.Documents.Count != 1 || yaml.Documents[0].RootNode is not YamlMappingNode mapping)
        {
            throw new InvalidDataException("Expected one YAML document with a mapping at the root.");
        }
        return mapping;
    }
    static string Read(YamlMappingNode node, string key, string fallback = "") =>
        node.Children.TryGetValue(key, out var value) && value is YamlScalarNode scalar ? scalar.Value ?? fallback : fallback;
    static bool Bool(YamlMappingNode node, string key, bool fallback = false) =>
        bool.TryParse(Read(node, key), out bool value) ? value : fallback;
    static float Float(YamlMappingNode node, string key, float fallback) =>
        float.TryParse(Read(node, key), CultureInfo.InvariantCulture, out float value) ? value : fallback;
    static YamlSequenceNode Sequence(YamlMappingNode node, string key) =>
        node.Children.TryGetValue(key, out var value) && value is YamlSequenceNode list ? list : new();
    static string[] Strings(YamlMappingNode node, string key) =>
        Sequence(node, key).Select(item => (item as YamlScalarNode)?.Value ?? "").ToArray();
    static float[] Numbers(YamlMappingNode node, string key, float[] fallback) =>
        node.Children.ContainsKey(key) ? Strings(node, key).Select(value => float.Parse(value, CultureInfo.InvariantCulture)).ToArray() : fallback;

    static void WriteData(string path, object data) => File.WriteAllText(path, Yaml.Serialize(data));
    static string WriteWorld(string directory, string filename, YamlMappingNode world, string key)
    {
        string path = Path.Combine(directory, filename);
        using (var writer = File.CreateText(path))
        {
            new YamlStream(new YamlDocument(world)).Save(writer, assignAnchors: false);
        }
        string id = AssetId(key);
        WriteData(path + ".asset", new { assetInfoType = "Sailor::WorldPrefabAssetInfo", fileId = id, filename });
        return id;
    }
    static YamlMappingNode NewWorld(string name, IEnumerable<YamlNode> prefabs) =>
        new() { { "name", name }, { "prefabs", new YamlSequenceNode(prefabs) } };

    static YamlMappingNode GeneratedPrefab(string name, string key, string mobility, float[] position,
        string component, YamlMappingNode properties, string? componentKey = null)
    {
        string id = ObjectId(key);
        properties.Add("fileId", "NullFileId");
        properties.Add("instanceId", Version5(componentKey ?? key + "/component").ToString("N").ToUpperInvariant() + "_" + id);
        var obj = new YamlMappingNode
        {
            { "name", name }, { "mobilityType", mobility }, { "position", Vectors(position.Append(1)) },
            { "rotation", Vectors([0, 0, 0, 1]) }, { "scale", Vectors([1, 1, 1, 1]) },
            { "parentIndex", "4294967295" }, { "instanceId", id }, { "components", new YamlSequenceNode("0") },
        };
        var def = new YamlMappingNode { { "typename", component }, { "overrideProperties", properties } };
        return new() { { "gameObjects", new YamlSequenceNode(obj) }, { "components", new YamlSequenceNode(def) } };
    }

    static YamlSequenceNode Vectors(IEnumerable<float> data) =>
        new(data.Select(value => new YamlScalarNode(value.ToString("R", CultureInfo.InvariantCulture))));

    static YamlMappingNode CloneWithIds(YamlMappingNode original, string key)
    {
        var result = new YamlMappingNode(original.Children);
        var obj = new YamlMappingNode(((YamlMappingNode)Sequence(original, "gameObjects")[0]).Children);
        var component = new YamlMappingNode(((YamlMappingNode)Sequence(original, "components")[0]).Children);
        var props = new YamlMappingNode(((YamlMappingNode)component.Children["overrideProperties"]).Children);
        string id = ObjectId(key);
        obj.Children["instanceId"] = id;
        props.Children["instanceId"] = Version5(key + "/component").ToString("N").ToUpperInvariant() + "_" + id;
        component.Children["overrideProperties"] = props;
        result.Children["gameObjects"] = new YamlSequenceNode(obj);
        result.Children["components"] = new YamlSequenceNode(component);
        return result;
    }

    static bool TryReuse(string previous, string output)
    {
        var file = new FileInfo(previous);
        if (!file.Exists || file.LinkTarget is not null || file.Length != new FileInfo(output).Length)
        {
            return false;
        }
        using (var old = File.OpenRead(previous))
        using (var generated = File.OpenRead(output))
        {
            if (!SHA256.HashData(old).AsSpan().SequenceEqual(SHA256.HashData(generated)))
            {
                return false;
            }
        }
        string link = output + ".link";
        bool linked = OperatingSystem.IsWindows() ? CreateHardLink(link, previous, 0) :
            (OperatingSystem.IsMacCatalyst() || OperatingSystem.IsMacOS() ? DarwinLink(previous, link) : UnixLink(previous, link)) == 0;
        if (linked)
        {
            File.Move(link, output, overwrite: true);
        }
        return linked;
    }

    [DllImport("kernel32", EntryPoint = "CreateHardLinkW", ExactSpelling = true, CharSet = CharSet.Unicode)]
    [return: MarshalAs(UnmanagedType.Bool)]
    static extern bool CreateHardLink(string link, string existing, nint security);
    [DllImport("/usr/lib/libSystem.B.dylib", EntryPoint = "link")]
    static extern int DarwinLink([MarshalAs(UnmanagedType.LPUTF8Str)] string existing, [MarshalAs(UnmanagedType.LPUTF8Str)] string link);
    [DllImport("libc", EntryPoint = "link")]
    static extern int UnixLink([MarshalAs(UnmanagedType.LPUTF8Str)] string existing, [MarshalAs(UnmanagedType.LPUTF8Str)] string link);
}
