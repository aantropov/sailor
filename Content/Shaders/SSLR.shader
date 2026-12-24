---
includes:
- Shaders/Constants.glsl
- Shaders/Math.glsl
- Shaders/Lighting.glsl
defines:
- COMPOSITE
- RECONSTRUCT
glslCommon: |
  #version 460
  #define SSLR
  #define SSLR_CONTINUOUS_DEPTH

glslVertex: |
  layout(location=DefaultPositionBinding) in vec3 inPosition;
  layout(location=DefaultTexcoordBinding) in vec2 inTexcoord;
  layout(location=0) out vec2 uv;
  void main()
  {
    uv = inTexcoord;
    gl_Position = vec4(inPosition, 1.0);
  }

glslFragment: |
  layout(location=0) in vec2 uv;
  layout(location=0) out vec4 outColor;
  layout(set=0, binding=0) uniform FrameData
  {
    mat4 view;
    mat4 projection;
    mat4 invProjection;
    vec4 cameraPosition;
    ivec2 viewportSize;
    vec2 cameraZNearZFar;
    float currentTime;
    float deltaTime;
  } frame;

  layout(set=1, binding=1) uniform sampler2D sceneDepthSampler;
  layout(set=1, binding=3) uniform sampler2D surfaceSampler;

  // Trace and reconstruction may straddle four depth texels. Snap once to a
  // common owner so the normal, view ray and neighbor plane use the same pixel.
  vec2 ReceiverUv(vec2 sampleUv)
  {
    vec2 extent = vec2(textureSize(surfaceSampler, 0));
    return (floor(sampleUv * extent + 0.001) + 0.5) / extent;
  }

  vec3 ViewRayAt(vec2 pixelUv)
  {
    vec2 projectionUv = FramebufferUvToSceneProjectionUv(pixelUv);
    vec3 ray = (frame.invProjection * vec4(projectionUv * 2.0 - 1.0, 1.0, 1.0)).xyz;
    return ray / -ray.z;
  }

  bool IsSceneDepth(float depth)
  {
    return depth > 0.0 && depth < frame.cameraZNearZFar.y * 0.999;
  }

  #if defined(COMPOSITE) || defined(RECONSTRUCT)
  layout(set=1, binding=0) uniform ResolveParameters
  {
    vec4 roughness; // Start and end of the roughness fade.
  } data;
  layout(set=1, binding=4) uniform sampler2D reflectionSampler;

  struct Receiver
  {
    vec4 surface;
    vec3 normal;
    float depth;
    float plane;
  };

  Receiver GetReceiver(vec2 receiverUv, vec4 surface, float depth)
  {
    vec3 normal = DecodeSslrNormal(surface.xy);
    return Receiver(surface, normal, depth, dot(normal, ViewRayAt(receiverUv)) * depth);
  }

  float SurfaceWeight(Receiver center, vec2 tapUv)
  {
    vec4 surface = textureLod(surfaceSampler, tapUv, 0.0);
    float depth = textureLod(sceneDepthSampler, tapUv, 0.0).r;
    if (surface.a <= 0.0 || !IsSceneDepth(depth))
    {
      return 0.0;
    }

    vec3 normal = DecodeSslrNormal(surface.xy);
    float direction = dot(center.normal, ViewRayAt(tapUv));
    // Compare against the receiver plane. Raw view depth can change quickly
    // between adjacent pixels on the same surface at a grazing angle.
    float error = abs(direction * depth - center.plane);
    float tolerance = clamp(center.depth * 0.0016, 0.035, 0.24);
    float depthWeight = 1.0 - smoothstep(tolerance * 0.35, tolerance, error);
    float normalWeight = smoothstep(0.92, 0.995, dot(center.normal, normal));
    float roughnessWeight = 1.0 - smoothstep(0.035, 0.14, abs(surface.z - center.surface.z));
    float reflectivityRatio = min(surface.a, center.surface.a) / max(surface.a, center.surface.a);
    return depthWeight * normalWeight * roughnessWeight * smoothstep(0.25, 0.65, reflectivityRatio);
  }

  bool IsValidTap(ivec2 pixel, ivec2 extent)
  {
    return all(greaterThanEqual(pixel, ivec2(0))) && all(lessThan(pixel, extent));
  }

  vec2 TapUv(ivec2 pixel, ivec2 extent)
  {
    return ReceiverUv((vec2(pixel) + 0.5) / vec2(extent));
  }
  #endif

  #ifdef COMPOSITE
  layout(set=1, binding=2) uniform sampler2D colorSampler;
  layout(set=1, binding=5) uniform sampler2D fallbackSampler;

  void main()
  {
    vec4 color = textureLod(colorSampler, uv, 0.0);
    outColor = color;
    vec2 receiverUv = ReceiverUv(uv);
    vec4 surface = textureLod(surfaceSampler, receiverUv, 0.0);
    float roughnessFade = 1.0 - smoothstep(data.roughness.x, data.roughness.y, surface.z);
    if (surface.a <= 0.0 || roughnessFade <= 0.0)
    {
      return;
    }
    float depth = textureLod(sceneDepthSampler, receiverUv, 0.0).r;
    if (!IsSceneDepth(depth))
    {
      return;
    }
    Receiver center = GetReceiver(receiverUv, surface, depth);

    // Joint bilateral upsampling. The filtered buffer stores color multiplied
    // by confidence, so zero-confidence taps cannot pull color toward black.
    ivec2 extent = textureSize(reflectionSampler, 0);
    vec2 pixel = uv * vec2(extent) - 0.5;
    ivec2 basePixel = ivec2(floor(pixel));
    vec2 blend = fract(pixel);
    vec4 reflection = vec4(0.0);
    float sumWeight = 0.0;
    for (int i = 0; i < 4; ++i)
    {
      ivec2 offset = ivec2(i & 1, i >> 1);
      ivec2 tap = basePixel + offset;
      if (!IsValidTap(tap, extent))
      {
        continue;
      }
      vec2 bilinear = mix(1.0 - blend, blend, vec2(offset));
      float weight = bilinear.x * bilinear.y * SurfaceWeight(center, TapUv(tap, extent));
      reflection += texelFetch(reflectionSampler, tap, 0) * weight;
      sumWeight += weight;
    }
    // Keep weakly supported hits weak at receiver silhouettes.
    reflection /= max(sumWeight, 0.35);
    if (reflection.a <= 0.0)
    {
      return;
    }
    vec3 fallback = textureLod(fallbackSampler, uv, 0.0).rgb;
    vec4 screenSpecular = vec4(reflection.rgb * surface.a, reflection.a) * roughnessFade;
    // Replace only the covered portion of the environment term. A stale
    // or saturated fallback must never subtract more than the scene contains.
    vec3 covered = min(max(fallback, vec3(0.0)), max(color.rgb, vec3(0.0)));
    vec3 resolved = color.rgb - covered * clamp(screenSpecular.a, 0.0, 1.0) + screenSpecular.rgb;
    if (!any(isnan(resolved)))
    {
      outColor.rgb = clamp(resolved, vec3(0.0), vec3(65504.0));
    }
  }

  #elif defined(RECONSTRUCT)
  void main()
  {
    outColor = vec4(0.0);
    vec2 receiverUv = ReceiverUv(uv);
    vec4 surface = textureLod(surfaceSampler, receiverUv, 0.0);
    if (surface.a <= 0.0 || surface.z >= data.roughness.y)
    {
      return;
    }
    float depth = textureLod(sceneDepthSampler, receiverUv, 0.0).r;
    if (!IsSceneDepth(depth))
    {
      return;
    }
    Receiver center = GetReceiver(receiverUv, surface, depth);
    ivec2 extent = textureSize(reflectionSampler, 0);
    ivec2 pixel = clamp(ivec2(uv * vec2(extent)), ivec2(0), extent - 1);
    vec4 centerHit = texelFetch(reflectionSampler, pixel, 0);
    float glossBlur = smoothstep(0.08, data.roughness.y, surface.z);
    // Keep the kernel independent of the center hit. A lost ray must not
    // suddenly increase the weight of every neighboring reflection.
    float neighborWeight = mix(0.60, 1.0, glossBlur);
    const ivec2 offsets[12] = ivec2[](
      ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1),
      ivec2(-1, -1), ivec2(1, -1), ivec2(-1, 1), ivec2(1, 1),
      ivec2(-2, 0), ivec2(2, 0), ivec2(0, -2), ivec2(0, 2));
    float wide = smoothstep(0.17, 0.83, glossBlur);
    int tapCount = wide > 0.0 ? 12 : 8;
    float neighborTotal = 0.0;
    float neighborConfidence = 0.0;
    vec3 neighborRadiance = vec3(0.0);

    for (int i = 0; i < tapCount; ++i)
    {
      ivec2 tap = pixel + offsets[i];
      if (!IsValidTap(tap, extent))
      {
        continue;
      }
      float spatialWeight = i < 4 ? mix(0.63, 0.89, wide) :
        i < 8 ? mix(0.4, 0.74, wide) : 0.56 * wide;
      float weight = spatialWeight * SurfaceWeight(center, TapUv(tap, extent));
      vec4 hit = texelFetch(reflectionSampler, tap, 0);
      neighborTotal += weight;
      neighborConfidence += weight * hit.a;
      neighborRadiance += weight * hit.a * hit.rgb;
    }

    // A bright isolated hit on an otherwise empty receiver neighborhood
    // should keep part of the environment fallback.
    float coverage = neighborConfidence / max(neighborTotal, 1e-4);
    float unsupported = smoothstep(0.3, 1.0, neighborTotal) *
      (1.0 - smoothstep(0.1, 0.45, coverage));
    float centerConfidence = centerHit.a * (1.0 - 0.45 * unsupported);

    vec3 radiance = centerHit.rgb * centerConfidence + neighborRadiance * neighborWeight;
    float confidence = centerConfidence + neighborConfidence * neighborWeight;
    outColor = vec4(radiance, confidence) / (1.0 + neighborTotal * neighborWeight);
  }
  #else
  layout(set=1, binding=0) uniform SslrParameters
  {
    vec4 trace;   // Max ray distance, thickness, normal offset, max roughness.
    vec4 quality; // Steps, strength, max receiver distance.
  } data;
  layout(set=1, binding=2) uniform sampler2D colorSampler;

  void main()
  {
    outColor = vec4(0.0);
    vec2 receiverUv = ReceiverUv(uv);
    vec4 surface = textureLod(surfaceSampler, receiverUv, 0.0);
    float roughness = surface.z;
    if (data.quality.y <= 0.0 || surface.a <= 0.0 || roughness >= data.trace.w)
    {
      return;
    }

    float depth = textureLod(sceneDepthSampler, receiverUv, 0.0).r;
    if (!IsSceneDepth(depth) || depth >= data.quality.z)
    {
      return;
    }
    vec3 position = ViewRayAt(receiverUv) * depth;
    vec3 normal = DecodeSslrNormal(surface.xy);
    vec3 incident = normalize(position);
    if (dot(normal, -incident) <= 0.0)
    {
      return;
    }

    outColor = TraceScreenSpaceReflection(sceneDepthSampler, colorSampler, frame.projection,
      position + normal * data.trace.z, reflect(incident, normal), frame.cameraZNearZFar.y,
      data.trace.x, data.trace.y, int(clamp(data.quality.x, 1.0, 24.0)), max(roughness, 0.20));
    // Reject invalid samples before the spatial filter spreads them to adjacent pixels.
    if (any(isnan(outColor)) || any(isinf(outColor)))
    {
      outColor = vec4(0.0);
      return;
    }
    outColor.a *= clamp(data.quality.y, 0.0, 1.0) *
      (1.0 - smoothstep(data.quality.z * 0.7, data.quality.z, depth));
  }
  #endif
