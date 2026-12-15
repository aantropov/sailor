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

    void WriteLandscape(Map request)
    {
        var material = Reference(request, "material") ?? Guid.Empty;
        var index = _materialIds.Count;
        _materialIds.Add((material, false, _layers.Count), index);
        _layers.Add(Items(request, "layers"));
        _terrainMaterials.Add(index);
        var record = new Map { { "owner", Text(request, "owner") }, { "material", Number(index) } };
        if (Reference(request, "vegetation") is { } id)
        {
            string path = Resolve(id, "LandscapeVegetation").Path;
            record.Add("vegetation", IncludeFile(ContentPath(path), path));
        }
        var sources = new Sequence();
        foreach (Map binding in Items(request, "bindings"))
        {
            if (Reference(binding, "model") is not { } model)
            {
                sources.Add(Number(uint.MaxValue));
                continue;
            }
            if (Reference(binding, "material") is { } replacement)
            {
                var slots = Math.Max(1, Items(Resolve(model, "Model").Metadata, "materials").Children.Count);
                binding.Add("overrideMaterials", new Sequence(Enumerable.Range(0, slots)
                    .Select(_ => (YamlNode)new YamlScalarNode(replacement.ToString()))));
            }
            sources.Add(Number(AddModel(CollectModel(binding))));
        }
        record.Add("sources", sources);
        _landscapes.Add(record);
    }
}
