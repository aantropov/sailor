#nullable enable

using System.Text.Json;
using System.Text.Json.Nodes;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;

namespace SailorEditor.Workspace;

internal sealed partial class GameAssets
{
    readonly Dictionary<string, string> _glbs = new(StringComparer.Ordinal);

    sealed record ModelRequest(Guid Id, int Mesh, Guid?[] Overrides, List<string> Materials, string Key);
    readonly Dictionary<Guid, (string Text, Map Data)> _materials = [];
    readonly Dictionary<string, ModelRequest> _requests = [];

    static List<string> MaterialSlots(Asset asset, Guid?[] overrides)
    {
        var materials = Items(asset.Metadata, "materials").Select(item => item.ToString()).ToList();
        for (int slot = 0; slot < overrides.Length; ++slot)
        {
            if (slot >= materials.Count)
            {
                materials.Add("");
            }
            if (overrides[slot] is { } material)
            {
                materials[slot] = material.ToString();
            }
        }
        return materials;
    }

    ModelRequest CollectModel(Map properties)
    {
        var id = Reference(properties, "model") ?? throw new InvalidDataException("A streamed mesh needs a model.");
        var overrides = Items(properties, "overrideMaterials").Select(item => AssetId(item, "overrideMaterials")).ToArray();
        int mesh = Integer(properties, "meshIndex", -1);
        string key = $"{id}/{mesh}/" + string.Join("/", overrides);
        if (_requests.TryGetValue(key, out var request))
        {
            return request;
        }
        var asset = Resolve(id, "Model");
        var materials = MaterialSlots(asset, overrides);
        foreach (var slot in materials)
        {
            if (Guid.TryParse(slot, out var material) && material != Guid.Empty)
            {
                CollectMaterial(material);
            }
        }
        foreach (var node in Items(asset.Metadata, "animations"))
        {
            if (AssetId(node, "animations") is { } clip)
            {
                Resolve(clip, "Animation");
            }
        }
        return _requests[key] = new(id, mesh, overrides, materials, key);
    }

    (string Text, Map Data) CollectMaterial(Guid id)
    {
        if (_materials.TryGetValue(id, out var material))
        {
            return material;
        }
        var path = Resolve(id, "Material").Path;
        var text = File.ReadAllText(path);
        using var reader = new StringReader(text);
        var data = ReadMapping(path, reader);
        if (Reference(data, "shaderUid") is { } shader)
        {
            Resolve(shader, "Shader");
        }
        foreach (var (name, sampler) in Mapping(data, "samplers").Children)
        {
            if (AssetId(sampler, name.ToString()) is { } texture)
            {
                Resolve(texture, "Texture");
            }
        }
        return _materials[id] = (text, data);
    }

    int AddModel(ModelRequest request, bool onDemand = false)
    {
        var (id, mesh, overrides, materials, key) = request;
        var asset = _assets[id];
        if (_modelIds.TryGetValue(key, out int source))
        {
            return source;
        }
        // Mesh selection and material overrides share a single request and upload per FileId.
        int buffer = IncludeGeometry(id, asset, onDemand);
        var bindings = _meshes[buffer].Parts.Select(draw =>
        {
            if (mesh != -1 && draw.MeshIndex != mesh)
            {
                return -1;
            }
            if (draw.Slot >= materials.Count || !Guid.TryParse(materials[draw.Slot], out var material))
            {
                throw new InvalidDataException($"Missing material slot {draw.Slot} in {asset.Path}.");
            }
            var binding = (material, draw.Skinned, -1);
            _materialIds.TryAdd(binding, _materialIds.Count);
            return _materialIds[binding];
        }).ToArray();
        if (bindings.All(i => i < 0))
        {
            throw new InvalidDataException($"Missing mesh {mesh} in {asset.Path}.");
        }
        source = _models.Count;
        _modelIds.Add(key, source);
        _models.Add(new(buffer, mesh, bindings, overrides.Select(value => value?.ToString() ?? "NullFileId").ToArray()));
        return source;
    }

    int IncludeGeometry(Guid id, Asset asset, bool onDemand)
    {
        if (!_geometryIds.TryGetValue(id, out int index))
        {
            index = _meshes.Count;
            _geometryIds.Add(id, index);
            _meshes.Add(ExportModel(id, asset, onDemand));
        }
        return index;
    }

