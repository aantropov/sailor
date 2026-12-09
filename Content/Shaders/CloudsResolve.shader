---
includes:
- Shaders/Constants.glsl

defines: ~

glslCommon: |
  #version 460

glslVertex: |
  layout(location=DefaultPositionBinding) in vec3 inPosition;
  layout(location=DefaultTexcoordBinding) in vec2 inTexcoord;
  layout(location=0) out vec2 fragTexcoord;

  void main()
  {
    gl_Position = vec4(inPosition, 1.0f);
    fragTexcoord = inTexcoord;
  }

glslFragment: |
  layout(set=1, binding=0) uniform sampler2D colorSampler;
  layout(location=0) in vec2 fragTexcoord;
  layout(location=0) out vec4 outColor;

  vec3 QuadraticSplineWeights(float offset)
  {
    const float left = 0.5f - offset;
    const float right = 0.5f + offset;
    return vec3(0.5f * left * left, 0.75f - offset * offset, 0.5f * right * right);
  }

  void main()
  {
    const ivec2 extent = textureSize(colorSampler, 0);
    const vec2 position = fragTexcoord * vec2(extent) - 0.5f;
    const ivec2 center = ivec2(floor(position + 0.5f));
    const vec2 offset = position - vec2(center);
    const vec3 weightsX = QuadraticSplineWeights(offset.x);
    const vec3 weightsY = QuadraticSplineWeights(offset.y);
    vec4 filtered = vec4(0.0f);
    for(int y = 0; y < 3; ++y)
    {
      for(int x = 0; x < 3; ++x)
      {
        const ivec2 pixel = clamp(center + ivec2(x - 1, y - 1), ivec2(0), extent - 1);
        const vec4 cloud = texelFetch(colorSampler, pixel, 0);
        // Filter radiance in premultiplied form to preserve energy at translucent edges.
        filtered += vec4(cloud.rgb * cloud.a, cloud.a) * (weightsX[x] * weightsY[y]);
      }
    }
    outColor = vec4(filtered.rgb / max(filtered.a, 0.0001f), filtered.a);
  }
