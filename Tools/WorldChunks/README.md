# World chunks and prepared HLOD

The preparation tool creates a separate streamed world. The authored world,
models and materials remain unchanged. Static mesh-only roots are assigned to
128 m cells by **transformed geometry bounds**, including glTF node transforms
and model import scale. A cell's full world preserves the authored prefabs and
IDs. Its two proxy worlds use merged GLBs, batched by original material asset,
simplified with meshoptimizer while preserving mesh borders and weighted
normal/UV/color attributes. Actual reduction is reported; a requested ratio is
not a guarantee when topology or the error bound prevents further simplification.

## Prepare

Build the offline simplifier using the same vcpkg installation as the engine:

```sh
cmake -S Tools/WorldChunks -B build-chunk-simplifier \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/External/vcpkg/scripts/buildsystems/vcpkg.cmake" \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build-chunk-simplifier

python -m venv .venv-chunks
.venv-chunks/bin/pip install numpy PyYAML
.venv-chunks/bin/python Tools/WorldChunks/prepare_world_chunks.py \
  --world /path/to/project/Content/City.world \
  --content /path/to/project/Content --engine-content "$PWD/Content" \
  --output /path/to/project/Content/PreparedCity \
  --simplifier build-chunk-simplifier/libSailorChunkSimplifier.dylib \
  --resident-name-prefix Parked
```

Use the platform's `.so`/`.dll` library path on Linux/Windows. Output must be a
new directory inside the project's Content directory. It contains `Streamed.world`,
its asset sidecar, `chunks.yaml`, full/proxy/proxyFar world assets, simplified model assets,
and `preparation-report.json`. Generated asset IDs are deterministic for the
output's relative Content path. Rebuild into a new directory to retain the prior
generation for comparison; do not overwrite generated assets in an active world.

For subsequent generations, add `--reuse-from /path/to/project/Content/PreparedCity`.
The tool still recomputes geometry and both HLODs, then compares regenerated GLBs
by size and SHA-256. Byte-identical files are hardlinked into the new generation;
changed cells allocate new geometry. Sidecars and proxy worlds receive the new
generation's distinct asset IDs, so both generations can coexist. Old generated
GLBs must remain immutable. Cross-device output falls back to independent files.
This bounds additional disk space to changed geometry, metadata, and one cell's
temporary output; it does not skip CPU preparation based on timestamps.

## Runtime

Launch `Streamed.world` with the consuming engine build. Its persistent roots
include a `Sailor::WorldStreamingComponent`. The component loads the manifest on
a worker, observes the active camera (or an explicitly assigned `observer` game
object), and selects full geometry, HLOD1, HLOD2, or no residency by horizontal distance
to the actual chunk bounds. Defaults are 256 m full distance, 768 m HLOD1 distance, 1,600 m HLOD2 distance,
48 m release hysteresis, two concurrent loads and one publication per frame.
HLOD1 requests 25% of source triangles with 0.2% relative geometric error;
HLOD2 requests 10% with 0.8% relative error. Borders and attribute constraints
can prevent reaching those ratios. Both actual counts are reported.

World/model/material loading uses existing asynchronous importers. Model GPU
uploads and materials must become ready before replacing an existing representation.
All world mutations occur on the world's Main thread. Old render geometry is
detached before ECS publication and object destruction is deferred through World.
Late results for a no-longer-requested representation are discarded. Failures
retain an existing representation, log a diagnostic, and retry after 120 world
frames. Main-thread instantiation is bounded by chunks per frame; choose smaller
cells if an individual authored cell is too expensive.
Pending GPU fences remain pending without a timeout. Terminal model, uniform-binding
or sampler-image initialization failures release the load slot and keep the old
representation; retries rebuild failed GPU resources through the existing importers.
Material and texture object identities and texture sampler slots remain stable.

`[WorldChunks]` logs every five seconds report resident full/proxy chunks, pending
loads, live roots, publications, unloads and accepted model-cache retirements.
Unused streamed models are evicted only after import/GPU completion and after all
model consumers release them. Immutable scene/submission snapshots retain their
own GPU geometry until their submitted frames finish. Pending retirements survive
component destruction through the model importer's garbage collector.

