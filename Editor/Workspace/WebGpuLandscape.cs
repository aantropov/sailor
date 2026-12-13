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

    void AddLandscape(Map properties)
    {
        int material = _materialIds.Count;
        var id = Reference(properties, "material") ?? Guid.Empty;
        _materialIds.Add((id, false, _layers.Count), material);
        _layers.Add(Items(properties, "layerTextures"));
        _terrainMaterials.Add(material);
        if (id != Guid.Empty && !_package.Children.ContainsKey(id.ToString()))
        {
            _package.Add(id.ToString(), new Map { { "type", "material" } });
        }
        NormalizeReference(properties, "material");
        var record = new Map { { "object", Number(_objectCount) }, { "material", Number(material) } };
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
            using var source = File.OpenRead(Resolve(vegetation, "LandscapeVegetation").Path);
            record.Add("offset", Number(assets.Position));
            record.Add("length", Number(source.Length));
            source.CopyTo(assets);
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
        using var source = File.OpenRead(asset.Path);
        string format = Text(asset.Metadata, "format");
        bool high = format.StartsWith("R16", StringComparison.Ordinal) || format.Contains("SFLOAT", StringComparison.Ordinal);
        var result = new Map { { "length", Number(source.Length) },
            { "float", high ? "true" : "false" }, { "offset", Number(assets.Position) } };
        source.CopyTo(assets);
        return result;
    }
}
