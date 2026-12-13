#nullable enable

using System.Security.Cryptography;
using System.Text;
using SkiaSharp;

namespace SailorEditor.Workspace;

internal sealed partial class WebGpuAssets
{
    sealed record Mip(string File, int Width, int Height);
    readonly Dictionary<string, List<Mip>> _images = [];

    int _textureBudget;
    int _textureHysteresis = 64;

    void ReadTextureBudget()
    {
        int MiB(string key, int fallback) => Get(_profile, key) is { } value ?
            int.Parse(value.ToString(), System.Globalization.CultureInfo.InvariantCulture) : fallback;
        _textureBudget = MiB("textureStreamingBudgetMiB", 0);
        if (_textureBudget is < 0 or > 65536)
        {
            throw new InvalidDataException("textureStreamingBudgetMiB must be in [0, 65536].");
        }
        _textureHysteresis = MiB("textureStreamingHysteresisMiB", _textureBudget is > 0 and <= 64 ? 0 : 64);
        if (_textureHysteresis is < 0 or >= 65536 || _textureBudget > 0 && _textureHysteresis >= _textureBudget)
        {
            throw new InvalidDataException("textureStreamingHysteresisMiB must be below the enabled texture budget.");
        }
    }

    // Each level is independently addressable on an ordinary static HTTP server.
    // Decode once, then halve the previous level until the preview fits in 64 pixels.
    void PrepareMipFiles(Texture texture)
    {
        if (_images.ContainsKey(texture.File))
        {
            return;
        }
        var path = Path.Combine(output, texture.File);
        using var codec = SKCodec.Create(path) ?? throw new InvalidDataException($"Cannot decode {texture.File}.");
        int width = codec.Info.Width, height = codec.Info.Height;
        var levels = _images[texture.File] = [new(texture.File, width, height)];
        if (_textureBudget == 0 || !texture.Mips || Math.Max(width, height) <= 64)
        {
            return;
        }
        var jpeg = Path.GetExtension(path) is ".jpg" or ".jpeg";
        var info = new SKImageInfo(width, height, SKColorType.Rgba8888, SKAlphaType.Unpremul);
        var bitmap = new SKBitmap(info);
        try
        {
            if (codec.GetPixels(info, bitmap.GetPixels()) != SKCodecResult.Success)
            {
                throw new InvalidDataException($"Invalid material texture {texture.File}.");
            }
            while (Math.Max(width, height) > 64)
            {
                token.ThrowIfCancellationRequested();
                width = Math.Max(1, width / 2);
                height = Math.Max(1, height / 2);
                var next = bitmap.Resize(info.WithSize(width, height), SKFilterQuality.Medium) ??
                    throw new InvalidDataException($"Cannot resize {texture.File}.");
                bitmap.Dispose();
                bitmap = next;
                var hash = SHA256.HashData(Encoding.UTF8.GetBytes(texture.File + "/" + Number(levels.Count)));
                var file = Convert.ToHexStringLower(hash.AsSpan(0, 16)) + (jpeg ? ".jpg" : ".png");
                using var encoded = bitmap.Encode(jpeg ? SKEncodedImageFormat.Jpeg : SKEncodedImageFormat.Png, 94);
                using var destination = File.Create(Path.Combine(output, file));
                encoded.SaveTo(destination);
                levels.Add(new(file, width, height));
            }
        }
        finally
        {
            bitmap.Dispose();
        }
    }
}
