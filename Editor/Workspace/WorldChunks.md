# Prepare world chunks

**Tools → Prepare World Chunks** creates a separate `Streamed.world` scene.
Your source world stays intact. The generated scene contains the resident
objects and a `WorldStreamingComponent` that loads nearby static geometry.

1. Save the source world and choose its `.world` file under the project's `Content`.
2. Choose a new output directory under `Content`, such as `Generated/CityChunks`.
3. Click **Prepare**. The progress dialog lets you cancel before publication.
4. Click **Open world** to preview `Generated/CityChunks/Streamed.world`.
   For a standalone build, select it under **Build Game → Startup Scene**.
   The picker hides individual cell tiers.

After editing the source world, prepare a new output directory. Set **Reuse
geometry from** to the previous output directory to hard-link identical GLBs
on supported filesystems.
Game builds package project content, including older preparations left under
`Content`. Keep only the versions you intend to ship in the export workspace.

## MCP

The MCP tool `sailor_world_chunks_prepare` uses the same preparation service.
The following example includes every setting. Ratios and errors are fractions in
MCP and percentages in the editor. Omit `reuseFrom` for the first run.

```json
{
  "options": {
    "world": "Scenes/City.world",
    "output": "Generated/CityChunks",
    "reuseFrom": "Generated/PreviousCityChunks",
    "cellSize": 128,
    "ratio": 0.25,
    "error": 0.002,
    "farRatio": 0.10,
    "farError": 0.008,
    "fullDistance": 256,
    "proxySwitchDistance": 768,
    "proxyDistance": 1600,
    "hysteresis": 48,
    "maxConcurrentLoads": 2,
    "maxPublicationsPerFrame": 1,
    "pathTracing": false,
    "preserveInstancingMinCount": 8,
    "residentNamePrefixes": ["Gameplay"],
    "preserveRenderQueues": ["Masked", "Transparent"]
  }
}
```

## Output

The output contains `Streamed.world`, `chunks.yaml`, full and two proxy worlds for
each cell, generated proxy models, asset sidecars and `preparation-report.json`.
The editor uses meshoptimizer from the bundled engine. The Scene camera drives
the preview. Streamed objects stay out of selection, saved worlds and Play
snapshots. During Play the component follows the gameplay camera. An assigned
observer takes precedence in either mode.

## Runtime behavior

The controller measures horizontal distance to the closest point of the chunk
bounds. The default thresholds are 256 m for full detail, 768 m for near HLOD
and 1,600 m for far HLOD. Each tier stays active for an extra 48 m on the way
out. Beyond the last threshold the controller releases the chunk.

The controller starts the nearest requests first. By default, two requests can
be in flight and one completed chunk can enter the scene per frame. Higher limits
can speed up initial loading at the cost of more temporary memory and work per
frame. Choose smaller cells if a single publication exceeds the frame budget.
The previous tier stays visible until its replacement is ready on the GPU.
Failed requests retry after 120 world frames.

The collector retires unused worlds, models, materials and dependent textures when
their load operations and consumers release them. In-flight render submissions keep
their GPU resources until completion. The strict `UnloadAssetForce` API waits for
the current import and reports a busy asset if a consumer still holds it.

## Eligible geometry

Only independent root objects with `mobilityType: Static` and a single
`MeshRendererComponent` are eligible. Dynamic and Stationary objects, hierarchies,
linked prefabs, animated meshes and objects with additional components stay in
the base world. Use **Keep resident by name** for physics or gameplay attached by
external code to mesh-only objects. Collision and navigation stay with the project.

**Minimum repetitions** counts eligible occurrences of a source model throughout
the world. **Preserve render queues** uses effective materials
after overrides. A preserved instance keeps mesh selection, transforms, materials and
runtime LODs in both proxy tiers. An all-instance chunk has no generated proxy GLB.
The report includes the baseline triangles for preserved instances and the observed
reduction for merged geometry. Locked borders and material seams can keep either
tier above its target ratio.

**Keep CPU geometry and BLAS** forces both capabilities
on generated near and far proxies. Otherwise each capability follows the source
model settings. Preserved instances retain their source model settings.