    Mesh ExportModel(Guid id, Asset asset, bool onDemand)
    {
        token.ThrowIfCancellationRequested();
        if (Path.GetExtension(asset.Path).ToLowerInvariant() is not (".gltf" or ".glb"))
        {
            throw new InvalidDataException($"WebGPU requires a glTF or GLB model. {Path.GetFileName(asset.Path)}");
        }
        using var document = WorldChunkGeometry.OpenGltf(asset.Path, out var buffers);
        var root = document.RootElement;
        var file = WriteModelFile(id, asset.Path, root, buffers);
        var parts = new List<Part>();
        bool batch = Bool(asset.Metadata, "bShouldBatchByMaterial", true);
        var lodMeshes = batch ? LodMeshes(root, asset.Path) : [];
        int index = 0;
        foreach (var mesh in root.GetProperty("meshes").EnumerateArray())
        {
            var seen = new HashSet<int>();
            foreach (var primitive in mesh.GetProperty("primitives").EnumerateArray())
            {
                if ((primitive.TryGetProperty("mode", out var mode) && mode.GetInt32() != 4) ||
                    primitive.TryGetProperty("targets", out _) || primitive.TryGetProperty("extensions", out _))
                {
                    throw new InvalidDataException($"Unsupported glTF primitive in {asset.Path}.");
                }
                int material = primitive.TryGetProperty("material", out var slot) ? slot.GetInt32() : -1;
                var attributes = primitive.GetProperty("attributes");
                bool skinned = attributes.TryGetProperty("JOINTS_0", out _);
                if (skinned != attributes.TryGetProperty("WEIGHTS_0", out _))
                {
                    throw new InvalidDataException($"Incomplete skin in {asset.Path}.");
                }
                if (!lodMeshes.Contains(index) && (!batch || seen.Add(material)))
                {
                    parts.Add(new(index, batch ? Math.Max(material, 0) : parts.Count, skinned));
                }
            }
            index++;
        }
        _package.Add(id.ToString(), CatalogAsset("model", asset));
        if (parts.Any(part => part.Skinned))
        {
            if (!root.TryGetProperty("skins", out var skins) || skins.GetArrayLength() == 0)
            {
                throw new InvalidDataException($"Missing glTF skin in {asset.Path}.");
            }
            foreach (var skin in skins.EnumerateArray())
            {
                int bones = skin.GetProperty("joints").GetArrayLength();
                if (bones is < 1 or > ushort.MaxValue || (skin.TryGetProperty("inverseBindMatrices", out var bind) &&
                    root.GetProperty("accessors")[bind.GetInt32()].GetProperty("count").GetInt32() != bones))
                {
                    throw new InvalidDataException("Invalid inverse bind matrices.");
                }
            }
            foreach (var node in Items(asset.Metadata, "animations"))
            {
                if (AssetId(node, "animations") is { } clip)
                {
                    AddClip(clip, onDemand ? asset.Path : null);
                }
            }
        }
        return new(id, file, parts.ToArray());
    }

    // Only chains reachable from the selected scene replace render meshes in the native importer.
    static HashSet<int> LodMeshes(JsonElement root, string path)
    {
        bool UsesLods(string property) => root.TryGetProperty(property, out var names) &&
            names.EnumerateArray().Any(name => name.GetString() == "MSFT_lod");
        if (!UsesLods("extensionsUsed") && !UsesLods("extensionsRequired"))
        {
            return [];
        }

        var nodes = root.GetProperty("nodes");
        int scene = root.TryGetProperty("scene", out var selected) ? selected.GetInt32() : 0;
        if (!root.TryGetProperty("scenes", out var scenes) || (uint)scene >= scenes.GetArrayLength())
        {
            throw new InvalidDataException($"A mesh LOD chain requires an explicit scene in {path}.");
        }
        var pending = new Stack<int>(scenes[scene].GetProperty("nodes").EnumerateArray().Select(i => i.GetInt32()));
        var visited = new HashSet<int>();
        var visible = new HashSet<int>();
        var alternatives = new HashSet<int>();
        while (pending.TryPop(out int index))
        {
            if ((uint)index >= nodes.GetArrayLength() || !visited.Add(index))
            {
                throw new InvalidDataException($"Invalid scene hierarchy in {path}.");
            }
            var node = nodes[index];
            if (node.TryGetProperty("children", out var children))
            {
                foreach (var child in children.EnumerateArray())
                {
                    pending.Push(child.GetInt32());
                }
            }
            if (!node.TryGetProperty("mesh", out var mesh))
            {
                continue;
            }
            visible.Add(mesh.GetInt32());
            if (!node.TryGetProperty("extensions", out var extensions) ||
                !extensions.TryGetProperty("MSFT_lod", out var lod))
            {
                continue;
            }
            if (!lod.TryGetProperty("ids", out var ids) || ids.ValueKind != JsonValueKind.Array ||
                ids.GetArrayLength() is < 1 or > 16)
            {
                throw new InvalidDataException($"Invalid mesh LOD chain in {path}.");
            }
            foreach (var nodeId in ids.EnumerateArray())
            {
                if (nodeId.ValueKind != JsonValueKind.Number || !nodeId.TryGetInt32(out int id) ||
                    (uint)id >= nodes.GetArrayLength() || !nodes[id].TryGetProperty("mesh", out var source) ||
                    (uint)source.GetInt32() >= root.GetProperty("meshes").GetArrayLength() ||
                    !alternatives.Add(source.GetInt32()))
                {
                    throw new InvalidDataException($"Invalid or shared mesh LOD in {path}.");
                }
            }
        }
        if (alternatives.Overlaps(visible))
        {
            throw new InvalidDataException($"A mesh LOD is also visible in the scene in {path}.");
        }
        return alternatives;
    }

