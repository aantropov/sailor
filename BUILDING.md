# Building and running Sailor

[Project overview](README.md) · [CI and releases](CONTRIBUTING.md)

## Desktop packages

Download an archive from [GitHub Releases](https://github.com/aantropov/sailor/releases).

The release targets are **Windows x64**, **macOS Apple Silicon (arm64)** and
**Linux x64** (Ubuntu 24.04 or a compatible distribution with glibc 2.39+).
Each archive includes the editor, native runtime, content, matching C++ SDK,
dependency headers/libraries, MCP bridge, game-build CLI and a SHA-256 checksum.
Extract the entire archive, then open `SailorEditor.cmd` on Windows,
`SailorEditor.command` on macOS, or run `./SailorEditor.sh` on Linux.
Linux uses `.tar.gz` to preserve executable permissions and symlinks; Windows and
macOS use `.zip`. All three editors include their .NET runtime.
Windows needs a Vulkan-capable graphics driver. macOS packages are ad-hoc signed,
not Apple-notarized; allow the application through Privacy & Security if prompted.
Compiling C++ workspace logic also requires CMake and a C++20 toolchain, such as
Visual Studio 2022 or the Xcode command-line tools.
### Vulkan toolchain

Engine and C++ module builds require Vulkan 1.4 headers. Use the
[LunarG SDK](https://vulkan.lunarg.com/sdk/home) **1.4.370.0** used by
[CI](Tools/CI/install_vulkan.py), including shaderc, glslang and SPIRV-Tools.
On Windows install the x64 SDK and open a new shell. On Linux extract the
x86_64 archive and source its `setup-env.sh`. On Apple Silicon include the
**MoltenVK** component and set `VULKAN_SDK` to the SDK's `macOS` directory.
CMake prints the selected headers and libraries. Without this variable CMake
searches system and toolchain paths for compatible development files.

The runtime targets Vulkan 1.4. It needs a 1.1+ loader and a 1.2+ device with
dynamic rendering and the required descriptor indexing features. On Vulkan 1.2
the driver must expose `VK_KHR_dynamic_rendering`. Windows stages the 1.4.304.1
loader pinned by the vcpkg submodule. macOS links MoltenVK directly.
Running a packaged application does not require the build SDK.

The Linux editor uses the GTK4 desktop head. On Ubuntu 24.04 install its native
runtime dependencies and a Vulkan driver:

```bash
sudo apt-get install libgtk-4-1 libvulkan1 libuuid1 libasound2t64 \
  libicu74 libssl3t64 libgssapi-krb5-2 zlib1g
```

To build C++ workspace modules on Linux, also install CMake, a C++20 toolchain and
the LunarG SDK. GPU drivers remain supplied by the operating system.

### macOS first launch

Version 0.9.0 is ad-hoc signed and has not been notarized by Apple. Safari marks
downloaded files with a quarantine attribute, so macOS may block the launcher or app.
After trying to open it, go to **System Settings → Privacy & Security → Open Anyway**.
See [Apple's instructions](https://support.apple.com/en-us/102445).

For a trusted archive downloaded from this repository's Releases, you can also
remove quarantine from that extracted package and run its launcher:

```sh
xattr -dr com.apple.quarantine "$HOME/Downloads/Sailor-0.9.0-macos-arm64"
"$HOME/Downloads/Sailor-0.9.0-macos-arm64/SailorEditor.command"
```

Adjust the path if you extracted the archive elsewhere. Distributing an app with
[Developer ID signing and notarization](https://developer.apple.com/documentation/security/notarizing-macos-software-before-distribution)
is a separate release-signing step.

## Build from source

Native builds require Python, CMake and a C++20 compiler. The editor uses .NET 10;
headless editor contract tests also require the .NET 9 runtime. C++ dependencies
are installed through the repository's vcpkg submodule.

```sh
git clone --recurse-submodules https://github.com/aantropov/sailor.git
cd sailor
```

After updating the repository or submodules, run `python3 update_deps.py` again.
The [release workflow](.github/workflows/release-desktop.yml) records the SDK,
workload and toolchain versions used for published packages.

### Windows x64

Use Visual Studio 2022 with C++ tools, the Vulkan SDK, .NET 10 and the MAUI Windows
workload. Run from a developer terminal:

```powershell
python update_deps.py
python build_engine.py --config Release --target SailorExec --arch x64
python run_editor.py --config Release
```

### macOS Apple Silicon

Install Xcode and a .NET SDK/MAUI workload compatible with that Xcode version.
Install the native dependencies and build:

```sh
brew install ninja
export VULKAN_SDK="$HOME/VulkanSDK/1.4.370.0/macOS"
python3 update_deps.py
python3 build_engine.py --config Release --target SailorExec
python3 run_editor.py --config Release
```

## Linux (x86_64)

The Vulkan runtime uses GLFW. The editor shares the existing MAUI interface through the
[experimental GTK4 backend](https://github.com/dotnet/maui-labs/tree/main/platforms/Linux.Gtk4)
and displays resolved scene frames through the engine's CPU readback path. GTK widget
composition defaults to Cairo; the scene renders with Vulkan. Install .NET 10
for the editor; the editor contract tests also require the .NET 9 runtime.

On Ubuntu 24.04, install the native build dependencies:

```sh
sudo apt-get install -y build-essential clang-18 cmake ninja-build pkg-config autoconf automake libtool \
  libvulkan1 vulkan-tools libssl-dev libasound2-dev \
  libx11-dev libxrandr-dev libxi-dev libxcursor-dev libxinerama-dev \
  libwayland-dev libxkbcommon-dev libgtk-4-dev xvfb xauth
```

Initialize dependencies and build the runtime and editor:

```sh
git submodule update --init --recursive
CC=clang-18 CXX=clang++-18 python3 update_deps.py
python3 build_engine.py --config Release --target SailorExec
python3 run_editor.py --config Release
```

For native behavioral tests, configure with `-DSAILOR_BUILD_TESTS=ON`, build the test
targets, and run `ctest --test-dir build-linux --output-on-failure`. The Linux window
lifecycle test uses Xvfb when available.

The opt-in GPU regression `Binaries/VulkanSubmissionTests --gpu-depth-occlusion
--workspace /path/to/sailor --null-audio` exercises the production depth prepass,
Hi-Z pyramid and culling shaders with even/odd pyramids, direct/named resources
and contiguous/paged instance payloads. It verifies exact visible IDs and every
depth sample against drawing without culling. Run hardware GPU regressions in a desktop session with a Vulkan-capable driver.
Xvfb is used by the separate window lifecycle test.
`--gpu-default-depth-msaa2` checks the native color/depth targets and resolves,
including rejection by depth, resize and retained command lists with MSAA requested.

Package a workspace into a new directory outside that workspace:

```sh
python3 package_linux.py --workspace /path/to/workspace --output /path/to/Sailor-Linux
/path/to/Sailor-Linux/Sailor.sh --world Example.world
```

The package includes the executable, engine library, workspace content, project settings
and third-party license notices. Manifest workspaces also include the selected configuration
of their logic module and engine content. Build that module before packaging. A Vulkan-capable driver and the system libraries used
by the build are required on the destination machine.

## iPhone game builds

Build on an Apple Silicon Mac with Xcode and an iPhoneOS SDK, CMake 3.24 or
newer, Ninja and Python 3.9 or newer. Initialize the repository submodules
first. The first build installs the iOS vcpkg ports and checks the downloaded
[MoltenVK 1.4.2](https://github.com/KhronosGroup/MoltenVK/releases/tag/v1.4.2)
archive against a pinned SHA-256 digest. The iOS 17+ player links the engine,
workspace C++ sources and MoltenVK statically. It renders to a UIKit Metal layer.

In **Build → Build Game…**, select **iOS**, a scene with a camera, the Sailor
source checkout under **Advanced**, and a new output directory. Select **Build**
to export an unsigned `SailorPlayer.app` or **Build & Open Xcode** to also open
the project. The project stays under the workspace's `Cache/GameBuild/iOS`
directory. The same exporter is available through `SailorBuild --platform iOS`.

From the repository root you can also build directly with Python. The scene
path is relative to the workspace content directory.

```sh
python3 build_ios.py --workspace /path/to/Game.sailor --world Levels/Start.world
python3 build_ios.py --workspace /path/to/Game.sailor --world Levels/Start.world --xcode
open build/ios-device-xcode/Sailor.xcodeproj
```

The first command builds an unsigned arm64 app in `build/ios-device`. The second
generates the Xcode project. Select **SailorPlayer** as the scheme and target.
In **Signing & Capabilities**, select your team and use a unique bundle ID,
then select your iPhone and run. See [Apple's device setup instructions](https://developer.apple.com/documentation/xcode/running-your-app-on-simulated-or-physical-devices).

On the first device run, enable [Developer Mode](https://developer.apple.com/documentation/xcode/enabling-developer-mode-on-a-device)
when prompted. If the app installs but iOS reports an untrusted developer,
open **Settings → General → VPN & Device Management** on the iPhone. Verify
that the developer matches the account you selected in Xcode, trust that
developer and run the app again.

Use `--team TEAM_ID --bundle-id com.example.game` with `--xcode` to preserve
these values across project regeneration. Add `--export /path/to/new-directory`
to build and export an unsigned app from the generated project.

For a local Xcode archive, select the **SailorPlayer** scheme, choose a
generic iOS device destination and use **Product → Archive**. The Release
archive contains the signed player in `Products/Applications` and its
matching `dSYMs/SailorPlayer.app.dSYM`. Keep the archive for each build
you distribute so Xcode can [symbolicate crash reports](https://developer.apple.com/documentation/xcode/building-your-app-to-include-debugging-information)
from both the engine and the workspace. Distribution signing and upload
are separate steps.

### Workspace iPhone profile

An optional dictionary in `Platforms/iOS/Player.plist` supplies defaults. Set
`Version` to the integer `1`. Rerun the build script after editing this file.

| Key | Value |
| --- | --- |
| `DisplayName`, `BundleIdentifier` | App name and reverse DNS bundle ID |
| `MarketingVersion` | Three-part app version string, such as `1.0.0`. Defaults to the engine version. |
| `BuildNumber` | Build string with one to three numeric components. Defaults to `1`. Xcode can override both app values via `MARKETING_VERSION` and `CURRENT_PROJECT_VERSION`. |
| `World` | Content-relative startup scene, overridden by `--world` |
| `Assets` | `folders` by default, or `archive` for compressed game and engine bundles |
| `TextureConversion` | `none` by default. Set `astc4x4` for an archive with a separate texture bundle. Override with `--texture-conversion`. |
| `PackVertexColors` | Optional boolean. Enable to compact eligible binary glTF colour streams during archive preparation. |
| `Controls` | `pointer` for touch as a mouse or `fps` for a left stick, view drag and action buttons while the game captures the mouse |
| `Shortcuts` | Optional ordered array for `fps`. Hold the swap button to choose an action. Each dictionary has a unique single-character `Key` (A–Z or 0–9) and a `Label`. Supply translations of the labels and accessibility text in `Platforms/iOS/<locale>.lproj/Controls.strings`. |
| `MaxDimension` | Maximum drawable long edge in pixels, or `0` for native size |
| `ResolutionFactor` | Optional scene scale for all packaged presets, from 0.25 to 2.0. Use 1.0 for the full drawable resolution. |
| `ShadowCascadeResolutions` | Optional array of 1–5 sun shadow map sizes, near to far. Use powers of two from 32 to 8192. The array length sets the cascade count. |
| `ShadowDistance` | Optional shadow coverage in meters, from 1 to 10000. Either shadow override disables the separate distant cascade range in all packaged presets. |
| `DefaultQuality`, `TextureBudgetMiB`, `FPSCap` | Preset name and integer overrides for the bundled copy of the project's graphics settings |
| `Environment` | Dictionary of string launch defaults for game logic |

The iOS player uses `Mobile.renderer` for cameras with no explicit renderer.
For a camera with a custom renderer, assign the mobile graph in the game's
iOS startup path. The `Environment` node reads a prepared HDR panorama from
`EnvironmentMap`. Optional `EnvironmentMapMorning`, `EnvironmentMapEvening`
and `EnvironmentMapNight` select a panorama by solar elevation and time.
When a variant is missing, the node uses the base map. The same cubemap lights
the scene and draws the background. The mobile profile sets `CubemapSize` to
128, disables `ReflectionProbes` and `SheenFilter`, and omits volumetric
clouds, HBAO, motion blur and antialiasing. Eye adaptation meters the HDR
scene before bloom. The photographic tone mapper uses the bloom pyramid
for local exposure, then the mobile lens processes the image before the
HUD is drawn. Set `SAILOR_IOS_STATS=1` in the launch
environment to log frame rates, Vulkan memory use and available app memory.
For a diagnostic run, set `SAILOR_IOS_PROFILE=1` in the launch environment.
This enables the same statistics plus periodic `[Profile]`, `[Textures]`, `[Geometry]` and `[GPU]` records
without a HUD overlay. CPU peaks include time spent waiting. Chunk timings
measure the streamer's update call only. Texture promotion, demotion and
eviction counts are cumulative. ASTC reads, bytes and source decodes are
reported per interval. Geometry fields ending in `M` count millions of candidate
triangles during that interval, before GPU culling. Divide by `views` for the
average per opaque view. Shadow packets distinguish full base draws, incremental
additions and dynamic overlays. The `reuse` counter tracks planned cascade cache
hits. Batch and instance counts describe the most recent frame. GPU pass times are rolling averages in
milliseconds when timestamp queries are available. Omit the variable during
normal play.

Archive mode needs a macOS `SailorEngine-Release` from the workspace SDK,
the checkout's `Binaries`, or `--asset-tool`. Preparation runs on a temporary
copy. Device and simulator builds reuse each workspace's packaged assets
until the inputs or conversion settings change. Game saves belong in
the app data container. The signed app bundle is read-only.

The player adds required reasons for reading metadata in the app container
and measuring elapsed time. The build merges these into a copy of the optional
workspace `Platforms/iOS/PrivacyInfo.xcprivacy` and places one manifest at the
app root. Declare the game's own APIs, collection and tracking in the workspace
manifest. Regenerate the project after editing it and check the resulting
[privacy report](https://developer.apple.com/documentation/bundleresources/privacy-manifest-files)
before distribution.

With `TextureConversion` set to `astc4x4`, the packer uses Xcode's
`textureconverter` to generate ASTC 4×4 mip chains for eligible material
textures. `Game/TextureMips.bundle` holds seekable KTX2 entries with the
original asset IDs. Identical payloads share storage. Linear and sRGB
textures retain their respective formats. The packer removes converted
images from the other archives, including embedded GLB images. Assets used
for CPU access or requiring the original file keep their source data.
The device must support ASTC. For a size experiment, `--strip-top-mip`
drops the highest resolution level of multi-level chains in the package
copy only. The host cache retains full resolution.

`PackVertexColors` independently converts standalone floating-point
`COLOR_0` attributes in the unit interval to normalized RGBA8. Opaque
white streams use the importer's default colour. HDR, sparse and interleaved
streams keep their original representation. Both options require archive
mode and edit only the temporary workspace.

On iPhone, releasing a material leaves its streamed textures in the cache.
When resident memory exceeds the budget, the oldest unreferenced images are
eligible for eviction first. An iOS memory warning reduces capacity relative
to the current working set, down to half the configured budget. After 20
seconds of game time without warnings, capacity recovers by 1/32 of the
configured budget every five seconds. The budget includes pinned textures.
In-flight uploads and images still used by the GPU can temporarily add to
the allocation.

For the arm64 simulator pass `--platform simulator`. On a [limited simulator
GPU](https://developer.apple.com/documentation/metal/developing-metal-apps-that-run-in-simulator)
without indirect drawing support, an archive build checks the asset catalogs,
linked workspace types and startup world instead of starting the renderer.
Use a physical iPhone to test rendering, audio, touch response and memory use.

## WebGPU game builds

In **Build → Build Game…**, choose **WebGPU**, pick a startup scene with a game
camera and select **Build & Run**. This source build target packages a Sailor
world, C++ gameplay and translated shaders for a browser. See the
[WebGPU guide](Tools/SailorBuild/WebGPU/README.md) for the Emscripten setup, CLI, hosting and
supported runtime features.

## Desktop game builds

Open **Build → Build Game…** in the editor. Select the native target platform and
Debug or Release, choose folders or compressed bundles, select compression and optionally
include the initial cache. The same window saves independent Windows/Linux/macOS
options in the project's version-1 `BuildSettings.json` and supports cancellation.
Builds use saved project files on disk.

Engine users can run the same exporter with the .NET 10 SDK:

```sh
dotnet run --project Tools/SailorBuild -c Release -- \
  --engine /path/to/sailor --workspace /path/to/project \
  --configuration Release --assets Zip --compression Balanced \
  --output /path/to/new-game-build
```

Use a new output directory outside the project and engine. The exporter stages the
complete game before publishing that directory; cancellation or failure removes
the staged output. Existing builds are preserved. It builds the runtime and game
module in matching configurations, installs the matching SDK, and compiles the
existing generated game CMake project through that SDK. Module outputs are kept
separate from the authoring project's binaries. Prepared project and engine content is included as folders or `.bundle` archives,
together with project settings and license notices.
The exporter copies content into its staging directory and runs the engine's CPU
asset import there before sealing it. Raw glTF models get material, texture and
animation metadata without changing the authoring project. Invalid metadata,
failed imports or an incompatible game module stop the export before publication.

`--assets Folders` uses native copying with exact file modification times. ZIP
compression options are `Stored`, `Fastest`, `Balanced` and `Smallest`.
`--initial-cache` includes the portable cache subset described below; warm the
authoring project's cache with the selected runtime configuration first.
`--save-settings` retains the options for that platform.

The default engine build directory is `Cache/GameBuild/<platform>/<configuration>`.
`--engine-build-dir` selects an existing engine build directory for the requested
configuration. `--no-build-runtime` reuses that configured runtime; the game module
is still built through its SDK. `--engine` can also select an installed SDK that
contains the selected standalone runtime in `bin/`.

Launch the result using `Sailor.cmd`, `Sailor.sh` or `Sailor.command`. macOS exports
include relocated non-system dylibs (including MoltenVK) with local ad-hoc signatures;
distribution signing/notarization is a separate release step. Linux exports include
non-system library dependencies and require the destination's compatible system
libraries and Vulkan driver. Windows exports include runtime DLL dependencies and
available Debug PDBs. Release exports also include the compiler's redistributable
MSVC runtime. Windows Debug builds require the matching Visual C++ debug runtime
on the target development machine; use Release for distribution. Available targets depend on the installed compilers and SDKs. Cross-platform
builds require a configured toolchain for the selected target.

## Asset bundles

The editor runs the following steps on private staging copies. For a standalone
content bundle, start with a fresh staging workspace.

```sh
SailorEngine-Release --copy-assets /project/Content /staging/Content
SailorEngine-Release --prepare-game-assets --write-asset-catalog --workspace /staging
SailorEngine-Release --pack-assets /staging/Content /package/Content.bundle balanced
```

Use the executable from your build or installed runtime (with `.exe` on Windows).
Compression options are `stored` (raw ZIP without compression), `fastest`, `balanced`
and `smallest` (deflate). The archive destination must be a new file in an existing
directory outside the source tree. Symbolic links and special source files are rejected.

A game package explicitly mounts content archives using `GamePackage.json` next to
its workspace manifest:

```json
{
  "packageVersion": 1,
  "packageId": "d898c4f65e5246b88fa55d96bc0f1a87",
  "initialCache": null,
  "archives": [
    { "root": "Content", "file": "Content.bundle" },
    { "root": "Engine/Content", "file": "EngineContent.bundle" }
  ]
}
```

Each content root contains its own `assets.yaml`. In a ZIP package this file
lives at the root of each `.bundle` and uses the selected compression. For
loose content the catalog lives in the corresponding content folder. The
optional initial cache is separate from the asset catalogs.

At startup the game mounts the archives listed in `GamePackage.json` and
reads the catalogs through the mounted filesystem. The registry merges the
records by FileId. A workspace asset takes precedence over an engine asset
at the same virtual path. Both IDs still resolve. Duplicate FileIds or
duplicate paths at the same priority fail startup. Additional archives can
mount under separate roots such as `Bundles/District1` and `Bundles/District2`.
Each archive and mount root must stay inside the package.

Run `SailorEngine-Release --validate-asset-catalog --workspace /package --world Startup.world`
to check every catalog entry for a matching file and validate the selected
world without opening a window. This extra payload check runs at build time. Older
packages that lack the catalogs require a rebuild. The editor and ordinary
project launches continue to scan content and discover new files.

Archived content is read-only and is read directly through seekable streams; games do
not extract the content tree at startup. Each stream uses a bounded decoder buffer,
and full-file reads verify CRC. The version-1 internal ZIP index preserves exact file
timestamps for asset and shader cache validation. The runtime cache remains writable
outside the package, under `Sailor/Packages/<packageId>` in the user's cache directory
(`LOCALAPPDATA`, `~/Library/Caches`, or `XDG_CACHE_HOME` / `~/.cache`). Generate a new
32-character lowercase hexadecimal package ID for each export. Resolving a package
does not create directories inside it.

To include an optional initial cache, run the matching configuration's executable:

```sh
SailorEngine-Release --pack-cache /path/to/workspace /path/to/game/InitialCache.bundle balanced
```

Set `initialCache` in `GamePackage.json` to
`"InitialCache.bundle"`. On the first launch the runtime installs the seed into writable
user storage and binds its shader envelope to the running workspace. Subsequent
launches preserve that cache. The seed includes `ShaderCache.yaml`, `CompiledShaders`,
`CompiledShadersWithDebug` and `Lods`. Shader fingerprints use mount kind, virtual
paths and source revisions so moving the package does not invalidate them. Asset
indexes containing absolute source paths, editor state, native driver caches and
build files are rebuilt locally. Warm the cache using the runtime configuration
being exported; an incompatible or invalid shader envelope fails cache export.

