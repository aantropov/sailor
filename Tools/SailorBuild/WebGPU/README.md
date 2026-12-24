# Build a Sailor project for WebGPU

WebGPU is an experimental source build target. A build produces a static website.
WebAssembly runs the project, the engine frame graph and the C++ WebGPU RHI
driver. The editor and the command line use the same exporter.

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
native shader tools and target libraries. Emscripten downloads its EmDawnWebGPU
port on first use. The Node.js bundled with emsdk runs the engine to collect resource
requests, compiles shaders and validates the exported world. The site needs no build tools.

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
  workspace module API used by desktop builds. The browser provides the
  canvas, WebGPU device, animation clock, input, audio, file requests and
  image decoding. A mouse drag still supplies relative motion when the
  browser declines pointer lock.
- A camera draws project widgets at the `RenderImGui` pass in its graph.
  The game uses its normal ImGui calls in `Tick`. The browser sends keyboard,
  text and pointer events through Sailor input and scales the widget positions
  independently of render resolution. The WebGPU overlay supports the default
  font atlas and built-in widgets. Custom GPU textures and draw callbacks are
  unsupported.
- The editor and CLI select a startup world and invoke the engine. Both
  targets use [CollectWorldDependencies](../../../Runtime/AssetRegistry/World/WorldDependencies.cpp)
  to inspect reflected scene data, linked prefabs, overrides and static
  chunks. This step creates no gameplay objects. The build preserves the
  original world and prefab documents. The player resolves linked instances
  when loading the world.
- Desktop builds run the native asset registry on a private content copy.
  With a startup world, `--prepare-game-assets --world` also loads the game
  module and validates the required FileIds before packaging the folders or
  archives.
- The HTTP build runs `SailorAssetBuilder` under Node.js. CMake links this
  tool and the player against the same engine and game objects. The
  [C++ writer](../../../Runtime/AssetRegistry/Packaging) uses the model
  importer for mesh and LOD slots, the engine's texture decoder and mip
  filter, and the frame graph, material and shader asset readers. Node.js
  mounts the content directories, hashes payloads and runs the shader tools.
  The builder and its host filesystem stay outside the published site.
  Keep the imported sidecars alongside the source content.
  Instances share geometry and index LODs.
  For authored mesh LODs, declare `MSFT_lod` and select a glTF scene.
  Reference the lower-detail nodes from the base node only. A lower-detail
  node cannot also be visible in the scene or shared between LOD chains.
  Enable material batching and keep the base transform, skin and material
  assignments compatible across levels. Parts omitted at a coarser level
  disappear from colour, depth and shadow passes together.
  When the model requests generated LODs, the shared C++ importer and
  meshoptimizer build them on first use. Each camera uses the engine's
  screen coverage thresholds.
- Audio sources and listeners use the same ECS, clip importer and miniaudio
  mixer as desktop. Referenced WAV, FLAC and MP3 files are mounted by virtual
  path before playback, including clips with auto-play disabled. Streaming
  reads from this in-memory file system. The browser downloads the whole file
  at startup. Only projects with clips open a Web Audio device. The player
  suspends playback while the tab is hidden.
- Skinned glTF and GLB models use the first skin, joint indices, weights and
  inverse bind matrices. The animation importer and renderer share the
  model's GLB. An inactive character can defer its embedded clips until
  the first model request. Desktop and WASM use the same C++ controller
  and interpolation code. The player uploads bone matrices for color, depth,
  shadow and reflection rendering. Morph target tracks are unsupported.
- The game camera presents to the browser canvas. Additional cameras can
  render to project render textures sampled by materials. Each camera can
  select its own `.renderer` asset. Offscreen passes run before the display
  camera. Cameras share GPU assets and have separate frame graphs.
- The engine builds landscape patches and collision shapes from the terrain
  settings, heightmap and masks. Layer textures, skirts, distance LODs,
  baked vegetation placements and the grass instance budget are supported.
  Include the matching vegetation asset when using vegetation profiles.
- Files under `Content/StreamingAssets/` and standalone `.bin` data files
  are mounted in the WASM file system under `Content/`. Local writes live
  only for the page session. Avoid placing private files in these locations.

