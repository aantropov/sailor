#nullable enable

using System.Net;
using System.Net.Sockets;
using System.Text;

namespace SailorEditor.Workspace;

// A build preview is owned by the build window (or CLI process). Only the flat,
// published game files are addressable, even when previewing a directory by hand.
internal sealed class WebGpuPreview : IDisposable
{
    readonly TcpListener _listener;
    readonly CancellationTokenSource _stop = new();
    readonly string _root;
    public Uri Address { get; }

    public WebGpuPreview(string directory)
    {
        _root = Path.GetFullPath(directory);
        if (!File.Exists(Path.Combine(_root, "index.html")) || !File.Exists(Path.Combine(_root, "SailorWeb.wasm")))
        {
            throw new InvalidDataException("Select a WebGPU build containing index.html and SailorWeb.wasm.");
        }
        // CacheStorage is isolated by port. Prefer the same loopback origin across launches.
        var pathHash = System.Security.Cryptography.SHA256.HashData(Encoding.UTF8.GetBytes(_root));
        _listener = new TcpListener(IPAddress.Loopback, 49152 + BitConverter.ToUInt16(pathHash) % 16384);
        try
        {
            _listener.Start();
        }
        catch (SocketException error) when (error.SocketErrorCode is SocketError.AddressAlreadyInUse or SocketError.AccessDenied)
        {
            _listener.Stop();
            _listener = new TcpListener(IPAddress.Loopback, 0);
            _listener.Start();
        }
        Address = new Uri($"http://127.0.0.1:{((IPEndPoint)_listener.LocalEndpoint).Port}/");
        _ = AcceptAsync(_stop.Token);
    }

    public void Dispose()
    {
        if (_stop.IsCancellationRequested)
        {
            return;
        }
        _stop.Cancel();
        _listener.Stop();
        _stop.Dispose();
    }

    async Task AcceptAsync(CancellationToken token)
    {
        try
        {
            while (!token.IsCancellationRequested)
            {
                var client = await _listener.AcceptTcpClientAsync(token).ConfigureAwait(false);
                _ = ServeAsync(client, token);
            }
        }
        catch (Exception) when (token.IsCancellationRequested)
        {
        }
    }

    async Task ServeAsync(TcpClient client, CancellationToken token)
    {
        using var connection = client;
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(token);
        timeout.CancelAfter(TimeSpan.FromSeconds(10));
        try
        {
            var stream = client.GetStream();
            var bytes = new byte[8192];
            var length = 0;
            while (bytes.AsSpan(0, length).IndexOf("\r\n\r\n"u8) < 0)
            {
                if (length == bytes.Length)
                {
                    return;
                }
                var count = await stream.ReadAsync(bytes.AsMemory(length), timeout.Token).ConfigureAwait(false);
                if (count == 0)
                {
                    return;
                }
                length += count;
            }
            var lines = Encoding.ASCII.GetString(bytes, 0, length).Split("\r\n\r\n", 2)[0].Split("\r\n");
            if (lines[0].Split(' ') is not ["GET" or "HEAD", var target, "HTTP/1.1"] ||
                !(lines.Contains("Host: " + Address.Authority, StringComparer.OrdinalIgnoreCase) ||
                  lines.Contains("Host: localhost:" + Address.Port, StringComparer.OrdinalIgnoreCase))) return;

            var path = target.Split('?', 2)[0];
            var name = path == "/" ? "index.html" : path.StartsWith('/') ? path[1..] : "";
            var mime = ContentType(name);
            var file = new FileInfo(Path.Combine(_root, name));
            if (mime == null || !file.Exists || file.LinkTarget != null)
            {
                await stream.WriteAsync("HTTP/1.1 404 Not Found\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"u8.ToArray(), token);
                return;
            }
            await using var source = file.OpenRead();
            var headers = $"HTTP/1.1 200 OK\r\nContent-Type: {mime}\r\nContent-Length: {source.Length}\r\n" +
                "Connection: close\r\nCache-Control: no-store\r\nCross-Origin-Resource-Policy: same-origin\r\nX-Content-Type-Options: nosniff\r\n\r\n";
            await stream.WriteAsync(Encoding.ASCII.GetBytes(headers), token).ConfigureAwait(false);
            if (lines[0].StartsWith("GET ", StringComparison.Ordinal))
            {
                await source.CopyToAsync(stream, token).ConfigureAwait(false);
            }
        }
        catch (Exception error) when (error is OperationCanceledException or IOException or SocketException or
            UnauthorizedAccessException or ArgumentException)
        {
        }
    }

    static string? ContentType(string name) => name switch
    {
        "index.html" => "text/html; charset=utf-8",
        "SailorWeb.mjs" => "text/javascript",
        _ when WebGpuBuild.PlayerFiles.Contains(name) => "text/javascript",
        "SailorWeb.wasm" => "application/wasm",
        "files.json" or "shaders.json" or "hashes.json" => "application/json",
        "scene.world" or "ProjectSettings.yaml" or "assets.yaml" or "ThirdPartyLicenses.txt" => "text/plain; charset=utf-8",
        "Clouds.bin" => "application/octet-stream",
        _ when name.Length > 33 && Guid.TryParseExact(name[..32], "N", out _) => name[32..] switch
        {
            ".world" => "text/plain; charset=utf-8",
            ".glb" => "model/gltf-binary",
            ".data" => "application/octet-stream",
            ".png" => "image/png",
            ".jpg" or ".jpeg" => "image/jpeg",
            ".webp" => "image/webp",
            ".mp3" => "audio/mpeg",
            ".ogg" => "audio/ogg",
            ".wav" => "audio/wav",
            ".m4a" => "audio/mp4",
            _ => null
        },
        _ => null
    };
}
