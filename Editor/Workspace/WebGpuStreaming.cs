#nullable enable

using System.Security.Cryptography;
using System.Text;
using YamlDotNet.RepresentationModel;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;

namespace SailorEditor.Workspace;

internal sealed partial class WebGpuAssets
{
    readonly HashSet<string> _streamRequests = new(StringComparer.Ordinal);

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
        foreach (string relative in _streamRequests)
        {
            var path = WorkspacePathPolicy.ResolveOwnedPath(content, relative, "World chunk manifest");
            string text = File.ReadAllText(path);
            var chunks = Items(ReadMapping(path, new StringReader(text)), "chunks");
            _contentFiles.TryAdd(ContentPath(path), new { text });
            foreach (Map chunk in chunks)
            {
                token.ThrowIfCancellationRequested();
                ExportChunk(Mapping(chunk, "proxy"));
                ExportChunk(Mapping(chunk, "full"));
                ExportChunk(Mapping(chunk, "proxyFar"));
            }
            report($"WebGPU prepared {chunks.Children.Count} world chunks from {relative}.");
        }
    }

    void ExportChunk(Map representation)
    {
        // Include the entire dependency list, even slots with no surviving triangles in this HLOD.
        foreach (var item in Items(representation, "materials"))
        {
            var material = AssetId(item, "materials") ?? throw new InvalidDataException("Missing chunk material.");
            _materialIds.TryAdd((material, false, -1), _materialIds.Count);
        }
        var id = Reference(representation, "world") ?? throw new InvalidDataException("Missing chunk world.");
        if (_package.Children.ContainsKey(id.ToString()))
        {
            return;
        }
        var asset = Resolve(id, "WorldPrefab");
        string path = asset.Path;
        var world = Read(path);
        var prefabs = Items(world, "prefabs");
        var models = Items(representation, "models").Select(item => AssetId(item, "models")).ToHashSet();
        bool hasGeometry = false;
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
                hasGeometry = true;
                NormalizeReference(properties, "model");
            }
        }
        if (!hasGeometry)
        {
            throw new InvalidDataException($"Empty world chunk {path}.");
        }
        string file = id.ToString("N") + ".world";
        var entry = CatalogAsset("world", asset);
        entry.Add("file", file);
        _package.Add(id.ToString(), entry);
        using var writer = File.CreateText(Path.Combine(output, file));
        new YamlStream(new YamlDocument(world)).Save(writer, false);
    }
}