## Declaring game dependencies

Desktop and WebGPU builds use the same read-only source index in
`AssetRegistry`. Both register the game module before collecting dependencies.
Reflected `FileId` and asset object references are discovered recursively in
value types and lists. A string containing a GUID is still a string.

A component can declare additional dependencies using a public static
`void CollectDependencies(const YAML::Node& props, Sailor::WorldDependencies& out)`
method. Include `AssetRegistry/World/WorldDependencies.h` in the implementation.
Use `out.Require(id)` for assets selected by code. The build runs the hook on
serialized properties without creating a live gameplay object. The hook
supplements the references found by reflection.

## Scene and package layout

`scene.world`, streamed `.world` files and referenced `.prefab` files are
byte-for-byte copies of their sources. A linked instance keeps its source
`FileId`, identity map and overrides in the world. At startup, `WorldPrefab`
resolves each source and reconciles its IDs. `World::Instantiate` creates
independent gameplay objects and resolves references inside each hierarchy.
Only the editor keeps authoring links on live objects.

Asset references use `FileId` regardless of package order. The HTTP site
is one loose content root. Its `assets.yaml` maps IDs to virtual paths,
typed metadata and published resources such as GLBs and texture levels.
The registry creates typed metadata before loading prefabs. Graphics
settings come from the site's `ProjectSettings.yaml`. The startup world
provides the title and the objects. Components and game code use the usual
asset factories. A normal unload request runs during garbage collection.
The `Force` variant waits for outstanding work and reports failure while
a consumer still holds the object.

Publish `hashes.json` alongside the build. Serve it and the bootstrap files
with revalidation enabled. On each launch the player fetches the index and
looks up requested assets in Cache Storage by absolute URL. Matching
SHA-256 values reuse the stored response. The browser checks downloaded
bytes against the current index before replacing an entry. If storage is
unavailable, the player downloads assets on demand. This requires a live
server even on a warm launch. Preview prefers a repeatable loopback port
for each build directory because browsers isolate storage by origin.

`files.json` maps virtual paths to HTTP payloads and inline file contents
for the browser filesystem. The runtime reads sampler references from
the material and renderer files. A model entry lists the local material
slots of each source mesh. This lets the importer allocate stable mesh
handles while the GLB downloads. The GLB supplies geometry and skinning,
and the component supplies material overrides. Each model has a single
`<FileId>.glb` file with a 32-digit hexadecimal name. Export copies self-contained GLBs byte for
byte. For glTF sources with external buffers or images, it packs them
into a self-contained GLB. The player mounts other binary resources
as hash-named `*.data` files and places manifests and inline text at
their engine paths.
The desktop and web builds share the importers for `.mat` and `.renderer` files.
Inlining these small files avoids one HTTP request per file. The shader
catalog keeps defines and default values once per asset across permutations.
CPU texture requests, including heightmaps, use the desktop decoder and the
format in the texture metadata.

Gameplay can edit the loaded material with `SetUniform` or `SetSampler` and
publish with `UpdateRHIResourceAndUniforms()`. The native and web drivers use
the same reflected offsets and block sizes. A replacement sampler keeps the
previous image bound until the new preview is resident. Mip updates use the
existing binding without rebuilding the shadow caster.

The startup world, streamed cells and gameplay requests use the same
model loader. Mesh selection and material overrides share a download
and GPU buffer by FileId. The engine creates mesh handles before upload.
It imports the downloaded GLB with the desktop C++ glTF reader and
computes the vertex, index and LOD offsets when filling the buffer.
Static vertices occupy 72 bytes on the GPU. Skinned vertices add four
32-bit joint indices and four weights for a total of 104 bytes.
Each surface starts at a multiple of its vertex stride.
`Model::IsReady()` reports when the GPU data is available.
Terrain shares one index buffer across its patch LODs.

Re-export the whole site when updating from an older player. Deploy the
player, catalog and model files together. Invalidate stale HTTP cache
entries when replacing a model because its FileId stays stable.

## World and texture streaming

Use the streamed startup world produced by **Tools → Prepare World Chunks**.
The manifest references the full, near and far representations of each cell.
Only static geometry belongs in these worlds. Keep gameplay objects in the
startup world or spawn them through project code.

