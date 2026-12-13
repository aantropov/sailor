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
  lights and sky parameters after each tick. When a browser declines pointer
  lock, a held pointer still supplies relative motion during a drag.
- A camera with a `RenderImGui` pass draws project widgets after tonemapping.
  The game uses its normal ImGui calls in `Tick`. The browser sends keyboard,
  text and pointer events through Sailor input and scales the widget positions
  independently of render resolution. The WebGPU overlay supports the default
  font atlas and built-in widgets. Custom GPU textures and draw callbacks are
  unsupported.
- Export resolves project assets before engine assets and expands linked prefabs
  with their instance overrides. Keep the imported sidecars alongside the
  source content. The exporter reads glTF and GLB meshes, material overrides,
  textures and auto-play sounds. Instances share geometry and index LODs.
  The build runs meshoptimizer on the host and stores the reduced index ranges
  with each mesh. Each camera uses the engine's screen coverage thresholds.
- Skinned glTF and GLB models use the first skin, joint indices, weights and
  inverse bind matrices. The engine evaluates translation, rotation and scale
  tracks in WASM, including step, linear and cubic interpolation, animation
  sets and controllers. The player uploads bone matrices for color, depth,
  shadow and reflection rendering. Morph target tracks are unsupported.
- The game camera presents to the browser canvas. Additional cameras can
  render to project render textures sampled by materials. Cameras share the
  main renderer configuration and GPU assets. Each has separate attachments,
  motion history, exposure, culling and shadows.
- The engine builds landscape patches and collision shapes from the terrain
  settings, heightmap and masks. Layer textures, skirts, distance LODs,
  baked vegetation placements and the grass instance budget are supported.
  Include the matching vegetation asset when using vegetation profiles.
- Files under `Content/StreamingAssets/` and standalone `.bin` data files
  are mounted in the WASM file system under `Content/`. Local writes live
  only for the page session. Avoid placing private files in these locations.

## World and texture streaming

Use the streamed startup world produced by **Tools → Prepare World Chunks**.
The manifest references the full, near and far representations of each cell.
Only static geometry belongs in these worlds. Keep gameplay objects in the
startup world or spawn them through project code.

The player requests standalone `.cell` and `.mesh` files over HTTP. The engine
chooses the detail level from the observer position, distances and hysteresis
in the manifest. The player observes its concurrency and publication limits.
Simulation time waits for the initial visible cells. After startup the current
representation remains visible until the replacement and its texture previews
are ready. Unused geometry is released after publication. Serve both file
types and `.bin` as `application/octet-stream`.

Project code can use `MeshRendererComponent::LoadModel("Content/Models/Car.glb")`
for an imported project model with material sidecars. The exporter catalogs
such models, even when the startup world has no instance. Geometry loads on
first use. Generated HLOD meshes are packaged through their chunk manifests.
The site cannot import an arbitrary glTF from outside the exported catalog.

The build reads the selected preset in `ProjectSettings.yaml` under
`graphics.presets`. Omitted graphics fields inherit the selected engine preset.
Set **Max Resolution** in the project's graphics preset to limit the main
camera's 3D targets. For example, `maxResolution: { width: 1920, height: 1080 }`
fits the scaled scene inside Full HD while preserving its aspect ratio.
The engine applies `resolutionFactor` first. At 1.0, a 1280 × 720 output
renders at 1280 × 720, and a 3024 × 1760 output renders at 1856 × 1080.
Tonemapping samples the scene at display size and ImGui draws at that size.
Omit both dimensions by leaving out `maxResolution`, or set both to zero,
to remove the limit. Offscreen cameras keep their render texture sizes.

The following three settings control texture residency and sky caching.

