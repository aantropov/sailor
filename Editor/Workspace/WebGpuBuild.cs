#nullable enable

using System.Security.Cryptography;
using System.Text;

namespace SailorEditor.Workspace;

internal static class WebGpuBuild
{
    const string Toolchain = "cmake/Modules/Platform/Emscripten.cmake";
    internal static readonly string[] PlayerFiles = ["index.html", "Player.mjs", "Assets.mjs", "Cache.mjs", "Controls.mjs"];

    public static bool HasSources(string? engine) =>
        !string.IsNullOrWhiteSpace(engine) && File.Exists(Path.Combine(engine, "CMake", "SailorWeb.cmake"));

    static string ToolchainPath(string workspace, string path)
    {
        if (!string.IsNullOrWhiteSpace(path))
        {
            return Path.GetFullPath(path, workspace);
        }
        var sdk = Environment.GetEnvironmentVariable("EMSDK") ??
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".sailor", "Tools", "emsdk");
        var root = Environment.GetEnvironmentVariable("EMSCRIPTEN_ROOT") ?? Path.Combine(sdk, "upstream", "emscripten");
        return Path.GetFullPath(Path.Combine(root, Toolchain));
    }

    public static GameBuildCapability CheckToolchain(string workspace, string path)
    {
        var toolchain = ToolchainPath(workspace, path);
        if (!File.Exists(toolchain) || !Path.GetFileName(toolchain).Equals("Emscripten.cmake", StringComparison.OrdinalIgnoreCase) ||
            !File.Exists(Path.Combine(EmscriptenRoot(toolchain), OperatingSystem.IsWindows() ? "emcc.bat" : "emcc")))
        {
            return new(false, "Install and activate emsdk. Set EMSDK or select Emscripten.cmake under Advanced.", []);
        }
        if (GameBuildEnvironment.FindExecutable("ninja") is null)
        {
            return new(false, "Install Ninja to build WebGPU projects.", []);
        }
        return new(true, "WebGPU · Emscripten + Ninja · requires engine sources and a scene with a game camera.", []);
    }

    static string EmscriptenRoot(string toolchain) => Path.GetFullPath(Path.Combine(Path.GetDirectoryName(toolchain)!, "../../.."));

    static Dictionary<string, string> BuildEnvironment(string toolchain)
    {
        var root = EmscriptenRoot(toolchain);
        var sdk = Path.GetFullPath(Path.Combine(root, "../.."));
        var environment = new Dictionary<string, string> { ["EMSCRIPTEN_ROOT"] = root, ["EMSDK"] = sdk };
        var folders = new List<string> { root, Path.GetDirectoryName(GameBuildEnvironment.FindExecutable("ninja")!)! };
        // Editor launches from Finder do not inherit emsdk_env.sh or the shell's PATH.
        foreach (var (name, file) in new[] { ("python", OperatingSystem.IsWindows() ? "python.exe" : "bin/python3"),
                     ("node", OperatingSystem.IsWindows() ? "bin/node.exe" : "bin/node") })
        {
            var directory = Path.Combine(sdk, name);
            if (Directory.Exists(directory) && Directory.EnumerateDirectories(directory).OrderDescending()
                .Select(version => Path.Combine(version, file)).FirstOrDefault(File.Exists) is { } executable)
            {
                folders.Add(Path.GetDirectoryName(executable)!);
                environment["EMSDK_" + name.ToUpperInvariant()] = executable;
            }
        }
        if (File.Exists(Path.Combine(sdk, ".emscripten")))
        {
            environment["EM_CONFIG"] = Path.Combine(sdk, ".emscripten");
        }
        folders.Add(Environment.GetEnvironmentVariable("PATH") ?? string.Empty);
        environment["PATH"] = string.Join(Path.PathSeparator, folders);
        return environment;
    }

    // Follow WorkspaceContext's directory lookup, including custom .sailor filenames.
    internal static string? FindManifest(string workspace)
    {
        var name = "workspace.sailor";
        if (!File.Exists(Path.Combine(workspace, name)))
        {
            var matches = Directory.EnumerateFiles(workspace).Where(file =>
                Path.GetExtension(file).Equals(".sailor", StringComparison.OrdinalIgnoreCase)).Take(2).ToArray();
            if (matches.Length == 0)
            {
                return null;
            }
            if (matches.Length != 1)
            {
                throw new InvalidDataException("Multiple .sailor manifests found. Name the active one workspace.sailor.");
            }
            name = Path.GetFileName(matches[0]);
        }
        return WorkspacePathPolicy.ResolveOwnedPath(workspace, name, "workspace manifest");
    }

    public static async Task ExportAsync(GameBuildRequest request, string engine, string workspace, string staging,
        Func<WorkspaceProcessInvocation, Task<string>> run, Action<string> report, CancellationToken cancellationToken)
    {
        if (request.Options.Assets != GameAssetPackaging.Folders || request.Options.IncludeInitialCache)
        {
            throw new InvalidDataException("WebGPU exports a static site. Choose Folders and disable the desktop cache.");
        }
        if (!HasSources(engine))
        {
            throw new InvalidDataException("WebGPU requires a Sailor engine source checkout with the WebGPU target.");
        }
        WorkspaceManifest? manifest = null;
        if (FindManifest(workspace) is { } manifestFile)
        {
            var loaded = await new WorkspaceManifestSerializer().LoadAsync(manifestFile, cancellationToken);
            if (!loaded.Succeeded)
            {
                throw new InvalidDataException(loaded.Error ?? string.Join(" ", loaded.Validation.Issues.Select(issue => issue.Message)));
            }
            manifest = loaded.Manifest;
        }
        var content = WorkspacePathPolicy.ResolveOwnedPath(workspace, manifest?.ContentPath ?? "Content", "contentPath");
        var source = manifest is null ? "" : WorkspacePathPolicy.ResolveOwnedPath(workspace, manifest.SourcePath, "sourcePath");
        var scene = GameBuildService.ValidateStartupScene(content, request.StartupScene);
        if (scene.Length == 0)
        {
            throw new InvalidDataException("Select a startup .world with a game camera for WebGPU.");
        }

        var toolchain = ToolchainPath(workspace, request.Options.ToolchainFile);
        var configuration = request.Configuration;
        var identity = Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(
            $"{engine}\n{workspace}\n{source}\n{toolchain}")))[..16];
        var configured = request.EngineBuildDirectory ?? request.Options.EngineBuildDirectory;
        var build = string.IsNullOrWhiteSpace(configured)
            ? Path.Combine(GameBuildEnvironment.FindEngineBuild(engine, request.Platform, configuration), identity)
            : Path.GetFullPath(configured, engine);
        var cache = GameBuildEnvironment.ReadCMakeCache(build);
        if (cache.Count != 0 && (cache.GetValueOrDefault("VCPKG_TARGET_TRIPLET") != "wasm32-sailor" ||
            cache.GetValueOrDefault("CMAKE_BUILD_TYPE") != configuration ||
            cache.GetValueOrDefault("CMAKE_HOME_DIRECTORY") is not { } home || !WorkspacePathPolicy.IsSamePath(home, engine) ||
            cache.GetValueOrDefault("VCPKG_CHAINLOAD_TOOLCHAIN_FILE") is not { } configuredToolchain ||
            !WorkspacePathPolicy.IsSamePath(configuredToolchain, toolchain) ||
            !string.Equals(cache.GetValueOrDefault("SAILOR_WEB_SOURCE"), source.Replace('\\', '/'), WorkspacePathPolicy.PathComparison)))
        {
            throw new InvalidDataException("Select a separate WebGPU build directory for this project, engine and configuration.");
        }
        var environment = BuildEnvironment(toolchain);
        if (request.BuildRuntime)
        {
            var vcpkg = Path.Combine(engine, "External", "vcpkg");
            if (!File.Exists(Path.Combine(vcpkg, OperatingSystem.IsWindows() ? "vcpkg.exe" : "vcpkg")))
            {
                throw new InvalidOperationException("Run update_deps.py in the engine checkout to initialize vcpkg.");
            }
            environment["VCPKG_ROOT"] = vcpkg;
            Task<string> CMake(params string[] arguments) =>
                run(new(request.CMakeExecutable, arguments, engine) { EnvironmentVariables = environment });

            report("Configuring the WebAssembly toolchain and dependencies");
            await CMake("-S", engine, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=" + configuration,
                "-DCMAKE_TOOLCHAIN_FILE=" + Path.Combine(vcpkg, "scripts", "buildsystems", "vcpkg.cmake"),
                "-DVCPKG_CHAINLOAD_TOOLCHAIN_FILE=" + toolchain, "-DVCPKG_TARGET_TRIPLET=wasm32-sailor",
                "-DVCPKG_MANIFEST_DIR=" + Path.Combine(engine, "CMake", "WebGPU"),
                "-DVCPKG_OVERLAY_TRIPLETS=" + Path.Combine(engine, ".github", "vcpkg-triplets"),
                "-DVCPKG_OVERLAY_PORTS=" + Path.Combine(engine, ".github", "vcpkg-ports"),
                "-DSAILOR_WEB_SOURCE=" + source);
            report("Compiling the engine and project code to WebAssembly");
            await CMake("--build", build, "--target", "SailorWeb", "--parallel", "4");
        }
        else if (cache.Count == 0 || !File.Exists(Path.Combine(build, "web", "SailorWeb.mjs")) ||
            !File.Exists(Path.Combine(build, "web", "SailorWeb.wasm")) ||
            !File.Exists(Path.Combine(build, "SailorAssetBuilder.mjs")) ||
            !File.Exists(Path.Combine(build, "SailorAssetBuilder.wasm")))
        {
            throw new InvalidOperationException("Build the WebGPU runtime for this project before using --no-build-runtime.");
        }
        foreach (var file in new[] { "SailorWeb.mjs", "SailorWeb.wasm" })
        {
            File.Copy(Path.Combine(build, "web", file), Path.Combine(staging, file));
        }
        foreach (var file in PlayerFiles)
        {
            var player = Path.Combine(engine, "Runtime", "Platform", "Web", file);
            if (file == "Controls.mjs" && File.Exists(Path.Combine(workspace, "Web", file)))
            {
                player = WorkspacePathPolicy.ResolveOwnedPath(workspace, "Web/" + file, "web controls");
            }
            File.Copy(player, Path.Combine(staging, file));
        }
        // Only the wasm target libraries are shipped. The shader tools stay on the host.
        using (var notices = File.CreateText(Path.Combine(staging, "ThirdPartyLicenses.txt")))
        {
            var share = Path.Combine(build, "vcpkg_installed", "wasm32-sailor", "share");
            foreach (var package in Directory.EnumerateDirectories(share).Order(StringComparer.Ordinal))
            {
                var license = Path.Combine(package, "copyright");
                if (!File.Exists(license))
                {
                    continue;
                }
                notices.WriteLine(Path.GetFileName(package));
                notices.WriteLine(File.ReadAllText(license));
            }
            var emscripten = EmscriptenRoot(toolchain);
            var cacheRoot = Environment.GetEnvironmentVariable("EM_CACHE") ?? Path.Combine(emscripten, "cache");
            var ports = Environment.GetEnvironmentVariable("EM_PORTS") ?? Path.Combine(cacheRoot, "ports");
            var dawn = Path.Combine(ports, "emdawnwebgpu", "emdawnwebgpu_pkg");
            foreach (var directory in new[] { emscripten, Path.Combine(dawn, "webgpu", "src"), Path.Combine(dawn, "webgpu_cpp") })
            {
                var license = Path.Combine(directory, "LICENSE");
                if (File.Exists(license))
                {
                    notices.WriteLine(File.ReadAllText(license));
                }
            }
        }
        report("Preparing WebGPU models, materials and audio");
        var node = environment.GetValueOrDefault("EMSDK_NODE") ?? GameBuildEnvironment.FindExecutable("node")
            ?? throw new InvalidOperationException("Install the Node.js runtime included in emsdk.");
        var jobs = Path.Combine(staging, "shader-sources.json");
        File.Copy(WorkspacePathPolicy.ResolveOwnedPath(content, scene, "Startup scene"), Path.Combine(staging, "scene.world"));
        var settings = WorkspacePathPolicy.ResolveOwnedPath(workspace, "ProjectSettings.yaml", "Graphics profile");
        await run(new(node, [Path.Combine(engine, "Tools", "SailorBuild", "WebGPU", "Collect.mjs"),
            build, content, Path.Combine(engine, "Content"), staging, settings], engine) { EnvironmentVariables = environment });
        report("Checking the WebAssembly scene and compiling Sailor shaders to SPIR-V and WGSL");
        var tools = Directory.EnumerateDirectories(Path.Combine(build, "vcpkg_installed"))
            .Select(dir => Path.Combine(dir, "tools")).FirstOrDefault(dir => Directory.Exists(Path.Combine(dir, "naga-wasm")))
            ?? throw new InvalidDataException("Rebuild the WebGPU runtime to install the host shader tools.");
        await run(new(node, [Path.Combine(engine, "Tools", "SailorBuild", "WebGPU", "Build.mjs"),
            tools, jobs, staging], engine) { EnvironmentVariables = environment });
        File.Delete(jobs);
        if (!File.Exists(Path.Combine(staging, "shaders.json")))
        {
            throw new InvalidDataException("WebGPU shader compilation did not produce shaders.json.");
        }
    }
}
