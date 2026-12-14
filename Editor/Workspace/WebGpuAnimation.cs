#nullable enable

using System.Text.Json;
using YamlDotNet.RepresentationModel;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;

namespace SailorEditor.Workspace;

internal sealed partial class WebGpuAssets
{
    void AddModelAsset(Guid id, Asset model, WorldChunkGeometry.Gltf gltf)
    {
        if (_package.Children.ContainsKey(id.ToString()))
        {
            return;
        }
        var entry = CatalogAsset("model", model);
        _package.Add(id.ToString(), entry);
        if (!gltf.Root.TryGetProperty("skins", out var skins) || skins.GetArrayLength() == 0)
        {
            return;
        }
        entry.Add("skinned", "true");
        IncludeGltf(model.Path, gltf.Root);
        foreach (var node in Items(model.Metadata, "animations"))
        {
            if (AssetId(node, "animations") is { } clip)
            {
                AddClip(clip);
            }
        }
    }

    // Skins and clips use the same glTF source and sidecar indices as the native importers.
    // External buffers keep their glTF-relative paths. Embedded buffers are already in the source.
    void IncludeGltf(string path, JsonElement root, bool includeImages = false)
    {
        IncludeFile(ContentPath(path), path);
        IEnumerable<JsonElement> sources = root.GetProperty("buffers").EnumerateArray();
        if (includeImages && root.TryGetProperty("images", out var images))
        {
            sources = sources.Concat(images.EnumerateArray());
        }
        foreach (var item in sources)
        {
            if (!item.TryGetProperty("uri", out var value) || value.GetString() is not { } uri ||
                uri.StartsWith("data:", StringComparison.OrdinalIgnoreCase))
            {
                continue;
            }
            var source = WorldChunkGeometry.ResolveGltfUri(Path.GetDirectoryName(path)!, uri);
            IncludeFile(ContentPath(source), source);
        }
    }

    void AddClip(Guid id)
    {
        if (_package.Children.ContainsKey(id.ToString()))
        {
            return;
        }
        var asset = Resolve(id, "Animation");
        if (!_contentFiles.ContainsKey(ContentPath(asset.Path)))
        {
            using var source = WorldChunkGeometry.OpenGltf(asset.Path, out _);
            IncludeGltf(asset.Path, source.RootElement);
        }
        _package.Add(id.ToString(), SourceAsset("clip", asset));
    }

    void AddAnimator(Map properties)
    {
        if (Reference(properties, "animation") is { } clip)
        {
            AddClip(clip);
        }
        if (Reference(properties, "controller") is { } controller && !_package.Children.ContainsKey(controller.ToString()))
        {
            _package.Add(controller.ToString(), SourceAsset("controller", Resolve(controller, "AnimationController")));
        }
        if (Reference(properties, "animationSet") is { } set && !_package.Children.ContainsKey(set.ToString()))
        {
            var asset = Resolve(set, "AnimationSet");
            _package.Add(set.ToString(), SourceAsset("set", asset));
            foreach (Map item in Items(Read(asset.Path), "clips"))
            {
                if (Reference(item, "animation") is { } slot)
                {
                    AddClip(slot);
                }
            }
        }
    }
}
