---
includes:
- Shaders/Constants.glsl
- Shaders/Math.glsl
defines: [UPSAMPLE, HIGH, BLUR_HORIZONTAL, BLUR_VERTICAL]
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

  float DepthTolerance(float depth)
  {
    return clamp(depth * 0.018, 0.06, 0.5);
  }

  #if defined(BLUR_HORIZONTAL) || defined(BLUR_VERTICAL)
  layout(set=1, binding=2) uniform sampler2D aoSampler;

  float BlurWeight(float sampleDepth, float centerDepth, float inverseTolerance)
  {
    const float agreement = max(0.0, 1.0 - abs(sampleDepth - centerDepth) * inverseTolerance);
    return 0.65 * agreement * agreement;
  }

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
    vec2 left = texelFetch(aoSampler, max(pixel - axis, ivec2(0)), 0).rg;
    vec2 right = texelFetch(aoSampler, min(pixel + axis, extent - 1), 0).rg;
    const float inverseTolerance = 1.0 / DepthTolerance(center.y);
    float leftWeight = BlurWeight(left.y, center.y, inverseTolerance);
    float rightWeight = BlurWeight(right.y, center.y, inverseTolerance);
    float visibility = (center.x + left.x * leftWeight + right.x * rightWeight) /
      (1.0 + leftWeight + rightWeight);
    outColor = vec4(visibility, center.y, 0.0, 1.0);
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
    ivec2 extent = textureSize(aoSampler, 0);
    vec2 samplePosition = uv * vec2(extent) - 0.5;
    #ifdef HIGH
    ivec2 base = ivec2(floor(samplePosition + 0.5));
    const int TapCount = 9;
    #else
    ivec2 base = ivec2(floor(samplePosition));
    vec2 fraction = fract(samplePosition);
    const int TapCount = 4;
    #endif
    float tolerance = DepthTolerance(depth);
    float totalWeight = 0.0;
    float visibility = 0.0;
    for (int i = 0; i < TapCount; ++i)
    {
      #ifdef HIGH
      ivec2 offset = ivec2(i % 3 - 1, i / 3 - 1);
      vec2 delta = vec2(base + offset) - samplePosition;
      float spatialWeight = exp2(-1.8 * dot(delta, delta));
      #else
      ivec2 offset = ivec2(i & 1, i >> 1);
      vec2 bilinear = mix(1.0 - fraction, fraction, vec2(offset));
      float spatialWeight = bilinear.x * bilinear.y;
      #endif
      ivec2 pixel = clamp(base + offset, ivec2(0), extent - 1);
      vec2 tap = texelFetch(aoSampler, pixel, 0).rg;
      float depthDistance = (tap.y - depth) / tolerance;
      float weight = spatialWeight * exp2(-4.0 * depthDistance * depthDistance);
      totalWeight += weight;
      visibility += tap.x * weight;
    }
    // A thin surface can be missing from the half-resolution AO buffer.
    outColor = vec4((visibility + 0.01) / (totalWeight + 0.01));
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

  #ifdef HIGH
  const int NumSamples = 12;
  const int NumDirections = 12;
  const vec2 Directions[NumDirections] = vec2[](
    vec2(1.0, 0.0), vec2(0.8660254, 0.5), vec2(0.5, 0.8660254), vec2(0.0, 1.0),
    vec2(-0.5, 0.8660254), vec2(-0.8660254, 0.5), vec2(-1.0, 0.0),
    vec2(-0.8660254, -0.5), vec2(-0.5, -0.8660254), vec2(0.0, -1.0),
    vec2(0.5, -0.8660254), vec2(0.8660254, -0.5));
  #else
  const int NumSamples = 4;
  const int NumDirections = 6;
  const vec2 Directions[NumDirections] = vec2[](
    vec2(1.0, 0.0), vec2(0.5, 0.8660254), vec2(-0.5, 0.8660254),
    vec2(-1.0, 0.0), vec2(-0.5, -0.8660254), vec2(0.5, -0.8660254));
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

    #ifdef HIGH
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
      float horizon = data.occlusionBias;
      ivec2 lastPixel = pixel;

      for (int step = 0; step < NumSamples; ++step)
      {
        float t = clamp((float(step) + noise.y - 0.5) / float(NumSamples - 1), 0.0, 1.0);
        float distancePixels = step == 0 ? 1.0 : mix(1.0, radiusPixels, t * t);
        ivec2 tap = DepthPixel(centerUv + screenRay * distancePixels, extent);
        if (tap == lastPixel)
        {
          continue;
        }
        lastPixel = tap;
        float tapDepth = texelFetch(depthSampler, tap, 0).r;
        if (!IsSceneDepth(tapDepth))
        {
          continue;
        }
        vec3 delta = GetViewPosition(PixelUv(tap, extent), tapDepth) - position;
        float distanceSquared = dot(delta, delta);
        float remaining = 1.0 - distanceSquared * invRadiusSquared;
        if (distanceSquared <= 1e-6 || remaining <= 0.0)
        {
          continue;
        }
        float blocker = dot(normal, delta) * inversesqrt(distanceSquared);
        if (blocker > horizon)
        {
          float weight = pow(remaining, data.occlusionAttenuation) *
            (1.0 - abs(delta.z) / data.occlusionRadius);
          occlusion += (blocker - horizon) * weight;
          horizon = blocker;
        }
      }
    }

    outColor.r = pow(clamp(1.0 - occlusion / float(NumDirections), 0.0, 1.0), data.occlusionPower);
  }
  #endif