On both platforms `WorldStreamingComponent` loads the manifest and `WorldChunkStreamer`
chooses the detail level, orders requests by distance and applies the manifest's
hysteresis, concurrency and publication limits. The browser fetches individual
`.world` and `.glb` files on demand. Each world contains ordinary static
prefabs with asset references. The browser cancels unused world and mesh
requests once the last owner releases the asset. Late replies cannot affect a
new request for the same file.

Simulation waits for the first observer update and all initial transitions.
An unavailable startup file stops loading and reports the error. During play,
a failed cell transfer keeps the previous detail visible. The engine can retry
after 120 frames if the cell is still needed. A replacement becomes visible
once its geometry, materials and texture previews are ready.
Serve `.world` as `text/plain`, `.glb` as `model/gltf-binary` and other binary
files such as `.data` and `.bin` as `application/octet-stream`.

Project code can use `MeshRendererComponent::LoadModel("Content/Models/Car.glb")`
for an imported project model with material sidecars. The exporter catalogs
such models, even when the startup world has no instance. Geometry loads on
first use. Generated HLOD meshes are packaged through their chunk manifests.
The site cannot import an arbitrary glTF from outside the exported catalog.

The build packages `graphics.defaultQuality` and `graphics.presets` from
`ProjectSettings.yaml`. Each camera can set `qualityPreset` to override the
project default for its frame graph. Omitted fields inherit engine defaults
for that quality. Cameras share a texture budget and the game FPS cap.
A preset can select single-sample targets even when the device was started
with multisampling.
Set **Max Resolution** in the project's graphics preset to limit the main
camera's 3D targets. For example, `maxResolution: { width: 1920, height: 1080 }`
fits the scaled scene inside Full HD while preserving its aspect ratio.
The engine applies `resolutionFactor` first. At 1.0, a 1280 × 720 output
renders at 1280 × 720, and a 3024 × 1760 output renders at 1856 × 1080.
In the default graph, tonemapping samples the scene at display size and ImGui
draws at that size.
Omit both dimensions by leaving out `maxResolution`, or set both to zero,
to remove the limit. Offscreen cameras use their render texture as the output
extent when evaluating graph sizes.

To cap the browser build while leaving desktop builds at native resolution,
omit each preset's limit and add this top-level section in `ProjectSettings.yaml`.

```yaml
webGPU:
  maxResolution: { width: 1920, height: 1080 }
```

The exporter applies the override to each declared preset in the published `ProjectSettings.yaml`.
It leaves the project file unchanged. Without this section the browser uses
the same per-preset limits as the desktop player.

The following three settings control texture residency and sky caching.

| Setting | Behavior |
| --- | --- |
| `textureStreamingBudgetMiB` | A nonzero budget starts mipmapped materials at a preview of at most 64 px on their longest edge. Higher levels arrive on demand. Zero loads full images. |
| `textureStreamingHysteresisMiB` | Under pressure, trim toward the budget minus this amount. It must be smaller than an enabled budget. The default is 64 MiB, or zero for a budget of 64 MiB or less. |
| `cacheSkyEnvironmentMaps` | Disabled by default. Enable to reuse up to four filtered sets of sky maps. Lighting refreshes after 30 solar minutes or 5 degrees of sun motion. Changes in radiance take effect immediately. |

The native and web players use the same visibility samples, mip planner and
budget hysteresis. The web player limits each choice to the levels available
over HTTP. The budget includes material textures and pinned images. An active mesh
keeps its lowest available mip even if this minimum exceeds the budget.
Render targets, shadow atlases and reflection probes allocate separately.
Texture promotion and eviction update bindings without redrawing static shadows.

## Switch renderers in a game

[Web.renderer](../../../Content/Web.renderer) is an optional camera preset.
It uses screen-space local reflections (SSLR), strong horizon-based ambient
occlusion (HBAO) and shadows from the selected directional light. The camera
keeps its quality preset and cascade count until the game changes quality.
Point and spot lights still
contribute lighting. The graph sets `LocalShadows: false` on `ShadowPrepass`
to skip their shadow requests. It also sets `SunShafts: false` on `Sky` to
skip the radial light shafts pass. Both options default to enabled for
existing graphs. Setting the sky component's shaft intensity to zero
disables that pass for all cameras.

