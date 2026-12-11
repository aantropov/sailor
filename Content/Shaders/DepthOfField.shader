---
includes:
- Shaders/Constants.glsl
defines: [PREFILTER, NEAR, COMPOSITE, NEAR_ONLY]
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

  layout(set=1, binding=0) uniform LensParameters
  {
  #ifdef NEAR_ONLY
    vec4 lens; // Sharp distance, fully blurred distance, unused, max radius at 1080p.
  #else
    vec4 lens; // Focus distance in metres, f-number, sensor height in mm, max radius at 1080p.
  #endif
  } data;

  layout(location=0) in vec2 uv;
  layout(location=0) out vec4 outColor;

  float MaxRadius()
  {
    return clamp(data.lens.w, 0.0, 24.0) * float(frame.viewportSize.y) / 1080.0;
  }

  #if defined(PREFILTER) || defined(COMPOSITE)
  layout(set=1, binding=1) uniform sampler2D colorSampler;
  layout(set=1, binding=2) uniform sampler2D depthSampler;

  float CircleOfConfusion(float depth)
  {
  #ifdef NEAR_ONLY
    if (!(depth > 0.0))
    {
      return 0.0;
    }
    float sharpDistance = max(data.lens.x, 0.02);
    float blurDistance = clamp(data.lens.y, 0.01, sharpDistance - 0.01);
    return -MaxRadius() * (1.0 - smoothstep(blurDistance, sharpDistance, depth));
  #else
    // Scene depth is already linear and in metres. Derive focal length from
    // the camera projection so zoom and sensor size describe the same lens.
    float sensorHeight = max(data.lens.z, 1.0) * 0.001;
    float focalLength = 0.5 * sensorHeight * abs(frame.projection[1][1]);
    float focusDistance = max(data.lens.x, max(frame.cameraZNearZFar.x, focalLength + 0.01));
    float apertureDiameter = focalLength / max(data.lens.y, 0.7);
    float depthMetres = depth > 0.0 ? depth : frame.cameraZNearZFar.y;
    float sensorRadius = 0.5 * apertureDiameter * focalLength / (focusDistance - focalLength) *
      (depthMetres - focusDistance) / max(depthMetres, 0.01);
    float radius = sensorRadius * float(frame.viewportSize.y) / sensorHeight;
    return clamp(radius, -MaxRadius(), MaxRadius());
  #endif
  }
  #endif

  #if defined(PREFILTER)
  void main()
  {
    ivec2 extent = textureSize(depthSampler, 0);
    ivec2 base = ivec2(floor(uv * vec2(extent) - 0.5));
    float depths[4];
    float nearestDepth = frame.cameraZNearZFar.y;
    for (int i = 0; i < 4; ++i)
    {
      ivec2 pixel = clamp(base + ivec2(i & 1, i >> 1), ivec2(0), extent - 1);
      float depth = texelFetch(depthSampler, pixel, 0).r;
      depths[i] = depth > 0.0 ? depth : frame.cameraZNearZFar.y;
      nearestDepth = min(nearestDepth, depths[i]);
    }

    float coc = CircleOfConfusion(nearestDepth);
  #ifdef NEAR_ONLY
    if (coc >= -0.325)
    {
      outColor = vec4(0.0);
      return;
    }
  #endif

    // Keep a foreground silhouette from being baked into the background layer.
    float tolerance = max(0.04, nearestDepth * 0.06);
    vec3 color = vec3(0.0);
    float weight = 0.0;
    for (int i = 0; i < 4; ++i)
    {
      ivec2 pixel = clamp(base + ivec2(i & 1, i >> 1), ivec2(0), extent - 1);
      float tapWeight = 1.0 - smoothstep(tolerance, tolerance * 2.0, depths[i] - nearestDepth);
      color += texelFetch(colorSampler, pixel, 0).rgb * tapWeight;
      weight += tapWeight;
    }
    outColor = vec4(color / max(weight, 1.0), 0.5 * coc);
  }
  #elif defined(COMPOSITE)
  layout(set=1, binding=3) uniform sampler2D farBlurSampler;
  layout(set=1, binding=4) uniform sampler2D nearBlurSampler;

  void main()
  {
    vec4 source = textureLod(colorSampler, uv, 0.0);
    float depth = textureLod(depthSampler, uv, 0.0).r;
    float coc = CircleOfConfusion(depth);
    vec4 farBlur = textureLod(farBlurSampler, uv, 0.0);
    vec4 nearBlur = textureLod(nearBlurSampler, uv, 0.0);
    // Both half-resolution layers carry premultiplied weights so bilinear
    // upsampling does not pull foreground color into a background blur.
    float farWeight = smoothstep(0.65, 2.5, coc);
    vec3 background = source.rgb * (1.0 - farWeight * farBlur.a) + farBlur.rgb * farWeight;
    outColor = vec4(background * (1.0 - nearBlur.a) + nearBlur.rgb, source.a);
  }
  #else
  layout(set=1, binding=1) uniform sampler2D lensSampleSampler;

  // Interleaved rings approximate a six-bladed aperture with rounded corners.
  // Offsets and radius are in half-resolution pixels in the gather passes.
  const vec2 Aperture[19] = vec2[](
    vec2(0.0, 0.0),
    vec2(0.45, 0.0), vec2(0.225, 0.3897), vec2(-0.225, 0.3897),
    vec2(-0.45, 0.0), vec2(-0.225, -0.3897), vec2(0.225, -0.3897),
    vec2(0.7688, 0.4439), vec2(0.0, 0.8878), vec2(-0.7688, 0.4439),
    vec2(-0.7688, -0.4439), vec2(0.0, -0.8878), vec2(0.7688, -0.4439),
    vec2(0.99, 0.0), vec2(0.495, 0.8574), vec2(-0.495, 0.8574),
    vec2(-0.99, 0.0), vec2(-0.495, -0.8574), vec2(0.495, -0.8574));

  void main()
  {
    ivec2 extent = textureSize(lensSampleSampler, 0);
    ivec2 pixel = clamp(ivec2(uv * vec2(extent)), ivec2(0), extent - 1);
    vec4 center = texelFetch(lensSampleSampler, pixel, 0);
    outColor = vec4(0.0);

    #ifdef NEAR
    // Search at the maximum radius because a defocused foreground object
    // can cover an otherwise sharp pixel behind its silhouette.
    float radius = 0.5 * MaxRadius();
    #else
    float radius = center.a;
    #endif
    if (radius < 0.325)
    {
      return;
    }

    vec3 color = vec3(0.0);
    float totalWeight = 0.0;
    for (int i = 0; i < Aperture.length(); ++i)
    {
      #ifdef NEAR
      // Retain close taps even when searching further for foreground spill.
      float gatherRadius = i < 7 ? min(radius, max(2.0, -center.a / 0.65)) : radius;
      #else
      float gatherRadius = radius;
      #endif
      vec2 offset = Aperture[i] * gatherRadius;
      ivec2 tapPixel = clamp(pixel + ivec2(round(offset)), ivec2(0), extent - 1);
      vec4 tap = texelFetch(lensSampleSampler, tapPixel, 0);
      #ifdef NEAR
      // A foreground disk can spread behind itself but cannot cover a
      // closer object, even when they are both out of focus.
      float side = smoothstep(0.2, 0.75, -tap.a) *
        (1.0 - smoothstep(0.5, 1.5, tap.a - center.a));
      float tapRadius = -tap.a;
      #else
      float side = smoothstep(0.15, 0.65, tap.a);
      float tapRadius = tap.a;
      #endif
      float support = clamp(tapRadius - length(offset) + 0.75, 0.0, 1.0);
      float weight = side * support;
      color += tap.rgb * weight;
      totalWeight += weight;
    }
    if (totalWeight > 0.0001)
    {
      #ifdef NEAR
      float ownCoverage = smoothstep(0.325, 1.25, -center.a);
      float spread = 1.0 - exp2(-2.5 * totalWeight / float(Aperture.length()));
      float coverage = max(ownCoverage, spread);
      #else
      float coverage = 1.0;
      #endif
      outColor = vec4(color * (coverage / totalWeight), coverage);
    }
  }
  #endif
