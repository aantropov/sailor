# Sailor materials

## Custom depth and shadows

| Intent | Contract |
|---|---|
| Custom vertex deformation or cutout | Set `bCustomDepthShader: true` in the .mat. Preserve depth test/write. |
| Camera depth | Support `DEPTH_ONLY` in the .shader. Match color-pass position and alpha discard. |
| Deformed shadow | Also support `PACKED_SHADOW_CASTER`. Without it, shadows use the generic caster and lose custom deformation. |
| Time-dependent shadow | Omit `CACHEABLE_SHADOW_DEPTH`. Static transforms can still cast animated shadows. |
| Stable custom shadow | Declare and enable `CACHEABLE_SHADOW_DEPTH` only if coverage is time-independent. |

- Pass defines are selected by the renderer. Keep them out of material defines except the cache opt-in.
- Packed variant uses the shadow instance layout in `Shaders/ForwardLighting.glsl`, light matrix push constant, no motion reads/writes. Preserve masked alpha. Output depth for PCF, four moments for `EVSM`.
- For wind only on the nearest LOD, assign a still material variant to both proxy levels. Match model slots, overrides and chunk dependencies. Use a separate wind switch if cacheability and deformation vary independently.
- Verify camera depth, moving silhouette, stationary-camera shadow updates and LOD transitions. Check native and Web shader permutations.

Refs: `ShadowPrepassNode::SelectShadowMaterial`, `Runtime/RHI/SceneView.cpp`, `Runtime/AssetRegistry/Packaging/ShaderPackage.cpp`.
