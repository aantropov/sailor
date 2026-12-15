#nullable enable

using YamlDotNet.RepresentationModel;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;

namespace SailorEditor.Workspace;

internal sealed partial class GameAssets
{
    readonly HashSet<string> _streamRequests = new(StringComparer.Ordinal);

    // Game code can select a model by its content path at run time. Keep the catalog in
    // the package and fetch the GLB only when a renderer first selects it.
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
            AddModel(CollectModel(new Map { { "model", id.ToString() } }), onDemand: true);
        }
    }

    // Process one representation at a time. A city may contain thousands of independent worlds.
    delegate void ChunkWriter(Guid id, Asset asset, Map world, List<ModelRequest> models);

    void CollectStreams(ChunkWriter? publish = null)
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
                CollectChunk(Mapping(chunk, "proxy"), publish);
                CollectChunk(Mapping(chunk, "full"), publish);
                CollectChunk(Mapping(chunk, "proxyFar"), publish);
            }
            report($"Prepared {chunks.Children.Count} world chunks from {relative}.");
        }
    }

    readonly HashSet<Guid> _worlds = [];

    void CollectChunk(Map representation, ChunkWriter? publish)
    {
        // Include the entire dependency list, even slots with no surviving triangles in this HLOD.
        foreach (var item in Items(representation, "materials"))
        {
            var material = AssetId(item, "materials") ?? throw new InvalidDataException("Missing chunk material.");
            CollectMaterial(material);
            _materialIds.TryAdd((material, false, -1), _materialIds.Count);
        }
        var id = Reference(representation, "world") ?? throw new InvalidDataException("Missing chunk world.");
        if (!_worlds.Add(id))
        {
            return;
        }
        var asset = Resolve(id, "WorldPrefab");
        string path = asset.Path;
        var world = Read(path);
        var prefabs = Items(world, "prefabs");
        var models = Items(representation, "models").Select(item => AssetId(item, "models")).ToHashSet();
        var requests = new List<ModelRequest>();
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
                requests.Add(CollectModel(properties));
                NormalizeReference(properties, "model");
            }
        }
        if (requests.Count == 0)
        {
            throw new InvalidDataException($"Empty world chunk {path}.");
        }
        publish?.Invoke(id, asset, world, requests);
    }

    void WriteChunk(Guid id, Asset asset, Map world, List<ModelRequest> models)
    {
        foreach (var model in models)
        {
            int source = AddModel(model);
            if (_meshes[_models[source].Geometry].Parts.Any(part => part.Skinned))
            {
                throw new InvalidDataException($"Skinned models cannot be streamed as static world chunks. {asset.Path}");
            }
        }
        string file = id.ToString("N") + ".world";
        var entry = CatalogAsset("world", asset);
        entry.Add("file", file);
        _package.Add(id.ToString(), entry);
        WriteYaml(Path.Combine(output, file), world);
    }
}
