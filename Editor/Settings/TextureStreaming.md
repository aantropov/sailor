# Texture streaming

In **Settings → Graphics**, edit the active quality preset and choose **Apply**.
The editor restarts the engine when the active profile changes. Game builds use
the project's default quality unless a different quality is selected.

| Field | Unit | Effect |
| --- | --- | --- |
| Texture Budget | MiB | Target for imported GPU textures, including pinned images. Zero keeps full resolution and disables streaming. |
| Texture Hysteresis | MiB | Headroom to recover after crossing the budget. Zero restores only the budget. A nonzero value must be smaller than the enabled budget. |

For a 1024 MiB budget and 128 MiB of hysteresis, the engine starts reclaiming
memory when the projected working set exceeds 1024 MiB. It trims toward 896 MiB,
then lets the working set grow again. One MiB is 1,048,576 bytes.

The two fields live in each preset in `ProjectSettings.yaml`. For example,
add these entries under `graphics.presets.High`.

```yaml
textureStreamingBudgetMiB: 1024
textureStreamingHysteresisMiB: 128
```

Material textures start with a preview up to 128 texels on the long edge.
Projected size across cameras determines how much detail to request. The engine
publishes one finer mip at a time after the GPU upload completes. Under pressure
it first trims images unused for at least two seconds. A material keeps a real
preview even off screen. If the previews exceed the budget, smaller mips take
their place only after the GPU upload completes. The planner reduces larger
previews first to avoid repeatedly shrinking the smallest ones. Garbage
collection releases the final mip only after the last consumer lets go.

Streaming applies to mipmapped RGBA8 material textures in the global sampler
array, including sRGB images. Direct bindings, CPU-retained images, storage
textures and unsupported formats stay pinned. If pinned assets and the smallest
retained mips exceed the target, they remain usable. In-flight replacements can
also temporarily exceed the target.

**Render Stats → Texture assets** shows the current total and budget, pinned
bytes, uploads, retiring images and eviction count. **Shadows** has its own
budget for cascades and local shadow atlases. Render targets and shadow maps
are excluded from the texture budget. A material mask shared by the camera
and shadows occupies one texture allocation. **Shadow masks only** shows the
subset needed exclusively by shadow passes. These images do not receive
camera priority.

Each reflection probe can add six temporary cameras. Their shadow maps are
limited to the size of the captured face. The primary camera keeps the cascade
resolutions configured in the quality preset.

On the first load the engine decodes the source on a worker and caches derived
mips in `Cache/TextureMips`. Subsequent loads read individual levels. Mip zero
comes from the source. A read-only cache still allows rendering. The budget
does not limit disk space, CPU decoding or the process footprint.

## Sky environment maps

**Cache Environment Maps** is off by default in each quality preset
(`cacheSkyEnvironmentMaps: false`). The renderer keeps the active lighting
maps. Enabling the option lets it reuse up to four filtered sky environments,
including the current one. These maps are separate from the material budget.

The visible sky and direct sunlight follow the current sun position. The
lighting capture refreshes after 5 degrees of cumulative sun motion or 30
in-game minutes since the last capture, whichever comes first. Pass the minute
of the day to `SkyComponent::SetSunPosition(elevation, azimuth, solarMinute)`
to use the clock threshold. The time difference wraps at midnight.

Ground radiance, solar illuminance and night sky luminance invalidate the
capture immediately. With nonzero ground albedo, moving the sun may change
ground radiance before either threshold is reached.
