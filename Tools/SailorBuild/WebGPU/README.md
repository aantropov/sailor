# Build a Sailor project for WebGPU

WebGPU is an experimental source build target. A build produces a static website.
The browser runs the Sailor simulation and project components in WebAssembly and
renders the scene with WebGPU. The editor and the command line use the same exporter.

## Set up the build machine

1. Follow the [source build prerequisites](../../../BUILDING.md#build-from-source),
   including `python update_deps.py` from the checkout. Ensure CMake, Ninja and
   the .NET 10 SDK are available.
2. [Install and activate emsdk](https://emscripten.org/docs/getting_started/downloads.html).
   The tested SDK is 7.0.5. The exporter looks in
   `$EMSCRIPTEN_ROOT`, `$EMSDK/upstream/emscripten`, then
   `~/.sailor/Tools/emsdk/upstream/emscripten`. For an editor launched from a
   desktop shortcut, select `cmake/Modules/Platform/Emscripten.cmake` under
   **Advanced Options** if the environment is unavailable.
3. Use a browser with [WebGPU support](https://developer.mozilla.org/en-US/docs/Web/API/WebGPU_API)
   and hardware acceleration. Preview over localhost or deploy over HTTPS.

The first build configures a separate wasm32 vcpkg manifest. It installs the
native shader tools and target libraries. The Node.js bundled with emsdk runs
the shader compiler and validates the exported world. The site needs no build tools.

## Export and run

Save the project, open **Build → Build Game…** and select **WebGPU**. Choose
Debug or Release, a startup `.world` with a game camera, and a new directory
outside the project and engine. If the project references an installed SDK,
point **Advanced Options → Engine Source or SDK** to the source checkout
containing the WebGPU target. **Build** writes the site. **Build & Run** also
opens a loopback preview. **Stop Preview** or closing the build window stops the
server. **Save Settings** stores WebGPU options alongside the desktop targets
in `BuildSettings.json`.

To try the included [shader probe](../../../Tests/Fixtures/WebGPU/Content/Probe.shader)
from the engine root, use a fresh output path.

```sh
dotnet run --project Tools/SailorBuild -c Release -- \
  --engine "$PWD" --platform WebGPU --configuration Release \
  --workspace "$PWD/Tests/Fixtures/WebGPU" --startup-scene Probe.world \
  --output "$HOME/SailorBuilds/Probe" --run
```

In the example, click **Spin** to rotate the cube, change **Speed** and click
**Pause**. Edit **Label** to change the window title. The controls run in the
[project's C++ component](../../../Tests/Fixtures/WebGPU/Source/WorkspaceModule.cpp).

For your own project, replace the workspace and scene. The scene path is
relative to the project's content directory. Omit `--startup-scene` to reuse
the saved scene. A source workspace uses `workspace.sailor` or a single
`.sailor` manifest in its root. A content-only workspace needs a `Content`
directory. Open an existing build with the following command.

```sh
dotnet run --project Tools/SailorBuild -c Release -- \
  --preview "$HOME/SailorBuilds/Probe" --run
```

Omit `--run` on the preview command to print the URL without opening a browser.
Press Ctrl+C to stop. To deploy, upload the entire output directory, preserve
filenames and serve `.wasm` as `application/wasm`, `.mjs` as JavaScript and
`.json` as JSON. Opening `index.html` with `file://` cannot load the game.
A click or key press may be needed for sound.

## What the exporter builds

- CMake compiles the engine subset, single-threaded Jolt and the workspace's
  `.cpp` sources into `SailorWeb.wasm`. Project types register through the same
  workspace module API used by desktop builds. The player ticks the engine
  world with keyboard and pointer input and reads the camera, transforms,
  lights and sky parameters after each tick.
- A camera with a `RenderImGui` pass draws project widgets after tonemapping.
  The game uses its normal ImGui calls in `Tick`. The browser sends keyboard,
  text and pointer events through Sailor input and scales the widget positions
  independently of render resolution. The WebGPU overlay supports the default
  font atlas and built-in widgets. Custom GPU textures and draw callbacks are
  unsupported.
- The exporter resolves project assets before engine assets. It reads imported
  glTF and GLB meshes, material overrides, textures and auto-play sounds.
  Repeated meshes share GPU buffers. Keep the project's asset sidecars with
  the source content.
- Each referenced `.shader` permutation uses its GLSL, includes and defines.
  The build defines `SAILOR_WEBGPU`, uses glslc to generate SPIR-V, reflects
  bindings and material fields and translates to WGSL with Naga.
  `shaders.json` contains the selected programs, binding metadata and maximum
  texture and sampler counts per stage. The player requests those limits
  from the adapter and reports any missing capacity before starting the game.
  Material sampler fields replace unbounded Vulkan texture arrays. Direct field
  access, local aliases and simple conditional choices between two sampler
  fields are supported. The compiler compacts sparse interstage locations.
  Unsupported shader resources, missing assets and unknown component types
  fail the export.
- The browser renders a game camera to a resizable canvas. The supported
  passes include opaque, masked and transparent meshes, half-resolution HBAO
  with bilateral upsampling, one directional PCF shadow map, refraction,
  sky and volumetric clouds, filtered environment lighting, atmospheric
  height fog, histogram exposure, bloom and tonemapping. Fog uses the
  current irradiance cubemap and either the sky or the scene's directional
  light. Baked fog visibility and transitions between cubemaps are unavailable.
  The build prepares
  the engine's cloud noise volumes with their mip chains once per build tree.
  WebGPU render bundles reuse mesh draw commands across frames. The player
  refreshes the bindings when the viewport or number of lights changes.
- Before the first `RenderScene`, the exporter follows `sceneDepth` and `g_AO`
  through the camera's `PostProcess` passes. After the last `RenderScene`,
  it follows the inputs to `Tonemapping.shader` and applies the selected
  shader defines, including film grading, grain, near depth of field and
  lens dirt. Both chains can use linear depth, named textures and earlier
  pass outputs. The first chain can also read raw depth. The second receives
  the HDR color and average luminance. The supported intermediate targets are
  full or half resolution R8_UNORM, R16_SFLOAT, R16G16_SFLOAT and
  R16G16B16A16_SFLOAT. Parameters include floats, vec4 values and shader defines.
- The renderer uses a fixed sequence of passes. It reads supported settings
  from the startup camera's renderer. Arbitrary frame graphs, offscreen
  cameras, local reflection probes, baked GI, animated or skinned models,
  landscape, reflection and motion blur passes between geometry draws,
  world chunk streaming and runtime mesh asset loading are outside
  this target. Expand linked prefabs before export. Desktop-only APIs and
  native dependencies need a browser implementation in project code.

Builds stage into a temporary directory and publish only after validation.
The project log is in `Cache/BuildLogs`. The default build tree is
`Cache/GameBuild/WebGPU/<configuration>/<project-key>` under the engine.
Use `--engine-build-dir` for a dedicated alternate tree. After a successful
build, `--no-build-runtime` reuses the matching binary for content or shader
iterations. Rebuild normally after changing C++ or the platform toolchain.

## Run the browser tests

The smoke test uses Playwright on the test host. The example installs the
test dependencies outside the checkout.

```sh
dotnet build Tools/SailorBuild -c Release
test_tools="$(mktemp -d)"
npm install --prefix "$test_tools" playwright@1.66.0 yaml@2.9.1
"$test_tools/node_modules/.bin/playwright" install chromium webkit
export NODE_PATH="$test_tools/node_modules"
node Tests/Fixtures/WebGPU/Smoke.mjs "$test_tools/runtime"
WEBGPU_BROWSER=webkit node Tests/Fixtures/WebGPU/Smoke.mjs "$test_tools/runtime"
```

The test compiles the example workspace, edits its ImGui title and rotates
the mesh after a HiDPI resize. It samples two material textures, verifies the
depth of a box through a custom camera pass, checks the order of fog, near
depth of field and film tonemapping, and checks changed pixels after
editing GLSL while keeping the WASM binary identical. It links the base shader
catalog and each individual keyword variant, checks Jolt motion in the
uploaded instance buffers and verifies that invalid exports leave no
published game. Pipeline creation checks
shader compatibility. It does not establish visual parity for every desktop pass.