    // GLBs pass through unchanged. For JSON glTF, combine its buffers without converting
    // vertex attributes, hierarchy, skin or animation samplers to an engine-specific format.
    string WriteModelFile(Guid id, string path, JsonElement root, List<ReadOnlyMemory<byte>> buffers)
    {
        if (_glbs.TryGetValue(path, out var file))
        {
            return file;
        }
        file = id.ToString("N") + ".glb";
        _glbs.Add(path, file);
        var destination = Path.Combine(output, file);
        if (buffers.Count == 1 && root.GetProperty("buffers").GetArrayLength() == 1 &&
            (!root.TryGetProperty("images", out var images) || images.EnumerateArray().All(image =>
                !image.TryGetProperty("uri", out var uri) || uri.GetString()!.StartsWith("data:", StringComparison.OrdinalIgnoreCase))))
        {
            File.Copy(path, destination);
            return file;
        }

        var directory = Path.GetDirectoryName(path)!;
        var json = JsonObject.Create(root)!;
        var offsets = new List<int>();
        using var binary = new MemoryStream();
        foreach (var source in root.GetProperty("buffers").EnumerateArray())
        {
            var bytes = source.TryGetProperty("uri", out var uri)
                ? WorldChunkGeometry.ReadGltfUri(directory, uri.GetString()) : buffers[offsets.Count];
            offsets.Add(checked((int)binary.Length));
            binary.Write(bytes.Span[..source.GetProperty("byteLength").GetInt32()]);
            while (binary.Length % 4 != 0)
            {
                binary.WriteByte(0);
            }
        }
        foreach (var view in json["bufferViews"]!.AsArray())
        {
            view!["byteOffset"] = checked(offsets[view["buffer"]!.GetValue<int>()] + (view["byteOffset"]?.GetValue<int>() ?? 0));
            view["buffer"] = 0;
        }
        json["buffers"] = new JsonArray(new JsonObject { ["byteLength"] = binary.Length });
        if (json["images"] is JsonArray textures)
        {
            foreach (var texture in textures)
            {
                if (texture!["uri"]?.GetValue<string>() is { } uri && !uri.StartsWith("data:", StringComparison.OrdinalIgnoreCase))
                {
                    var bytes = WorldChunkGeometry.ReadGltfUri(directory, uri);
                    string type = Path.GetExtension(uri).ToLowerInvariant() switch
                    {
                        ".jpg" or ".jpeg" => "jpeg", ".webp" => "webp", _ => "png",
                    };
                    texture["uri"] = $"data:image/{type};base64,{Convert.ToBase64String(bytes.Span)}";
                }
            }
        }
        WorldChunkGeometry.WriteGlb(destination, JsonSerializer.SerializeToUtf8Bytes(json), binary);
        return file;
    }

    // Clips and CPU readers share the GLB with the renderer, even if they are exported first.
    string IncludeModelSource(Guid id, Asset asset, string? onDemandModel = null)
    {
        if (!_glbs.TryGetValue(asset.Path, out var file))
        {
            using var document = WorldChunkGeometry.OpenGltf(asset.Path, out var buffers);
            var modelId = File.Exists(asset.Path + ".asset") ? Reference(Read(asset.Path + ".asset"), "fileId") : null;
            file = WriteModelFile(modelId ?? id, asset.Path, document.RootElement, buffers);
        }
        var path = ContentPath(asset.Path);
        if (!path.EndsWith(".glb", StringComparison.OrdinalIgnoreCase))
        {
            path += ".glb";
        }
        if (asset.Path == onDemandModel)
        {
            _contentFiles.TryAdd(path, new { model = file });
        }
        else
        {
            _contentFiles[path] = file;
        }
        return path;
    }

    void AddClip(Guid id, string? onDemandModel = null)
    {
        if (_package.Children.ContainsKey(id.ToString()))
        {
            return;
        }
        var asset = Resolve(id, "Animation");
        var entry = CatalogAsset("clip", asset);
        entry.Children["path"] = IncludeModelSource(id, asset, onDemandModel);
        _package.Add(id.ToString(), entry);
    }

    void AddAnimator(Map properties)
    {
        if (Reference(properties, "animation") is { } clip)
        {
            Resolve(clip, "Animation");
            _clips.Add(clip);
        }
        if (Reference(properties, "controller") is { } controller && _sources.TryAdd(controller, "controller"))
        {
            Resolve(controller, "AnimationController");
        }
        if (Reference(properties, "animationSet") is { } set && _sources.TryAdd(set, "set"))
        {
            var asset = Resolve(set, "AnimationSet");
            foreach (Map item in Items(Read(asset.Path), "clips"))
            {
                if (Reference(item, "animation") is { } slot)
                {
                    Resolve(slot, "Animation");
                    _clips.Add(slot);
                }
            }
        }
    }
}