## Preserve shared source instances inside chunk ownership

The default continues to merge all eligible geometry by material. Large forests
or repeated props can batch better as shared source meshes than as unique merged
cell meshes. Enable these independent preparation policies when appropriate:

```sh
# Add to the preparation command; neither policy is enabled implicitly.
--preserve-instancing-min-count 8 --preserve-render-queue Masked
```

The count covers eligible static actors using the same model asset throughout the
source world. The queue policy examines the effective materials after component
overrides; `--preserve-render-queue Transparent` is a separate explicit option.
A selected actor remains owned by its chunk and is copied into both proxy worlds
with its exact source transform, model reference, mesh selection, material
properties and runtime LOD policy. Each tier gets distinct object/component IDs.
These actors unload with the chunk, and their original model assets can remain
shared and instanced across multiple cells. They are not moved into the resident
world. Models, defaults and overrides are declared as representation dependencies.

The other actors still produce two actual merged, simplified geometry levels.
Mixed chunks contain both source instances and a simplified solid mesh. A chunk
containing only selected instances has no generated GLB: its two distant tiers
retain source rendering and do **not** claim additional geometry reduction. The
report separately records preserved instances/models, their full-detail triangle
baseline, pure-instance chunks, and both baked-solid triangle reductions. Counts
for preserved geometry are a baseline; actual runtime source LOD selection may
reduce them further. Merged solid proxies still have no additional per-model LOD
chain, so a whole-chunk HLOD is not guaranteed to beat a source model's selected
runtime LOD. Material/border constraints may also limit simplification.

These policies preserve rendering semantics; `--path-tracing` still only forces
capabilities on generated meshes. Retained source models keep their own CPU/BLAS
settings. Unsupported or invalid material/model identities remain resident as
before; the policies do not bypass eligibility checks.

## Authoring and ownership boundaries

- Gameplay, physics components, linked/multi-object prefabs, animated/skinned
  models, unsupported glTF encodings and oversized/global background roots stay
  resident. The preparation report lists exclusions.
- Projects that attach physics/gameplay to mesh-only roots by **name or external
  code** must pass their naming prefixes through `--resident-name-prefix`. Such
  ownership cannot be inferred from serialized component types.
- Resident collision/navigation data is not replaced by simplified proxy geometry.
  This prevents HLOD from changing road collision. This first feature streams
  static render geometry; it does not partition or stream a project's external
  collision world.
- Material assets and textures remain shared under their existing cache policies;
  geometry streaming does not promise texture eviction or proportional process-RAM
  reduction. World/prefab CPU descriptions may remain cached by their importers.
- Both HLODs inherit CPU-buffer retention and BLAS generation independently when
  any full-detail source model requests that capability. Missing source BLAS flags
  use the engine default (`true`); CPU retention defaults to `false`. Explicitly
  disabling both on all source models preserves a raster/NoGI project's lower
  memory usage. `--path-tracing` forces both capabilities on both HLOD levels.
  GI/path-tracing consumers require retained CPU geometry or BLAS; simplification
  alone does not make a source without either capability usable by those consumers.
- Streaming runs during gameplay. Open the original authored world for editing;
  this component does not populate transient chunks in editor-only ticks.
- Transparent material merging can change sorting granularity. Use explicit
  `--preserve-render-queue Transparent` to keep source actors within their chunks,
  or keep those roots resident when the whole chunk must never unload.

## Validation

```sh
.venv-chunks/bin/python Tools/WorldChunks/test_prepare_world_chunks.py \
  build-chunk-simplifier/libSailorChunkSimplifier.dylib
Binaries/VulkanSubmissionTests --gpu-world-streaming --workspace "$PWD"
```

The offline round-trip fixture verifies both levels' actual triangle reduction with preserved
surface area, material mapping and vertex attributes, baked world-space cell
assignment, source immutability, distinct full/proxy IDs and resident gameplay.
The native test exercises actual world frames and GPU uploads, pending-upload
retention, full/proxy transitions, stale-load cancellation, deferred root removal,
model cache rejection while in use, GPU mesh reference release, and fresh reload.
