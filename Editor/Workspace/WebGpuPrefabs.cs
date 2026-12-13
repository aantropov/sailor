#nullable enable

using System.Text;
using YamlDotNet.RepresentationModel;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;
using Sequence = YamlDotNet.RepresentationModel.YamlSequenceNode;

namespace SailorEditor.Workspace;

internal sealed partial class WebGpuAssets
{
    // Gameplay instances keep live identities and hierarchy, but no authoring links.
    // Resolve the current source before collecting models, clips and materials.
    Sequence ExpandPrefabs(Sequence records)
    {
        var reserved = new HashSet<string>(StringComparer.Ordinal);
        foreach (Map record in records)
        {
            reserved.UnionWith(Items(record, "gameObjects").Cast<Map>().Select(obj => Text(obj, "instanceId")));
            reserved.UnionWith(Mapping(record, "instanceIds").Children.Values.Select(node => node.ToString()));
        }

        var result = new Sequence();
        foreach (Map record in records)
        {
            token.ThrowIfCancellationRequested();
            Map prefab = record;
            if (Reference(record, "fileId") is { } id)
            {
                prefab = Read(Resolve(id, "Prefab").Path);
                ExpandInstance(prefab, record, id, reserved);
            }
            else if (Bool(record, "linkedPrefabSnapshot"))
            {
                throw new InvalidDataException("Linked prefab snapshot is missing its source.");
            }
            prefab.Children.Remove("detachedFromPrefab");
            if (Get(record, "parentInstanceId") is { } parent)
            {
                prefab.Children["parentInstanceId"] = parent;
            }
            result.Add(prefab);
        }
        return result;
    }

    static void ExpandInstance(Map source, Map record, Guid file, HashSet<string> reserved)
    {
        var objects = Items(source, "gameObjects");
        var components = Items(source, "components");
        var saved = Mapping(record, "instanceIds").Children.ToDictionary(k => k.Key.ToString(), v => v.Value.ToString());
        var expanded = Items(record, "gameObjects").Cast<Map>().ToArray();
        var seed = saved.Values.Concat(expanded.Select(obj => Text(obj, "instanceId"))).Min(StringComparer.Ordinal);
        if (string.IsNullOrEmpty(seed))
        {
            throw new InvalidDataException($"Missing live instance IDs for prefab {file}.");
        }
        var live = new Dictionary<string, string>();
        foreach (Map obj in objects)
        {
            var key = Text(obj, "instanceId");
            if (!saved.TryGetValue(key, out var value))
            {
                int attempt = 0;
                do
                {
                    value = LinkedId(file, seed, key, attempt++);
                }
                while (!reserved.Add(value));
            }
            live.Add(key, value);
            foreach (var (field, property) in Mapping(Mapping(record, "gameObjectOverrides"), key).Children)
            {
                if (field.ToString() is not ("name" or "mobilityType" or "position" or "rotation" or "scale"))
                {
                    throw new InvalidDataException($"Unsupported linked object override {field}.");
                }
                obj.Children[field] = property;
            }
            obj.Children["instanceId"] = value;
        }

        foreach (Map component in components)
        {
            var properties = Mapping(component, "overrideProperties");
            var delta = Mapping(Mapping(record, "componentOverrides"), Text(properties, "instanceId"));
            if (Text(component, "typename") == Text(delta, "typename"))
            {
                foreach (var (field, property) in Mapping(delta, "overrideProperties").Children)
                {
                    if (field.ToString() is "instanceId" or "fileId")
                    {
                        throw new InvalidDataException("A linked component cannot override its identity.");
                    }
                    properties.Children[field] = property;
                }
            }
            Remap(properties);
        }

        // Children detached from the source are still owned by this instance.
        var indices = objects.Cast<Map>().Select((obj, index) => (Id: Text(obj, "instanceId"), index))
            .ToDictionary(pair => pair.Id, pair => pair.index);
        var supplemental = expanded.Where(obj => !indices.ContainsKey(Text(obj, "instanceId"))).ToArray();
        foreach (var obj in supplemental)
        {
            indices.Add(Text(obj, "instanceId"), objects.Children.Count);
            objects.Add(obj);
        }
        foreach (var obj in supplemental)
        {
            var parent = Integer(obj, "parentIndex", -1);
            if ((uint)parent >= expanded.Length)
            {
                throw new InvalidDataException("A detached linked child needs a valid parent.");
            }
            obj.Children["parentIndex"] = Number(indices[Text(expanded[parent], "instanceId")]);
            var links = new Sequence();
            foreach (var index in Items(obj, "components"))
            {
                links.Add(Number(components.Children.Count));
                components.Add(Items(record, "components")[int.Parse(index.ToString())]);
            }
            obj.Children["components"] = links;
        }

        void Remap(YamlNode node)
        {
            if (node is Map map)
            {
                var id = Text(map, "instanceId");
                int start = id.LastIndexOf('_') + 1;
                if (live.TryGetValue(id[start..], out var target))
                {
                    map.Children["instanceId"] = id[..start] + target;
                }
                foreach (var value in map.Children.Values)
                {
                    Remap(value);
                }
            }
            else if (node is Sequence list)
            {
                foreach (var value in list)
                {
                    Remap(value);
                }
            }
        }
    }

    // InstanceId::GenerateDeterministic, including the collision suffix.
    static string LinkedId(Guid file, string seed, string source, int variant)
    {
        static ulong Hash(ulong hash, string text)
        {
            foreach (byte value in Encoding.UTF8.GetBytes(text))
            {
                hash = unchecked((hash ^ value) * 1099511628211ul);
            }
            return hash;
        }
        var hash = Hash(14695981039346656037ul, $"{file.ToString().ToUpperInvariant()}|{seed}|{source}|{Number(variant)}");
        return $"{hash:X16}{(Hash(hash, "|suffix") & 0xffff):X4}";
    }
}
