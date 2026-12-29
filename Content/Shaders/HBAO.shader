---
includes:
- Shaders/Constants.glsl
- Shaders/Math.glsl
defines: [UPSAMPLE, HIGH, BLUR_HORIZONTAL, BLUR_VERTICAL, MOBILE_LOW]
glslCommon: |
  #version 460
glslVertex: |
  layout(location=DefaultPositionBinding) in vec3 inPosition;
  layout(location=DefaultTexcoordBinding) in vec2 inTexcoord;
  layout(location=0) out vec2 uv;
  void main()
  {
    gl_Position = vec4(inPosition, 1.0);
    uv = inTexcoord;
  }
glslFragment: |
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
  layout(set=1, binding=1) uniform sampler2D depthSampler;
  layout(location=0) in vec2 uv;
  layout(location=0) out vec4 outColor;

  bool IsSceneDepth(float depth)
  {
    return depth > 0.0 && depth < frame.cameraZNearZFar.y * 0.999;
  }

  #ifdef MOBILE_LOW
  const float ContactRange = 44.0;
  #endif

  float DepthTolerance(float depth)
  {
    return clamp(depth * 0.018, 0.06, 0.5);
  }

  #if defined(BLUR_HORIZONTAL) || defined(BLUR_VERTICAL)
  layout(set=1, binding=2) uniform sampler2D aoSampler;

  void main()
  {
    ivec2 extent = textureSize(aoSampler, 0);
    ivec2 pixel = clamp(ivec2(uv * vec2(extent)), ivec2(0), extent - 1);
    vec2 center = texelFetch(aoSampler, pixel, 0).rg;
    if (!IsSceneDepth(center.y))
    {
      outColor = vec4(center, 0.0, 1.0);
      return;
    }

    #ifdef BLUR_HORIZONTAL
    const ivec2 axis = ivec2(1, 0);
    #else
    const ivec2 axis = ivec2(0, 1);
    #endif
    float inverseTolerance = 1.0 / DepthTolerance(center.y);
    float visibility = center.x;
    float totalWeight = 1.0;
    for (int i = -2; i <= 2; ++i)
    {
      if (i == 0) continue;
      vec2 tap = texelFetch(aoSampler, clamp(pixel + i * axis, ivec2(0), extent - 1), 0).rg;
      float delta = (tap.y - center.y) * inverseTolerance;
      float weight = exp2(-0.375 * float(i * i) - 4.0 * delta * delta);
      visibility += tap.x * weight;
      totalWeight += weight;
    }
    outColor = vec4(visibility / totalWeight, center.y, 0.0, 1.0);
  }
  #elif defined(UPSAMPLE)
  layout(set=1, binding=2) uniform sampler2D aoSampler;

  void main()
  {
    outColor = vec4(1.0);
    float depth = textureLod(depthSampler, uv, 0.0).r;
    if (!IsSceneDepth(depth))
    {
      return;
    }

    // Match each AO tap against the depth used to calculate it.
    #ifdef MOBILE_LOW
    if (depth >= ContactRange)
    {
      return;
    }
    #endif
    ivec2 extent = textureSize(aoSampler, 0);
    vec2 samplePosition = uv * vec2(extent) - 0.5;
    #ifdef MOBILE_LOW
    ivec2 base = ivec2(floor(samplePosition));
    const int TapCount = 4;
    #else
    ivec2 base = ivec2(floor(samplePosition + 0.5));
    const int TapCount = 9;
    #endif
    float tolerance = DepthTolerance(depth);
    float totalWeight = 0.0;
    float visibility = 0.0;
    for (int i = 0; i < TapCount; ++i)
    {
      #ifdef MOBILE_LOW
      ivec2 offset = ivec2(i % 2, i / 2);
      #else
      ivec2 offset = ivec2(i % 3 - 1, i / 3 - 1);
      #endif
      vec2 delta = vec2(base + offset) - samplePosition;
      float spatialWeight = exp2(-1.8 * dot(delta, delta));
      ivec2 pixel = clamp(base + offset, ivec2(0), extent - 1);
      vec2 tap = texelFetch(aoSampler, pixel, 0).rg;
      float depthDistance = (tap.y - depth) / tolerance;
      float weight = spatialWeight * exp2(-4.0 * depthDistance * depthDistance);
      totalWeight += weight;
      visibility += tap.x * weight;
    }
    // A thin surface can be missing from the half-resolution AO buffer.
    float ao = (visibility + 0.01) / (totalWeight + 0.01);
    #ifdef MOBILE_LOW
    // The forward colour also contains direct light. Bound the contact
    // darkening and use opaque alpha for the premultiplied multiply blend.
    outColor = vec4(vec3(max(0.64, ao)), 1.0);
    #else
    outColor = vec4(ao);
    #endif
  }
  #else
  layout(set=1, binding=0) uniform PostProcessDataUBO
  {
    float occlusionRadius;
    float occlusionPower;
    float occlusionAttenuation;
    float occlusionBias;
    float normalBias;
  } data;
  layout(set=1, binding=2) uniform sampler2D noiseSampler;

  #ifdef MOBILE_LOW
  const int NumSamples = 4;
  const int NumDirections = 4;
  const vec2 Directions[NumDirections] = vec2[](
    vec2(1.0, 0.0), vec2(0.0, 1.0), vec2(-1.0, 0.0), vec2(0.0, -1.0));
  #elif defined(HIGH)
  const int NumSamples = 16;
  const int NumDirections = 12;
  const vec2 Directions[NumDirections] = vec2[](
    vec2(1.0, 0.0), vec2(0.8660254, 0.5), vec2(0.5, 0.8660254), vec2(0.0, 1.0),
    vec2(-0.5, 0.8660254), vec2(-0.8660254, 0.5), vec2(-1.0, 0.0),
    vec2(-0.8660254, -0.5), vec2(-0.5, -0.8660254), vec2(0.0, -1.0),
    vec2(0.5, -0.8660254), vec2(0.8660254, -0.5));
  #else
  const int NumSamples = 8;
  const int NumDirections = 8;
  const float diagonal = 0.70710678;
  const vec2 Directions[NumDirections] = vec2[](
    vec2(1.0, 0.0), vec2(diagonal, diagonal), vec2(0.0, 1.0), vec2(-diagonal, diagonal),
    vec2(-1.0, 0.0), vec2(-diagonal, -diagonal), vec2(0.0, -1.0), vec2(diagonal, -diagonal));
  #endif

  vec3 GetViewPosition(vec2 framebufferUv, float depth)
  {
    vec2 projectionUv = FramebufferUvToSceneProjectionUv(framebufferUv);
    vec3 ray = (frame.invProjection * vec4(projectionUv * 2.0 - 1.0, 1.0, 1.0)).xyz;
    return ray * (depth / -ray.z);
  }

  ivec2 DepthPixel(vec2 sampleUv, ivec2 extent)
  {
    return clamp(ivec2(floor(sampleUv * vec2(extent))), ivec2(0), extent - 1);
  }

  vec2 PixelUv(ivec2 pixel, ivec2 extent)
  {
    return (vec2(pixel) + 0.5) / vec2(extent);
  }

  vec3 GetViewNormal(ivec2 pixel, ivec2 extent, float depth, vec3 center)
  {
    vec3 tangents[2];
    for (int axis = 0; axis < 2; ++axis)
    {
      ivec2 step = ivec2(1 - axis, axis);
      ivec2 low = max(pixel - step, ivec2(0));
      ivec2 high = min(pixel + step, extent - 1);
      float lowDepth = texelFetch(depthSampler, low, 0).r;
      float highDepth = texelFetch(depthSampler, high, 0).r;
      float lowDistance = low != pixel && IsSceneDepth(lowDepth) ? abs(depth - lowDepth) : 1e20;
      float highDistance = high != pixel && IsSceneDepth(highDepth) ? abs(depth - highDepth) : 1e20;
      if (min(lowDistance, highDistance) >= 1e20)
      {
        return normalize(-center);
      }
      tangents[axis] = lowDistance < highDistance ?
        center - GetViewPosition(PixelUv(low, extent), lowDepth) :
        GetViewPosition(PixelUv(high, extent), highDepth) - center;
    }
    vec3 normal = cross(tangents[0], tangents[1]);
    if (dot(normal, normal) < 1e-14)
    {
      return normalize(-center);
    }
    normal = normalize(normal);
    return faceforward(normal, center, normal);
  }

  void main()
  {
    ivec2 extent = textureSize(depthSampler, 0);
    ivec2 pixel = DepthPixel(uv, extent);
    float depth = texelFetch(depthSampler, pixel, 0).r;
    outColor = vec4(1.0, 0.0, 0.0, 1.0);
    if (!IsSceneDepth(depth))
    {
      return;
    }
    outColor.g = depth;

    #ifdef MOBILE_LOW
    if (depth >= ContactRange)
    {
      return;
    }
    const float maxRadiusPixels = 64.0;
    #elif defined(HIGH)
    const float maxRadiusPixels = 396.0;
    #else
    const float maxRadiusPixels = 192.0;
    #endif
    float radiusPixels = min(maxRadiusPixels,
      0.5 * float(extent.y) * abs(frame.projection[1][1]) * data.occlusionRadius / depth);
    if (radiusPixels < 1.0)
    {
      return;
    }
    vec2 centerUv = PixelUv(pixel, extent);
    vec3 position = GetViewPosition(centerUv, depth);
    vec3 normal = GetViewNormal(pixel, extent, depth, position);
    position += normal * data.normalBias;
    vec2 noise = textureLod(noiseSampler, vec2(pixel) / vec2(textureSize(noiseSampler, 0)), 0.0).xy;
    float angle = noise.x * (2.0 * PI / float(NumDirections));
    float sinAngle = sin(angle);
    float cosAngle = cos(angle);
    mat2 rotation = mat2(cosAngle, sinAngle, -sinAngle, cosAngle);
    float invRadiusSquared = 1.0 / (data.occlusionRadius * data.occlusionRadius);
    float occlusion = 0.0;

    for (int direction = 0; direction < NumDirections; ++direction)
    {
      vec2 screenRay = rotation * Directions[direction] / vec2(extent);
      // Stagger radial samples across rays without changing the pattern between frames.
      float jitter = fract(noise.y + float(direction) * 0.61803399) - 0.5;
      float horizon = clamp(data.occlusionBias, 0.0, 1.0);
      // NumSamples must be a multiple of four.
      // Four independent depth reads per iteration. A repeated pixel cannot
      // raise the running horizon twice, so it needs no separate skip branch.
      for (int step = 0; step < NumSamples; step += 4)
      {
        vec4 t = clamp((vec4(0, 1, 2, 3) + float(step) + jitter) / float(NumSamples - 1), 0.0, 1.0);
        vec4 distancePixels = mix(vec4(1.0), vec4(radiusPixels), t * t);
        if (step == 0) distancePixels.x = 1.0;
        vec4 u = centerUv.x + screenRay.x * distancePixels;
        vec4 v = centerUv.y + screenRay.y * distancePixels;
        vec4 edge = min(min(u, v), min(1.0 - u, 1.0 - v));
        if (edge.x < 0.0) break;
        ivec4 x = clamp(ivec4(u * float(extent.x)), ivec4(0), ivec4(extent.x - 1));
        ivec4 y = clamp(ivec4(v * float(extent.y)), ivec4(0), ivec4(extent.y - 1));
        vec4 z = vec4(texelFetch(depthSampler, ivec2(x.x, y.x), 0).r,
                      texelFetch(depthSampler, ivec2(x.y, y.y), 0).r,
                      texelFetch(depthSampler, ivec2(x.z, y.z), 0).r,
                      texelFetch(depthSampler, ivec2(x.w, y.w), 0).r);
        // Exclude sky and non-finite depths before arithmetic (NaN * 0 is still NaN).
        vec4 validDepth = vec4(greaterThan(z, vec4(0.0))) * vec4(lessThan(z, vec4(frame.cameraZNearZFar.y * 0.999)));
        z = mix(vec4(depth), z, greaterThan(validDepth, vec4(0.0)));

        vec4 clipX = (vec4(x) + 0.5) / float(extent.x) * 2.0 - 1.0;
        vec4 clipY = (1.0 - (vec4(y) + 0.5) / float(extent.y)) * 2.0 - 1.0;
        vec4 rayX = frame.invProjection[0].x * clipX + frame.invProjection[1].x * clipY +
          frame.invProjection[2].x + frame.invProjection[3].x;
        vec4 rayY = frame.invProjection[0].y * clipX + frame.invProjection[1].y * clipY +
          frame.invProjection[2].y + frame.invProjection[3].y;
        vec4 rayZ = frame.invProjection[0].z * clipX + frame.invProjection[1].z * clipY +
          frame.invProjection[2].z + frame.invProjection[3].z;
        vec4 scale = z / -rayZ;
        vec4 dx = rayX * scale - position.x;
        vec4 dy = rayY * scale - position.y;
        vec4 dz = -z - position.z;
        vec4 d2 = dx * dx + dy * dy + dz * dz;
        vec4 remaining = max(1.0 - d2 * invRadiusSquared, vec4(0.0));
        vec4 blocker = (normal.x * dx + normal.y * dy + normal.z * dz) * inversesqrt(max(d2, vec4(1e-6)));
        // Mask invalid samples before the inclusive prefix maximum. Each
        // lane contributes only its rise above all earlier samples on the ray.
        vec4 valid = vec4(greaterThanEqual(min(u, v), vec4(0.0))) * vec4(lessThan(max(u, v), vec4(1.0)));
        valid *= validDepth;
        valid *= vec4(greaterThan(d2, vec4(1e-6))) * vec4(greaterThan(remaining, vec4(0.0)));
        vec4 peak = max(vec4(horizon), blocker * valid);
        peak = max(peak, peak.xxyz);
        peak.zw = max(peak.zw, peak.xy);
        vec4 rise = peak - vec4(horizon, peak.xyz);
        vec4 weight = data.occlusionAttenuation == 1.0 ? remaining :
          pow(max(remaining, vec4(1e-20)), vec4(data.occlusionAttenuation));
        occlusion += dot(rise, weight * (1.0 - abs(dz) / data.occlusionRadius));
        horizon = peak.w;
      }
    }

    outColor.r = pow(clamp(1.0 - occlusion / float(NumDirections), 0.0, 1.0), data.occlusionPower);
    #ifdef MOBILE_LOW
    outColor.r = mix(outColor.r, 1.0, smoothstep(28.0, ContactRange, depth));
    #endif
  }
  #endif
