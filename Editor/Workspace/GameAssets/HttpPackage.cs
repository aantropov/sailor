#nullable enable

using System.Globalization;
using System.Security.Cryptography;
using System.Text.Json;
using YamlDotNet.RepresentationModel;
using Map = YamlDotNet.RepresentationModel.YamlMappingNode;
using Sequence = YamlDotNet.RepresentationModel.YamlSequenceNode;

namespace SailorEditor.Workspace;

internal sealed partial class GameAssets
{
    public static async Task<bool> ExportHttp(string content, string engineContent, string scene, string output, string jobFile,
        Action<string> report, CancellationToken token, Func<Task> collect, string? workspace = null)
    {
        try
        {
            content = WorkspacePathPolicy.NormalizePhysicalPath(content);
            engineContent = WorkspacePathPolicy.NormalizePhysicalPath(engineContent);
            var exporter = new GameAssets(content, engineContent, report, token, output);
            if (workspace != null)
            {
                var path = WorkspacePathPolicy.ResolveOwnedPath(workspace, "ProjectSettings.yaml", "Graphics profile");
                if (File.Exists(path))
                {
                    var settings = Read(path);
                    var graphics = Mapping(settings, "graphics");
                    var webLimit = Get(Mapping(settings, "webGPU"), "maxResolution");
                    exporter._quality = Text(graphics, "defaultQuality", "High");
                    exporter._presets = Mapping(graphics, "presets");
                    // Camera presets share a single device and texture budget.
                    exporter.ReadTextureBudget(Mapping(exporter._presets, exporter._quality));
                    foreach (Map profile in exporter._presets.Children.Values)
                    {
                        if (webLimit != null)
                        {
                            profile.Children["maxResolution"] = webLimit;
                        }
                        exporter._cloudsDithering |= Bool(profile, "cloudsDithering");
                        exporter._contactShadows |= Float(Mapping(profile, "contactShadows"), "strength", 0) > 0;
                    }
                }
            }
            exporter.Index(content);
            if (!WorkspacePathPolicy.IsSamePath(content, engineContent) && Directory.Exists(engineContent))
            {
                exporter.Index(engineContent);
            }
            exporter.WriteInputs(scene);
            await collect().ConfigureAwait(false);
            var requests = Read(Path.Combine(output, "requests.yaml"));
            foreach (string temporary in new[] { "requests.yaml", "prefabs.yaml", "inputs.json" })
            {
                File.Delete(Path.Combine(output, temporary));
            }
            exporter.ReadRequests(requests);
            exporter.WriteHttpPackage(requests);
            File.WriteAllText(jobFile, JsonSerializer.Serialize(exporter._jobs, JsonSerializerOptions.Web));
            return exporter._clouds != null;
        }
        catch (Exception ex) when (ex is YamlDotNet.Core.YamlException or FormatException or OverflowException
            or IndexOutOfRangeException or KeyNotFoundException or InvalidCastException)
        {
            throw new InvalidDataException($"Invalid game asset in {scene}. {ex.Message}", ex);
        }
    }

    // Preserve engine paths in the virtual filesystem. Only opaque, flat names are served over HTTP.
    string IncludeFile(string relative, string path)
    {
        token.ThrowIfCancellationRequested();
        if (!_contentFiles.ContainsKey(relative))
        {
            using var source = File.OpenRead(path);
            string file = Convert.ToHexString(SHA256.HashData(source).AsSpan(0, 16)) + ".data";
            string destination = Path.Combine(output, file);
            if (!File.Exists(destination))
            {
                source.Position = 0;
                using var copy = File.Create(destination);
                source.CopyTo(copy);
            }
            _contentFiles.Add(relative, file);
        }
        return relative;
    }

    Map CatalogAsset(string type, Asset asset) => new()
    {
        { "type", type }, { "metadata", asset.Metadata }, { "path", ContentPath(asset.Path) }
    };

    Map SourceAsset(string type, Asset asset)
    {
        IncludeFile(ContentPath(asset.Path), asset.Path);
        return CatalogAsset(type, asset);
    }

