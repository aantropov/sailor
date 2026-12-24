---
includes:
- Shaders/Constants.glsl
- Shaders/Math.glsl
- Shaders/Temporal.glsl

glslCommon: |
  #version 460

glslVertex: |
  layout(location=DefaultPositionBinding) in vec3 inPosition;
  void main()
  {
    gl_Position = vec4(inPosition, 1.0);
  }

glslFragment: |
  layout(set=1, binding=0) uniform TemporalData
  {
    float historyWeight;
    float varianceGamma;
    float historyFrames;
  } data;
  layout(set=1, binding=1) uniform sampler2D depthSampler;
  layout(set=1, binding=2) uniform sampler2D colorSampler;
  layout(set=1, binding=3) uniform sampler2D motionSampler;
  layout(set=1, binding=4) uniform sampler2D historySampler;
  layout(set=1, binding=5) uniform sampler2D historyDepthSampler;
  layout(location=0) out vec4 outColor;

  vec3 ToYCoCg(vec3 rgb)
  {
    float t = (rgb.r + rgb.b) * 0.5;
    return vec3((t + rgb.g) * 0.5, (rgb.r - rgb.b) * 0.5, (rgb.g - t) * 0.5);
  }

  vec3 ToRGB(vec3 v)
  {
    return vec3(v.x + v.y - v.z, v.x + v.z, v.x - v.y - v.z);
  }

  // Five bilinear taps approximate a cubic reconstruction without
  // repeatedly low-pass filtering fine edges during subpixel camera motion.
  vec3 SampleHistory(vec2 uv, vec2 size, float moving)
  {
    vec2 p = uv * size - 0.5;
    vec2 f = fract(p);
    float slope = mix(0.72, 0.5, moving);
    vec2 a = -slope * f * (1.0 - f) * (1.0 - f);
    vec2 d = -slope * (1.0 - f) * f * f;
    vec2 mid = 1.0 - a - d;
    vec2 c = f * (slope + f * ((3.0 - 2.0 * slope) + (slope - 2.0) * f));
    vec2 base = floor(p) + 0.5;
    vec2 centre = (base + c / mid) / size;
    vec2 left = (base - 1.0) / size;
    vec2 right = (base + 2.0) / size;
    vec3 value = textureLod(historySampler, centre, 0.0).rgb * mid.x * mid.y;
    value += textureLod(historySampler, vec2(left.x, centre.y), 0.0).rgb * a.x * mid.y;
    value += textureLod(historySampler, vec2(right.x, centre.y), 0.0).rgb * d.x * mid.y;
    value += textureLod(historySampler, vec2(centre.x, left.y), 0.0).rgb * a.y * mid.x;
    value += textureLod(historySampler, vec2(centre.x, right.y), 0.0).rgb * d.y * mid.x;
    return max(value / (mid.x + mid.y - mid.x * mid.y), vec3(0.0));
  }

  vec3 ClipHistory(ivec2 pixel, vec3 history, inout vec3 current, float moving)
  {
    vec3 low = current, high = current, mean = vec3(0), moment = vec3(0);
    // Reconstruct a moving pixel at its centre while collecting the local HDR range.
    vec2 shift = ProjectionOffset(frame.projection) * vec2(0.5, -0.5) * vec2(frame.viewportSize);
    shift = clamp(shift, vec2(-0.5), vec2(0.5));
    vec3 filtered = vec3(0.0);
    for(int y = -1; y <= 1; ++y)
    {
      for(int x = -1; x <= 1; ++x)
      {
        ivec2 p = clamp(pixel + ivec2(x, y), ivec2(0), frame.viewportSize - 1);
        vec3 tap = ToYCoCg(texelFetch(colorSampler, p, 0).rgb);
        vec2 d = vec2(x, y) - shift;
        vec2 k = max(vec2(0.0), 1.0 - abs(d));
        float w = k.x * k.y;
        filtered += tap * w;
        low = min(low, tap);
        high = max(high, tap);
        mean += tap;
        moment += tap * tap;
      }
    }
    mean *= 1.0 / 9.0;
    vec3 sigma = sqrt(max(moment * (1.0 / 9.0) - mean * mean, vec3(0)));
    // Reconstruct high-contrast subpixel coverage even with a stationary camera.
    float contrast = (high.x - low.x) / max(high.x, 0.001);
    float edge = smoothstep(0.35, 0.88, contrast);
    current = mix(current, filtered, mix(0.96 * edge, 0.6, moving));
    // Limit contrast recovery so bright windows cannot create a dark outline.
    float detail = clamp(current.x - mean.x, -0.33 * current.x, 0.33 * current.x);
    current *= 1.0 + (0.22 + 0.21 * moving) * (detail / max(current.x, 0.001));
    vec3 range = mix(2.4, data.varianceGamma, moving) * sigma;
    low = max(low, mean - range);
    high = min(high, mean + range);
    return clamp(history, low, high);
  }

  bool DepthMatches(ivec2 p, float predicted, bool sky)
  {
    p = clamp(p, ivec2(0), frame.viewportSize - 1);
    float oldDepth = texelFetch(historyDepthSampler, p, 0).x;
    bool oldSky = !(oldDepth > 0.0 && oldDepth < previousFrame.cameraZNearZFar.y * 0.999);
    return sky ? oldSky : !oldSky && abs(oldDepth - predicted) <= max(0.075, predicted * 0.025);
  }

  void main()
  {
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    vec4 source = texelFetch(colorSampler, pixel, 0);
    outColor = source;
    if(data.historyFrames < 0.5) return;

    vec2 size = vec2(frame.viewportSize);
    vec2 uv = (vec2(pixel) + 0.5) / size;
    float depth = texelFetch(depthSampler, pixel, 0).x;
    // Static geometry at different depths has different motion under translation.
    // Keep the foreground velocity across a subpixel wire, even on jitter phases
    // where the centre sample sees only the surface behind it.
    vec3 translation = frame.cameraPosition.xyz - previousFrame.cameraPosition.xyz;
    float travel = length(translation) * abs(frame.projection[1].y) * size.y * 0.5;
    ivec2 owner = pixel;
    float backdrop = depth;
    // Bound the displacement to the reconstruction footprint. Skip sky,
    // pure rotation and fast foreground motion.
    const float reach = 1.5;
    if(travel > 0.01 && travel < reach * depth && depth < frame.cameraZNearZFar.y * 0.999)
    {
      // A centred cross keeps ownership independent of the jitter phase.
      for(int i = 0; i < 4; ++i)
      {
        int stepSign = i < 2 ? -1 : 1;
        ivec2 stepDir = (i & 1) == 0 ? ivec2(stepSign, 0) : ivec2(0, stepSign);
        ivec2 tap = clamp(pixel + stepDir, ivec2(0), frame.viewportSize - 1);
        float z = texelFetch(depthSampler, tap, 0).x;
        backdrop = max(backdrop, z);
        if(z < depth * 0.975 && z * reach > travel)
        {
          owner = tap;
          depth = z;
        }
      }
    }
    bool sky = !(depth > 0.0 && depth < frame.cameraZNearZFar.y * 0.999);
    // Reproject the sky as a direction, discarding camera translation at infinity.
    vec2 ndc = FramebufferUvToSceneProjectionUv(uv) * 2.0 - 1.0;
    vec3 ray = (frame.invProjection * vec4(ndc, 1.0, 1.0)).xyz;
    float invZ = sky ? 0.0 : 1.0 / depth;
    vec3 worldRay = transpose(mat3(frame.view)) * (ray / -ray.z);
    vec3 offset = translation * invZ;
    vec3 priorRay = mat3(previousFrame.view) * (worldRay + offset);
    vec4 oldClip = previousFrame.projection * vec4(priorRay, invZ);
    if(oldClip.w <= 0.00001) return;

    vec4 motion = texelFetch(motionSampler, owner, 0);
    vec2 camera = (ndc - oldClip.xy / oldClip.w) * vec2(0.5, -0.5);
    vec2 rasterVelocity = motion.xy + camera * (1.0 - clamp(motion.a, 0.0, 1.0));
    vec2 velocity = RemoveProjectionJitter(rasterVelocity);
    float speed = length(velocity * size);
    // Panning moves every depth layer together. Preserve coverage across
    // jitter phases while parallax and independently moving objects still
    // shorten the history on silhouettes.
    float relativeSpeed = length((rasterVelocity - camera) * size);
    float parallax = travel * invZ;
    float penalty = mix(0.26, 0.45, smoothstep(0.7, reach, parallax));
    float separation = max(relativeSpeed, parallax * penalty);
    float moving = max(smoothstep(0.10, 1.8, speed), smoothstep(0.05, 0.5, separation));
    // On camera-driven silhouettes, resolve coverage over several jitter phases.
    float coverage = sky ? 0.0 : smoothstep(0.04, 0.18, (backdrop - depth) * invZ)
        * (1.0 - smoothstep(0.03, 0.24, relativeSpeed))
        * (1.0 - smoothstep(0.76, reach, max(speed, parallax)));
    moving *= 1.0 - 0.83 * coverage;
    vec2 priorUV = uv - velocity;
    if(any(isnan(priorUV)) || any(lessThan(priorUV, vec2(0))) || any(greaterThanEqual(priorUV, vec2(1)))) return;

    // Depth is a raster sample. Only colour has already been resolved at the pixel centre.
    float predicted = sky ? 0.0 : depth * oldClip.w;
    // Validate the depth at the selected tap, but resolve colour at the centre.
    vec2 raster = vec2(owner) + 0.5 - rasterVelocity * size;
    if(!DepthMatches(ivec2(raster), predicted, sky))
    {
      // At slowly moving silhouettes a sample can cross an edge between jitter phases.
      ivec2 p = ivec2(floor(raster - 0.5));
      if(speed > 2.0) return;
      bool valid = DepthMatches(p, predicted, sky) || DepthMatches(p + ivec2(1, 0), predicted, sky) ||
        DepthMatches(p + ivec2(0, 1), predicted, sky) || DepthMatches(p + ivec2(1), predicted, sky);
      if(!valid)
      {
        // A subpixel bar can miss the entire prior footprint. Keep history only
        // when the prior surface is still present immediately beside this sample.
        if(speed > 1.25 || separation > 0.25) return;
        float oldZ = texelFetch(historyDepthSampler, clamp(ivec2(raster), ivec2(0), frame.viewportSize - 1), 0).x;
        float tolerance = max(0.075, abs(oldZ) * 0.025);
        bool adjacent = false;
        for(int i = 0; i < 4; ++i)
        {
          int signum = i < 2 ? -1 : 1;
          ivec2 stepDir = (i & 1) == 0 ? ivec2(signum,0) : ivec2(0,signum);
          ivec2 tap = clamp(pixel + stepDir, ivec2(0), frame.viewportSize - 1);
          adjacent = adjacent || abs(texelFetch(depthSampler, tap, 0).x - oldZ) <= tolerance;
        }
        if(!adjacent) return;
      }
    }

    vec3 previous = speed < 0.01 ? texelFetch(historySampler, pixel, 0).rgb : SampleHistory(priorUV, size, moving);
    vec3 current = ToYCoCg(source.rgb);
    vec3 clipped = ClipHistory(pixel, ToYCoCg(previous), current, moving);
    float change = abs(current.x - clipped.x) / max(max(current.x, clipped.x), 0.001);
    float stableWeight = sqrt(max(data.historyWeight, 0.0));
    float weight = mix(stableWeight, data.historyWeight * 0.75, moving);
    // A new history contains too few samples for full feedback.
    weight = mix(weight, stableWeight, coverage);
    weight = min(weight, data.historyFrames / (data.historyFrames + 1.0));
    weight *= 1.0 - 0.52 * moving * smoothstep(0.33, 0.95, change);
    outColor = vec4(max(ToRGB(mix(current, clipped, clamp(weight, 0.0, 0.98))), vec3(0.0)), source.a);
  }
