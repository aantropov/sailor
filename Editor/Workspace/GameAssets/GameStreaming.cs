#nullable enable

using YamlDotNet.RepresentationModel;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;

namespace SailorEditor.Workspace;

internal sealed partial class GameAssets
{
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

    void WriteChunk(Map chunk)
    {
        var id = Reference(chunk, "id") ?? throw new InvalidDataException("Missing chunk ID.");
        var asset = Resolve(id, "WorldPrefab");
        foreach (var material in Ids(chunk, "materials"))
        {
            CollectMaterial(material);
            _materialIds.TryAdd((material, false, -1), _materialIds.Count);
        }
        foreach (Map request in Items(chunk, "models"))
        {
            int source = AddModel(CollectModel(request));
            if (_meshes[_models[source].Geometry].Parts.Any(part => part.Skinned))
            {
                throw new InvalidDataException($"Skinned models cannot be streamed as static world chunks. {asset.Path}");
            }
        }
        string file = id.ToString("N") + ".world";
        var entry = CatalogAsset("world", asset);
        entry.Add("file", file);
        _package.Add(id.ToString(), entry);
        File.Copy(asset.Path, Path.Combine(output, file));
    }
}
