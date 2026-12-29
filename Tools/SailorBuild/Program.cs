using System.Diagnostics;
using SailorEditor.Workspace;

if (args.Length == 0 || args.Contains("--help"))
{
    Console.WriteLine("SailorBuild --engine SOURCE_OR_SDK --workspace PROJECT --output NEW_DIRECTORY\n" +
        "  [--configuration Debug|Release] [--platform Windows|Linux|MacOS|iOS|WebGPU]\n" +
        "  [--assets Folders|Zip] [--compression Stored|Fastest|Balanced|Smallest]\n" +
        "  [--initial-cache|--no-initial-cache] [--engine-build-dir DIRECTORY]\n" +
        "  [--startup-scene CONTENT_RELATIVE.world] [--toolchain FILE] [--run]\n" +
        "  [--no-build-runtime] [--save-settings] [--cmake EXECUTABLE]\n" +
        "  For iOS, provide a Sailor checkout and a startup scene. --run opens the generated Xcode project.\n" +
        "  Configure iPhone packaging and controls in Platforms/iOS/Player.plist.\n" +
        "SailorBuild --preview WEBGPU_DIRECTORY [--run]\n" +
        "  Serve a WebGPU build on localhost until Ctrl+C. --run opens the browser.\n" +
        "Omitted packaging options come from the project's version-1 BuildSettings.json.");
    return args.Length == 0 ? 1 : 0;
}
using var cancellation = new CancellationTokenSource();
Console.CancelKeyPress += (_, eventArgs) =>
{
    eventArgs.Cancel = true;
    cancellation.Cancel();
};
try
{
    var values = new Dictionary<string, string>(StringComparer.Ordinal);
    var switches = new HashSet<string>(StringComparer.Ordinal);
    var flags = new[] { "--initial-cache", "--no-initial-cache", "--no-build-runtime", "--save-settings", "--run" };
    var options = new[] { "--engine", "--workspace", "--output", "--configuration", "--platform", "--assets", "--compression", "--engine-build-dir", "--cmake", "--startup-scene", "--toolchain", "--preview" };
    for (var index = 0; index < args.Length; ++index)
    {
        var name = args[index];
        if (flags.Contains(name) && switches.Add(name))
        {
            continue;
        }
        if (!options.Contains(name) || index + 1 >= args.Length || !values.TryAdd(name, args[++index]))
        {
            throw new ArgumentException("Unknown, repeated or incomplete option: " + name);
        }
    }
    if (values.TryGetValue("--preview", out var directory))
    {
        if (values.Count != 1 || switches.Any(value => value != "--run"))
        {
            throw new ArgumentException("Use --preview WEBGPU_DIRECTORY with optional --run.");
        }
        return await PreviewAsync(directory, switches.Contains("--run"));
    }
    if (switches.Contains("--initial-cache") && switches.Contains("--no-initial-cache"))
    {
        throw new ArgumentException("Choose one initial-cache option.");
    }
    var workspace = Path.GetFullPath(values.GetValueOrDefault("--workspace", "."));
    var engine = Path.GetFullPath(values.GetValueOrDefault("--engine") ?? throw new ArgumentException("--engine is required."));
    var settings = GameBuildSettingsStore.Load(workspace);
    var platform = Parse<GameBuildPlatform>("--platform", GameBuildSettings.HostPlatform);
    var packaging = settings.Platforms[platform];
    var output = values.GetValueOrDefault("--output", packaging.OutputDirectory);
    if (string.IsNullOrWhiteSpace(output))
    {
        throw new ArgumentException("--output is required unless saved in BuildSettings.json.");
    }
    output = Path.GetFullPath(output, workspace);
    packaging = packaging with
    {
        Assets = Parse("--assets", packaging.Assets),
        Compression = Parse("--compression", packaging.Compression),
        IncludeInitialCache = switches.Contains("--initial-cache") || (!switches.Contains("--no-initial-cache") && packaging.IncludeInitialCache),
        OutputDirectory = output,
        ToolchainFile = values.GetValueOrDefault("--toolchain", packaging.ToolchainFile),
        EngineBuildDirectory = values.GetValueOrDefault("--engine-build-dir", packaging.EngineBuildDirectory)
    };
    settings = settings with { Configuration = values.GetValueOrDefault("--configuration", settings.Configuration),
        StartupScene = values.GetValueOrDefault("--startup-scene", settings.StartupScene) };
    settings.Platforms[platform] = packaging;
    settings.Validate();
    if (switches.Contains("--save-settings"))
    {
        GameBuildSettingsStore.Save(workspace, settings);
    }
    var request = new GameBuildRequest(workspace, engine, output, settings.Configuration, platform, packaging)
    {
        EngineBuildDirectory = values.GetValueOrDefault("--engine-build-dir"),
        CMakeExecutable = values.GetValueOrDefault("--cmake", GameBuildEnvironment.CMakeExecutable),
        StartupScene = settings.StartupScene,
        BuildRuntime = !switches.Contains("--no-build-runtime")
    };
    var result = await new GameBuildService(new WorkspaceProcessRunner()).BuildAsync(request,
        new ConsoleProgress(), cancellation.Token);
    if (!result.Succeeded)
    {
        Console.Error.WriteLine(result.Error);
        return 1;
    }
    if (switches.Contains("--run"))
    {
        if (platform == GameBuildPlatform.WebGPU)
        {
            return await PreviewAsync(result.OutputDirectory, true);
        }
        Console.WriteLine("Game running: PID " + GameBuildService.Run(result));
    }
    return 0;

    T Parse<T>(string option, T fallback) where T : struct, Enum
    {
        if (!values.TryGetValue(option, out var text))
        {
            return fallback;
        }
        if (!Enum.GetNames<T>().Contains(text, StringComparer.OrdinalIgnoreCase) ||
            !Enum.TryParse<T>(text, ignoreCase: true, out var parsed))
        {
            throw new ArgumentException("Invalid value for " + option + ": " + text);
        }
        return parsed;
    }
}
catch (OperationCanceledException)
{
    Console.Error.WriteLine("Game export cancelled.");
    return 130;
}
catch (Exception error) when (error is IOException or InvalidDataException or ArgumentException or InvalidOperationException or
    System.ComponentModel.Win32Exception or System.Text.Json.JsonException or System.Net.Sockets.SocketException)
{
    Console.Error.WriteLine(error.Message);
    return 1;
}

async Task<int> PreviewAsync(string directory, bool open)
{
    using var preview = new WebGpuPreview(directory);
    Console.WriteLine($"WebGPU preview at {preview.Address} (Ctrl+C to stop)");
    if (open)
    {
        try
        {
            Process.Start(new ProcessStartInfo(preview.Address.AbsoluteUri) { UseShellExecute = true })?.Dispose();
        }
        catch (Exception error) when (error is System.ComponentModel.Win32Exception or InvalidOperationException)
        {
            Console.Error.WriteLine("Open the preview URL in your browser. " + error.Message);
        }
    }
    await Task.Delay(Timeout.InfiniteTimeSpan, cancellation.Token).ConfigureAwait(ConfigureAwaitOptions.SuppressThrowing);
    return 0;
}

sealed class ConsoleProgress : IProgress<string>
{
    public void Report(string value) => Console.WriteLine(value);
}
