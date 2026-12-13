#nullable enable

using System.Security.Cryptography;
using System.Text;
using YamlDotNet.RepresentationModel;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;
using Sequence = YamlDotNet.RepresentationModel.YamlSequenceNode;

namespace SailorEditor.Workspace;

internal sealed partial class WebGpuAssets
{
    sealed record Cell(string File, int[] Sources);
    readonly List<(string Owner, string Path)> _streamRequests = [];
    readonly Sequence _streams = new();
    readonly List<object> _streamFiles = [];
    readonly Dictionary<Guid, Cell> _cells = [];

    static string MeshName(string key) =>
        Convert.ToHexStringLower(SHA256.HashData(Encoding.UTF8.GetBytes(key)).AsSpan(0, 16)) + ".mesh";

    // Game code can select a model by its content path at run time. Keep the catalog in
    // the package and fetch vertex/index buffers only when a renderer first selects it.
    void IncludeRuntimeModels()
    {
        foreach (var (id, asset) in _assets)
        {
            if (Text(asset.Metadata, "assetInfoType") != "Sailor::ModelAssetInfo" ||
                Path.GetExtension(asset.Path).ToLowerInvariant() is not (".glb" or ".gltf") ||
                !WorkspacePathPolicy.IsInsideRoot(content, asset.Path) ||
                asset.Path.EndsWith(".hlod.glb", StringComparison.OrdinalIgnoreCase))
            {
                continue;
            }
            var materials = Items(asset.Metadata, "materials");
            if (materials.Children.Count == 0 || materials.Any(item =>
                !Guid.TryParse(item.ToString(), out var material) || !_assets.ContainsKey(material)))
            {
                continue;
            }
            token.ThrowIfCancellationRequested();
            AddModel(new Map { { "model", id.ToString() } }, true);
        }
    }

    void WriteStreams()
    {
        foreach (var (owner, relative) in _streamRequests)
        {
            var path = WorkspacePathPolicy.ResolveOwnedPath(content, relative, "World chunk manifest");
            var text = File.ReadAllText(path);
            var manifest = ReadMapping(path, new StringReader(text));
            _streams.Add(new Map { { "owner", owner }, { "manifest", text } });
            // Match Sailor::WorldStreaming::EChunkDetail. The engine validates the manifest
            // and selects each detail level with the native hysteresis policy.
            var chunks = new List<Cell?[]>();
            foreach (Map chunk in Items(manifest, "chunks"))
            {
                token.ThrowIfCancellationRequested();
                chunks.Add([null, ExportCell(Mapping(chunk, "proxy")), ExportCell(Mapping(chunk, "full")),
                    ExportCell(Mapping(chunk, "proxyFar"))]);
            }
            _streamFiles.Add(new { chunks, maxConcurrentLoads = Integer(manifest, "maxConcurrentLoads", 2),
                maxPublicationsPerFrame = Integer(manifest, "maxPublicationsPerFrame", 1) });
            report($"WebGPU prepared {chunks.Count} world chunks from {relative}.");
        }
    }

    Cell ExportCell(Map representation)
    {
        var id = Reference(representation, "world") ?? throw new InvalidDataException("Missing chunk world.");
        if (_cells.TryGetValue(id, out var cached))
        {
            return cached;
        }
        var path = Resolve(id, "WorldPrefab").Path;
        var world = Read(path);
        var prefabs = Items(world, "prefabs");
        var models = Items(representation, "models").Select(item => AssetId(item, "models")).ToHashSet();
        var sources = new HashSet<int>();
        foreach (Map prefab in prefabs)
        {
            if (Reference(prefab, "fileId") != null || Items(prefab, "gameObjects").Cast<Map>()
                .Any(obj => Text(obj, "mobilityType") != "Static"))
            {
                throw new InvalidDataException($"World chunks must contain only static objects. {path}");
            }
            foreach (Map component in Items(prefab, "components"))
            {
                var properties = Mapping(component, "overrideProperties");
                if (Text(component, "typename") != "Sailor::MeshRendererComponent" ||
                    !models.Contains(Reference(properties, "model")))
                {
                    throw new InvalidDataException($"Unexpected component or undeclared model in {path}.");
                }
                int source = AddModel(properties, true);
                if (_draws[_models[source].Geometry].Any(draw => draw.IndexOffset != draw.SkinOffset))
                {
                    throw new InvalidDataException($"Skinned models cannot be streamed as static world chunks. {path}");
                }
                sources.Add(source);
                NormalizeReference(properties, "model");
            }
        }
        if (sources.Count == 0)
        {
            throw new InvalidDataException($"Empty world chunk {path}.");
        }
        string file = id.ToString("N") + ".cell";
        using var writer = File.CreateText(Path.Combine(output, file));
        new YamlStream(new YamlDocument(prefabs)).Save(writer, false);
        return _cells[id] = new Cell(file, sources.ToArray());
    }
}
