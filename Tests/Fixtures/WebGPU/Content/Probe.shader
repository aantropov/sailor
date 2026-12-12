includes:
- Shaders/Constants.glsl
- Shaders/Math.glsl
- Shaders/Lighting.glsl
- Shaders/GlobalIllumination.glsl
- Shaders/Motions.glsl
- Shaders/ForwardLighting.glsl
defines: [TINT]
defaultUniformsVec4:
  material.tint: [0, 1, 0, 1]
glslCommon: |
  #version 460
  #extension GL_EXT_nonuniform_qualifier : require
glslVertex: |
  layout(location=DefaultPositionBinding) in vec3 position;
  layout(location=0) flat out uint index;
  void main()
  {
    PerInstanceData object = data.instance[instanceIndices.instance[gl_InstanceIndex]];
    index = object.materialInstance;
    gl_Position = frame.projection * frame.view * object.model * vec4(position, 1.0);
  }
glslFragment: |
  layout(location=0) flat in uint index;
  layout(location=0) out vec4 color;
  struct MaterialData { vec4 tint; uint baseColorSampler; };
  layout(std430, set=3, binding=0) readonly buffer Materials { MaterialData instance[]; } material;
  void main()
  {
  #ifdef TINT
    // Emissive reference in the same HDR range as the outdoor sky.
    color = material.instance[index].tint.rgba * vec4(15000.0, 15000.0, 15000.0, 1.0);
    // Nearest + Repeat reads (0, 2) of DitherPattern.png. The sRGB value
    // 15/255 becomes 0.00478 in linear space. Green flags an incorrect binding.
    float d = texture(textureSamplers[nonuniformEXT(ResolveTextureSamplerIndex(material.instance[index].baseColorSampler))], vec2(1.05, 0.55)).r;
    if(material.instance[index].baseColorSampler == 0u || abs(d - 0.00478) > 0.0005)
      color = vec4(0.0, 15000.0, 0.0, 1.0);
  #else
    color = vec4(1.0);
  #endif
  }