    void WriteHttpPackage(Map requests)
    {
        if (!_hasCamera)
        {
            throw new InvalidDataException("The startup scene needs a game camera.");
        }
        string name = Text(requests, "name", "Sailor");
        foreach (var (id, panorama) in _cpuTextures)
        {
            IncludeCpuTexture(id, panorama);
        }
        foreach (var clip in _clips)
        {
            AddClip(clip);
        }
        foreach (var (id, type) in _sources)
        {
            var asset = _assets[id];
            if (type == "audio" && Path.GetExtension(asset.Path).ToLowerInvariant() is not (".wav" or ".mp3" or ".flac"))
            {
                throw new InvalidDataException("Unsupported audio clip " + ContentPath(asset.Path));
            }
            _package.Add(id.ToString(), SourceAsset(type, asset));
        }
        foreach (Map renderer in Items(requests, "models"))
        {
            AddModel(CollectModel(renderer));
        }
        foreach (Map terrain in Items(requests, "landscapes"))
        {
            WriteLandscape(terrain);
        }
        foreach (Map chunk in Items(requests, "chunks"))
        {
            WriteChunk(chunk);
        }
        IncludeRuntimeModels();
        var materials = _materialIds.OrderBy(pair => pair.Value)
            .Select(pair => Material(pair.Key.Id, pair.Key.Skinned, pair.Key.Landscape, _particleMaterials.Contains(pair.Value))).ToArray();
        if (_clouds != null)
        {
            IncludeFile("StarsColor.yaml", Find("StarsColor.yaml"));
            IncludeFile("BSC5", Find("BSC5"));
        }
        foreach (var file in _particleFiles)
        {
            IncludeFile(file, Find(file));
        }
        var options = new EnumerationOptions { RecurseSubdirectories = true, AttributesToSkip = FileAttributes.ReparsePoint };
        foreach (var path in Directory.EnumerateFiles(content, "*", options).Order(StringComparer.Ordinal))
        {
            var relative = Path.GetRelativePath(content, path).Replace('\\', '/');
            if (_particleFiles.Contains(relative) || !relative.StartsWith("StreamingAssets/", StringComparison.Ordinal) &&
                (!relative.EndsWith(".bin", StringComparison.OrdinalIgnoreCase) || File.Exists(Path.ChangeExtension(path, ".gltf"))))
            {
                continue;
            }
            IncludeFile(relative, path);
        }
        IncludeRendererShaders();
        var shaders = new Map();
        foreach (var (path, source) in _shaders)
        {
            // Program permutations share one ShaderAsset. GLSL stays in the build inputs.
            var metadata = new Map(source.Children.Where(field =>
                !field.Key.ToString().StartsWith("glsl", StringComparison.Ordinal)));
            if (_generatedDepth.Contains(path))
            {
                // The compiler derives this permutation for custom depth passes.
                metadata.Children["defines"] = new Sequence(Items(source, "defines").Children) { "DEPTH_ONLY" };
            }
            shaders.Add(ContentPath(path), metadata);
        }
        // Repacking or reordering resources must leave the world and its FileIds intact.
        WriteYaml(Path.Combine(output, "assets.yaml"), new Map
        {
            { "version", "1" }, { "assets", _package }, { "shaders", shaders },
            { "landscapes", _landscapes },
            { "graphics", new Map { { "defaultQuality", _quality }, { "presets", _presets } } }
        });

        var manifest = new
        {
            name, objects = _objectCount, meshes = _meshes, models = _models, materials, files = _contentFiles,
            images = _images, terrainMaterials = _terrainMaterials,
            sky = _clouds, graphSamplers = _graphSamplers, sceneDepth = _sceneDepth
        };
        File.WriteAllText(Path.Combine(output, "game.json"), JsonSerializer.Serialize(manifest, JsonSerializerOptions.Web));
        report($"WebGPU prepared {_objectCount} objects, {_meshes.Count} models and {materials.Length} materials.");
    }