The final AgX pass meters the upward diffuse environment with an EV100
floor of zero. Camera movement cannot change the meter. There is no
histogram, temporal eye adaptation, bloom, fog, motion blur or depth of field.

Set a camera's `rendererConfig` to the asset's `FileId` to start with this
graph. For a runtime switch, store the alternate `FileId` as a serialized
property of the game component in the startup scene. The exporter includes
both graphs and shares matching shader permutations. On a key press save
`GetRendererConfig()`, call `SetRendererConfig(alternate)` and restore the
saved ID on the next press. The [browser fixture](../../../Tests/Fixtures/WebGPU/Source/WorkspaceModule.cpp)
also calls `App::SetGraphicsQuality` when handling T. Switching to
`Settings::EGraphicsQualitySelection::Low` changes the render scale, shadow
cascades and cloud settings together. `ProjectDefault` restores the original
project selection. A camera with an explicit quality override keeps it.

### Temporal antialiasing

[DefaultRenderer.renderer](../../../Content/DefaultRenderer.renderer) resolves
HDR scene colour through [TAA](../../../Content/Shaders/TAA.shader) before
motion blur. For TAA alone set `msaaSamples: 1`. The Web graph skips TAA.
Low and VeryLow also bypass it in the default graph. Visibility and LOD use
the unjittered camera. Each view keeps two HDR images and the previous
linear depth, about 40 MiB at 1920 × 1080. A changed render size or camera
cut starts a new history. Call `CameraComponent::ResetMotionHistory()` for
an explicit cut, for instance when entering a vehicle.

### Exposure in backlit scenes

`EyeAdaptation` uses `metering` for centre weight, low percentile, high
percentile and optional highlight protection in EV. The fourth value
defaults to zero. For example, `metering: [1.5, 0.45, 0.98, 2.8]` allows up
to 2.8 stops of compensation when a bright sky dominates a darker street.
The meter uses the brightest tenth of the retained histogram interval.
The sun disc and isolated lamps above the high percentile stay excluded.
Protection fades out in dim scenes before temporal adaptation. This works
in the existing histogram pass on both Vulkan and WebGPU. The lightweight
Web graph continues to meter the environment directly.

## From a renderer asset to the canvas

1. The exporter registers each referenced `.renderer` by `FileId`, including
   `DefaultRenderer.renderer`. It removes unsupported passes and collects
   samplers, shader permutations, the star catalog and particle data.
2. [FrameGraphImporter](../../../Runtime/AssetRegistry/FrameGraph/FrameGraphImporter.cpp)
   reads the asset from its path in `Content` and instantiates it for the camera.
   `RHIFrameGraph::Build` creates nodes, connects named resources and applies
   parameters. Changing the renderer, camera quality or output size rebuilds
   the graph.
3. The game publishes resident meshes through the engine scene and spatial
   index. The normal C++ scene snapshots, draw packets, lighting, animation
   and reflection captures feed `Prepare` and `Process`. The graph determines
   pass order, including repeated nodes, blits and presentation.
4. The [WebGPU driver](../../../Runtime/GraphicsDriver/WebGPU) encodes RHI
   commands with EmDawnWebGPU. One ordered queue handles transfers, compute
   and drawing. Queue completion signals RHI fences. With both flight slots
   in use the player waits for another animation callback.

The build defines `SAILOR_WEBGPU` for the same GLSL sources, includes and
keywords used on desktop. [CompileShaders.mjs](CompileShaders.mjs) lowers
material samplers, push constants and stage interfaces, compiles SPIR-V with
glslc, reflects resources and translates to WGSL with Naga. `shaders.json`
holds WGSL, binding layouts and required adapter limits. RHI sets 4–7 occupy
slots 128–255 of WebGPU bind group 2. Reflection preserves the original set
for C++ binding lookup. Bindless material textures need a named sampler
field, an alias or a conditional choice between two fields.

### Supported passes and limits