| Setting | Behavior |
| --- | --- |
| `textureStreamingBudgetMiB` | A nonzero budget starts mipmapped materials at a preview of at most 64 px on their longest edge. Higher levels arrive on demand. Zero loads full images. |
| `textureStreamingHysteresisMiB` | Under pressure, trim toward the budget minus this amount. It must be smaller than an enabled budget. The default is 64 MiB, or zero for a budget of 64 MiB or less. |
| `cacheSkyEnvironmentMaps` | Disabled by default. Enable to reuse up to four filtered sets of sky maps. Lighting refreshes after 30 solar minutes or 5 degrees of sun motion. Changes in radiance take effect immediately. |

The texture budget tracks material textures and pinned images. An active mesh
keeps its lowest available mip even if this minimum exceeds the budget.
Render targets, shadow atlases and reflection probes allocate separately.
Texture promotion and eviction update bindings without redrawing static shadows.

## Rendering

- Each referenced `.shader` permutation uses its GLSL, includes and defines.
  The build defines `SAILOR_WEBGPU`, compiles SPIR-V with glslc, reflects the
  resources and translates to WGSL with Naga. `shaders.json` contains the
  selected programs, binding metadata and required texture and sampler limits.
  The player checks the adapter before requesting a device. Material sampler
  fields replace unbounded texture arrays. Direct field access, aliases
  and conditional choices between two sampler fields are supported.
- Geometry uses opaque, masked, transparent and viewmodel passes. The depth
  prepass shares the material's vertex stage and retains its discard logic.
  The main pass can then reject hidden fragments at equal depth. Multisampled
  geometry uses four samples for project settings of 2, 4 or 8. A setting of
  1 disables MSAA. The nearest covered sample wins the reverse-Z resolve.
- Lighting supports tiled light culling, up to four directional shadow
  cascades, point and spot shadows, PCF, near-cascade EVSM and contact shadows.
  Static and moving casters use separate atlases. Each shadow view selects
  mesh detail independently of the camera. The engine tests local light
  volumes against the camera frustum before assigning shadow tiles. Tiles
  can shrink under atlas pressure. The sky uses the project's cloud resolution
  and dithering settings. The build prepares cloud noise volumes once per
  build tree.
- Local reflections use filtered cubemaps from static panoramas or scene
  captures. The player updates one complete probe at a time in round-robin
  order. Screen-space reflections, refraction, atmospheric height fog,
  motion blur, histogram exposure, bloom and tonemapping use resolved color.
- The exporter follows `sceneDepth` and `g_AO` before geometry, reflection
  inputs between opaque and transparent draws, and the inputs to
  `Tonemapping.shader` after geometry. Post-processing supports linear depth,
  named textures, intermediate outputs, floats, vec4 parameters and shader
  defines. Full and half resolution targets include R8_UNORM, R16_SFLOAT,
  R16G16_SFLOAT and R16G16B16A16_SFLOAT.
- This is a game build target. It does not implement GI, baked fog visibility,
  arbitrary desktop frame graphs or editor GPU readback. Guard desktop-only
  dependencies in project code with `#if !defined(SAILOR_WEBGPU)`. Missing
  assets, unsupported shader resources and unknown component types fail export.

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
node --test Tests/Fixtures/WebGPU/Runtime.mjs
node Tests/Fixtures/WebGPU/Smoke.mjs "$test_tools/runtime"
WEBGPU_BROWSER=webkit node Tests/Fixtures/WebGPU/Smoke.mjs "$test_tools/runtime"
```

The test compiles the example workspace, checks the render and display
sizes after a HiDPI resize, rotates the mesh with pointer lock denied and
edits its ImGui title. It samples two material textures, verifies the
depth of a box through a custom camera pass, checks the order of fog, near
depth of field and film tonemapping, and checks changed pixels after
editing GLSL while keeping the WASM binary identical. It links the base shader
catalog and each individual keyword variant, checks Jolt motion in the
uploaded instance buffers and verifies that invalid exports leave no
published game. Additional scenes check a two-joint clip, terrain uploads,
multisampled depth, light culling, cascaded and local shadows, offscreen
cameras, reflection probes, prefab overrides and delayed model and chunk
replacement. The Node tests exercise mip residency, sky capture thresholds
and shadow invalidation. Pipeline creation alone cannot verify image quality.
