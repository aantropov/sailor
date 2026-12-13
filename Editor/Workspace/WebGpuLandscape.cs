#nullable enable

using YamlDotNet.RepresentationModel;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;
using Sequence = YamlDotNet.RepresentationModel.YamlSequenceNode;

namespace SailorEditor.Workspace;

internal sealed partial class WebGpuAssets
{
    readonly Sequence _landscapes = new();
    readonly List<int> _terrainMaterials = [];
    readonly List<Sequence> _layers = [];

    void AddLandscape(Map properties, string owner)
    {
        int material = _materialIds.Count;
        var id = Reference(properties, "material") ?? Guid.Empty;
        _materialIds.Add((id, false, _layers.Count), material);
        _layers.Add(Items(properties, "layerTextures"));
        _terrainMaterials.Add(material);
        NormalizeReference(properties, "material");
        var record = new Map { { "owner", owner }, { "material", Number(material) } };
        if (Reference(properties, "heightmapTexture") is { } height)
        {
            record.Add("height", LandscapeMap(height));
        }
        var masks = new Sequence();
        foreach (var mask in Items(properties, "materialMasks").Take(4))
        {
            masks.Add(AssetId(mask, "materialMasks") is { } texture ? LandscapeMap(texture) : new Map());
        }
        record.Add("masks", masks);
        if (Reference(properties, "vegetation") is { } vegetation)
        {
            var path = Resolve(vegetation, "LandscapeVegetation").Path;
            record.Add("vegetation", IncludeFile(ContentPath(path), path));
        }
        var sources = new Sequence();
        foreach (Map profile in Items(properties, "vegetationProfiles"))
        {
            if (Reference(profile, "modelFileId") is not { } model)
            {
                sources.Add(Number(uint.MaxValue));
                continue;
            }
            var renderer = new Map { { "model", model.ToString() }, { "meshIndex", Text(profile, "meshIndex", "-1") } };
            if (Reference(profile, "materialFileId") is { } replacement)
            {
                var slots = Math.Max(1, Items(Resolve(model, "Model").Metadata, "materials").Children.Count);
                renderer.Add("overrideMaterials", new Sequence(Enumerable.Range(0, slots)
                    .Select(_ => (YamlNode)new YamlScalarNode(replacement.ToString()))));
            }
            sources.Add(Number(AddModel(renderer, true)));
        }
        record.Add("sources", sources);
        _landscapes.Add(record);
    }

    Map LandscapeMap(Guid id)
    {
        var asset = Resolve(id, "Texture");
        string format = Text(asset.Metadata, "format");
        bool high = format.StartsWith("R16", StringComparison.Ordinal) || format.Contains("SFLOAT", StringComparison.Ordinal);
        return new Map { { "path", IncludeFile(ContentPath(asset.Path), asset.Path) }, { "float", high ? "true" : "false" } };
    }
}