- Depth, opaque, masked, transparent and viewmodel draws use the engine's
  draw packets. Passes with CPU-selected instances issue direct indexed
  draws and skip the indirect buffer upload. With `indirect-first-instance`
  enabled, GPU mesh culling writes the arguments for indirect draws.
  Apple WebKit uses direct draws even when the adapter advertises the feature.
  [WebKit bug 321876](https://github.com/WebKit/WebKit/commit/6dca6330dba27ff589985db50e5e259f71a44f61)
  can mix arguments between consecutive draws in the same packet. The CPU
  selects meshes there and on adapters without the feature.
  A startup MSAA setting above 1 enables four samples. A camera selecting
  a single sample renders directly into its colour and depth targets.
  The reverse-Z depth resolve keeps the nearest covered sample.
- Lighting includes tiled culling, up to four directional cascades, PCF,
  near-cascade EVSM, contact shadows and paged point and spot shadows.
  Reflections use static panoramas or scene captures. The sky pass uses
  the star catalog, precomputed cloud noise and the camera quality preset.
- Post-processing includes linear depth, ambient occlusion, screen-space
  reflections, refraction, fog, TAA, motion blur, exposure, bloom and tonemapping.
  The default game and editor graphs keep scene colour in RGBA16F. After
  tonemapping, the sRGB `EditorOutput` attachment preserves dark gradients.
  Sampling it decodes back to linear for compositing. Custom graphs retain
  their declared formats on both platforms.
- `ExperimentalParticles` needs the model, both materials, a YAML header
  and a matching `.dat` with 80 bytes per particle per frame. The exporter
  checks the frame data before publishing.
- The game target skips GI resolve, CPU path tracing, editor readback and
  copies to RAM. Baked fog visibility, native memory sharing and GPU
  timestamp queries are unavailable. Guard desktop dependencies with
  `#if !defined(SAILOR_WEBGPU)`. Unknown graph nodes, missing assets,
  unsupported shader resources and unknown component types fail export.

Builds stage into a temporary directory and publish only after validation.
The project log is in `Cache/BuildLogs`. The default build tree is
`Cache/GameBuild/WebGPU/<configuration>/<project-key>` under the engine.
Use `--engine-build-dir` for a dedicated alternate tree. After a successful
build, `--no-build-runtime` reuses the matching player and builder for content or shader
iterations. Rebuild normally after changing C++ or the platform toolchain.

## Run the browser tests

Build the native `AssetPackageFixture` CMake target before running
`dotnet test Editor.Tests` to exercise the C++ package writer. The tests
look in `Binaries` or use `SAILOR_ASSET_PACKAGE_FIXTURE` for a custom output path.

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

The browser test moves fog past motion blur in the packaged renderer and
checks the order of actual render passes with identical WASM and shaders.
It also edits GLSL and verifies changed pixels with identical WASM. Other
checks cover shader variants, invalid exports, HiDPI, ImGui, dragging without
pointer lock, direct draws, depth sampling, Jolt, animation, particles,
terrain, MSAA, tiled lighting, directional and multi-page local shadows,
offscreen cameras, reflection probes, prefabs, delayed mesh replacement
and mip budgets with and without hysteresis. A muted audio test checks the
output frequency, suspension, stop, pitch change and device shutdown.
The Node tests cover file
requests, cancellation, heap growth, startup progress and decoder cleanup.

After changing shared importers, run the GPU tests from the engine root on
a host with Vulkan or MoltenVK. These modes exercise failure and retry paths
that the default CPU suite skips.

```sh
Binaries/VulkanSubmissionTests --gpu-texture-importer
Binaries/VulkanSubmissionTests --gpu-material-importer
Binaries/VulkanSubmissionTests --gpu-world-streaming
Binaries/VulkanSubmissionTests --gpu-shadow-readiness
Binaries/VulkanSubmissionTests --gpu-pathtracer-1x
```

The texture and material tests intentionally fail an initial import.
The call must report failure and retain the handle so a retry can publish
into the same object. Pending work and successful publication have separate
checks in the world streaming test. The path tracer suite also checks
model LODs, audio, probe imports and prefab loading on the native backend.
