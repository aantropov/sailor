---
# Fixed-function operations needed when the API has no filtered blit,
# depth resolve or rectangular attachment clear.
defines: [RESOLVE_DEPTH, MSAA, CLEAR_TILE]
glslCommon: |
  #version 450
glslVertex: |
  layout(location=0) out vec2 uv;
  void main()
  {
      uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
      gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
  }
glslFragment: |
  layout(location=0) in vec2 uv;
  layout(location=0) out vec4 result;
  #ifdef CLEAR_TILE
  layout(push_constant) uniform Clear { vec4 color; float depth; } pc;
  #elif defined(RESOLVE_DEPTH) && defined(MSAA)
  layout(set=0, binding=0) uniform sampler2DMS src;
  #else
  layout(set=0, binding=0) uniform sampler2D src;
  #endif

  void main()
  {
  #ifdef CLEAR_TILE
      result = pc.color;
      gl_FragDepth = pc.depth;
  #elif defined(RESOLVE_DEPTH)
      ivec2 coord = ivec2(gl_FragCoord.xy);
      float depth = texelFetch(src, coord, 0).r;
  #ifdef MSAA
      // Reverse Z stores the nearest covered sample at the largest value.
      for (int i = 1; i < 4; ++i)
      {
          depth = max(depth, texelFetch(src, coord, i).r);
      }
      gl_FragDepth = depth;
  #endif
      result = vec4(depth);
  #else
      result = textureLod(src, uv, 0.0);
  #endif
  }
