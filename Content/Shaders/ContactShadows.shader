---
includes:
- Shaders/Constants.glsl
- Shaders/Math.glsl
- Shaders/Lighting.glsl
glslCommon: |
  #version 460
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
  layout(set=1, binding=0) uniform ContactSettings
  {
    vec4 trace; // Receiver distance, ray length, bias, thickness in metres.
    vec4 quality; // Strength and number of steps.
  } data;
  layout(set=1, binding=1) uniform sampler2D linearDepthSampler;
  layout(std430, set=2, binding=0) readonly buffer LightDataSSBO
  {
    LightData instance[];
  } light;
  layout(location=0) in vec2 uv;
  layout(location=0) out vec4 outColor;

  float FetchDepth(ivec2 size, vec2 coord)
  {
    return texelFetch(linearDepthSampler,
      clamp(ivec2(coord * vec2(size)), ivec2(0), size - 1), 0).r;
  }

  void main()
  {
    // R is visibility and G is the positive view depth of the receiver.
    outColor = vec4(1.0, 0.0, 0.0, 1.0);
    if (data.quality.x <= 0.0 || data.trace.x <= 0.0)
      return;

    ivec2 extent = textureSize(linearDepthSampler, 0);
    float depth = FetchDepth(extent, uv);
    if (depth <= 0.0 || isnan(depth) || isinf(depth) || depth >= data.trace.x)
      return;

    vec2 projectionUv = FramebufferUvToSceneProjectionUv(uv);
    vec4 direction = frame.invProjection * vec4(projectionUv * 2.0 - 1.0, 1.0, 1.0);
    vec3 receiver = direction.xyz * (depth / -direction.z);
    float cameraDistance = length(receiver);
    if (cameraDistance >= data.trace.x)
      return;

    // Only the directional shadow owner has a shadow type.
    for (uint index = 0u; index < uint(light.instance.length()); ++index)
    {
      LightData sun = light.instance[index];
      if (sun.type != 0u || sun.shadowType == SHADOW_TYPE_NONE)
        continue;

      vec3 ray = mat3(frame.view) * -sun.direction * data.trace.y;
      vec4 clipOrigin = frame.projection * vec4(receiver, 1.0);
      vec4 clipRay = frame.projection * vec4(ray, 0.0);
      float occlusion = 0.0;
      uint steps = uint(clamp(data.quality.y, 1.0, 64.0));
      for (uint i = 1u; i <= steps; ++i)
      {
        float t = float(i) / float(steps);
        // Concentrate samples near the receiver to resolve individual blades.
        float travel = t * mix(0.3, 1.0, t);
        vec4 clip = clipOrigin + travel * clipRay;
        if (clip.w <= 0.0 || clip.z < 0.0 || clip.z > clip.w)
          break;
        vec2 rayUv = clip.xy / clip.w * vec2(.5, -.5) + .5;
        if (any(lessThan(rayUv, vec2(0.0))) || any(greaterThanEqual(rayUv, vec2(1.0))))
          break;

        float blockerDepth = FetchDepth(extent, rayUv);
        float separation = -(receiver.z + travel * ray.z) - blockerDepth;
        if (blockerDepth > 0.0 && separation > data.trace.z && separation < data.trace.w)
        {
          float fraction = (separation - data.trace.z) / (data.trace.w - data.trace.z);
          float hit = smoothstep(0.0, .1, fraction) * (1.0 - smoothstep(.5, 1.0, fraction));
          occlusion = max(occlusion, hit * (1.0 - smoothstep(.5, 1.0, travel)));
        }
      }
      float fade = 1.0 - smoothstep(data.trace.x * .60, data.trace.x, cameraDistance);
      outColor.rg = vec2(1.0 - data.quality.x * fade * occlusion, depth);
      break;
    }
  }