    void AddTarget(Guid id)
    {
        if (_package.Children.ContainsKey(id.ToString()))
        {
            return;
        }
        var asset = Resolve(id, "Texture");
        if (!asset.Path.EndsWith(".rendertexture", StringComparison.OrdinalIgnoreCase))
        {
            throw new InvalidDataException($"Camera output {id} must be a render texture.");
        }
        var entry = CatalogAsset("target", asset);
        entry.Add("descriptor", Read(asset.Path));
        _package.Add(id.ToString(), entry);
    }

    void IncludeCpuTexture(Guid id, bool panorama = false)
    {
        var asset = Resolve(id, "Texture");
        var entry = CatalogAsset(panorama ? "panorama" : "texture", asset);
        entry.Children["path"] = Integer(asset.Metadata, "glbTextureIndex", -1) >= 0
            ? IncludeModelSource(id, asset)
            : IncludeFile(ContentPath(asset.Path), asset.Path);
        _package.Children[id.ToString()] = entry;
    }

    Texture ReadTexture(Guid id)
    {
        var asset = Resolve(id, "Texture");
        if (asset.Path.EndsWith(".rendertexture", StringComparison.OrdinalIgnoreCase))
        {
            AddTarget(id);
            return new(ContentPath(asset.Path), false, false, false, false, true, id);
        }
        if (Bool(asset.Metadata, "bShouldKeepCpuBuffers", false))
        {
            IncludeCpuTexture(id);
        }
        else if (!_package.Children.ContainsKey(id.ToString()))
        {
            _package.Add(id.ToString(), CatalogAsset("texture", asset));
        }
        var meta = asset.Metadata;
        return new(CopyImage(id), Text(meta, "format", "R8G8B8A8_SRGB").Contains("SRGB", StringComparison.OrdinalIgnoreCase),
            Bool(meta, "bShouldGenerateMips", true), Text(meta, "clamping", "Repeat") == "Repeat", Text(meta, "filtration") == "Nearest", FileId: id);
    }

    string CopyImage(Guid id)
    {
        if (_files.TryGetValue(id, out var file))
        {
            return file;
        }
        var asset = Resolve(id, "Texture");
        var extension = Path.GetExtension(asset.Path).ToLowerInvariant();
        ReadOnlyMemory<byte> bytes;
        int texture = Integer(asset.Metadata, "glbTextureIndex", -1);
        if (texture >= 0)
        {
            bytes = ReadEmbeddedImage(asset.Path, texture);
            extension = bytes.Span.StartsWith(new byte[] { 0x89, 0x50, 0x4e, 0x47 }) ? ".png" :
                bytes.Span.StartsWith(new byte[] { 0xff, 0xd8 }) ? ".jpg" : "";
        }
        else
        {
            bytes = File.ReadAllBytes(asset.Path);
        }
        if (extension is not (".jpg" or ".jpeg" or ".png" or ".webp"))
        {
            throw new InvalidDataException("Unsupported browser image format in " + Path.GetFileName(asset.Path));
        }
        file = id.ToString("N") + extension;
        File.WriteAllBytes(Path.Combine(output, file), bytes.Span);
        _files.Add(id, file);
        return file;
    }

    static ReadOnlyMemory<byte> ReadEmbeddedImage(string path, int texture)
    {
        using var document = WorldChunkGeometry.OpenGltf(path, out var buffers);
        var root = document.RootElement;
        var image = root.GetProperty("images")[root.GetProperty("textures")[texture].GetProperty("source").GetInt32()];
        var directory = Path.GetDirectoryName(path)!;
        if (image.TryGetProperty("uri", out var uri))
        {
            return WorldChunkGeometry.ReadGltfUri(directory, uri.GetString());
        }
        var view = root.GetProperty("bufferViews")[image.GetProperty("bufferView").GetInt32()];
        int buffer = view.GetProperty("buffer").GetInt32();
        var bytes = buffer < buffers.Count ? buffers[buffer] :
            WorldChunkGeometry.ReadGltfUri(directory, root.GetProperty("buffers")[buffer].GetProperty("uri").GetString());
        return bytes.Slice(view.TryGetProperty("byteOffset", out var offset) ? offset.GetInt32() : 0, view.GetProperty("byteLength").GetInt32());
    }
}
