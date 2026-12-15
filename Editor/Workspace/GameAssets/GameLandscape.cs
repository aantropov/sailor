#nullable enable

using YamlDotNet.RepresentationModel;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;
using Sequence = YamlDotNet.RepresentationModel.YamlSequenceNode;

namespace SailorEditor.Workspace;

internal sealed partial class GameAssets
{
    readonly Sequence _landscapes = new();
    readonly List<int> _terrainMaterials = [];
    readonly List<Sequence> _layers = [];

    readonly List<(string Owner, Guid Material, Sequence Layers, string? Vegetation, List<ModelRequest?> Models)> _terrain = [];

    void AddLandscape(Map properties, string owner)
    {
        var id = Reference(properties, "material") ?? Guid.Empty;
        if (id != Guid.Empty)
        {
            CollectMaterial(id);
        }
        var layers = Items(properties, "layerTextures");
        foreach (var layer in layers.Take(4))
        {
            if (AssetId(layer, "layerTextures") is { } texture)
            {
                Resolve(texture, "Texture");
            }
        }
        NormalizeReference(properties, "material");
        string? vegetationPath = null;
        if (Reference(properties, "heightmapTexture") is { } height)
        {
            CollectTexture(height);
        }
        foreach (var mask in Items(properties, "materialMasks").Take(4))
        {
            if (AssetId(mask, "materialMasks") is { } texture)
            {
                CollectTexture(texture);
            }
        }
        if (Reference(properties, "vegetation") is { } vegetation)
        {
            vegetationPath = Resolve(vegetation, "LandscapeVegetation").Path;
        }
        var models = new List<ModelRequest?>();
        foreach (Map profile in Items(properties, "vegetationProfiles"))
        {
            if (Reference(profile, "modelFileId") is not { } model)
            {
                models.Add(null);
                continue;
            }
            var renderer = new Map { { "model", model.ToString() }, { "meshIndex", Text(profile, "meshIndex", "-1") } };
            if (Reference(profile, "materialFileId") is { } replacement)
            {
                var slots = Math.Max(1, Items(Resolve(model, "Model").Metadata, "materials").Children.Count);
                renderer.Add("overrideMaterials", new Sequence(Enumerable.Range(0, slots)
                    .Select(_ => (YamlNode)new YamlScalarNode(replacement.ToString()))));
            }
            models.Add(CollectModel(renderer));
        }
        _terrain.Add((owner, id, layers, vegetationPath, models));
    }

    void WriteLandscapes()
    {
        foreach (var terrain in _terrain)
        {
            int material = _materialIds.Count;
            _materialIds.Add((terrain.Material, false, _layers.Count), material);
            _layers.Add(terrain.Layers);
            _terrainMaterials.Add(material);
            var record = new Map { { "owner", terrain.Owner }, { "material", Number(material) } };
            if (terrain.Vegetation is { } path)
            {
                record.Add("vegetation", IncludeFile(ContentPath(path), path));
            }
            var sources = new Sequence();
            foreach (var renderer in terrain.Models)
            {
                sources.Add(renderer == null ? Number(uint.MaxValue) : Number(AddModel(renderer)));
            }
            record.Add("sources", sources);
            _landscapes.Add(record);
        }
    }
}
