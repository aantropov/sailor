---
includes:
- Shaders/Constants.glsl
- Shaders/Temporal.glsl
defines: [SIMPLE_LENS]

glslCommon: |
  #version 460
  #extension GL_ARB_separate_shader_objects : enable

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
  layout(set=1, binding=0) uniform PostProcessDataUBO
  {
      vec4 projection;
      vec4 optics; // field softness, falloff, image circle and bezel width
      vec4 sensor;
  } data;
  layout(set=1, binding=1) uniform sampler2D colorSampler;
  layout(location=0) in vec2 uv;
  layout(location=0) out vec4 outColor;

  const vec3 luma = vec3(.2126, .7152, .0722);

  vec3 readPlate(vec2 p)
  {
      return textureLod(colorSampler, p, 0.0).rgb;
  }

  vec3 readLens(vec2 p, vec2 fringe)
  {
      return vec3(readPlate(p + fringe).r, readPlate(p).g, readPlate(p - fringe).b);
  }

  vec3 sensorNoise(vec3 p)
  {
      p = fract(p * vec3(.1031, .1030, .0973));
      p += dot(p, p.yxz + 33.33);
      return fract((p.xxy + p.yzz) * p.zyx) - .5;
  }

  void main()
  {
      // The photographic pass has already exposed the plate in display-linear space.
      vec2 size = vec2(textureSize(colorSampler, 0));
      vec2 p = uv * 2.0 - 1.0;
      vec2 screen = p * size / length(size);
      float r2 = dot(screen, screen);
      vec2 q = .5 + .5 * p * (data.projection.x + r2 * (data.projection.y + data.projection.z * r2));
      vec3 color = readPlate(q);
      bool lens = any(notEqual(data.projection, vec4(1, 0, 0, 0)));
      if (lens)
      {
          float r = sqrt(r2);
          float diffusion = 0.0;
  #ifdef SIMPLE_LENS
          if (r2 > .145)
          {
              vec2 fringe = screen * (data.projection.w * r2 * min(size.x, size.y)) / size;
              color.r = readPlate(q + fringe).r;
              color.b = readPlate(q - fringe).b;
          }
  #else
          float outer = smoothstep(.38, .94, r);
          if (outer >= .001)
          {
              float extent = min(size.x, size.y);
              vec2 fringe = screen * (data.projection.w * r2 * extent) / size;
              color.r = readPlate(q + fringe).r;
              color.b = readPlate(q - fringe).b;
              // A subpixel footprint is already filtered. Fade into the full
              // kernel so the boundary does not jump during a pan or resize.
              float blur = data.optics.x * outer * outer * extent;
              if (outer > .08 && blur > .25)
              {
                  // Match the desktop lens in pixel space, including its narrower
                  // tangential footprint. The centre stays a single filtered tap.
                  vec2 radial = screen / r;
                  vec2 x = radial * blur / size;
                  vec2 y = vec2(-radial.y, radial.x) * (.79 * blur) / size;
                  vec2 a = .51 * x + .36 * y;
                  vec2 b = .36 * x - .51 * y;
                  vec3 mid = readLens(q + a, fringe) + readLens(q - a, fringe) +
                             readLens(q + b, fringe) + readLens(q - b, fringe);
                  vec3 rim = readPlate(q + x) + readPlate(q - x) + readPlate(q + y) + readPlate(q - y);
                  float weight = smoothstep(.08, .82, outer) * smoothstep(.25, .50, blur);
                  color = mix(color, .1675 * mid + .0825 * rim, .87 * weight);
                  diffusion = weight * max(0.0, dot(.25 * rim - color, luma));
              }
          }
  #endif
          float y = dot(color, luma);
          float white = smoothstep(.34, .94, y);
          color = mix(vec3(y), color, data.sensor.w * (1.0 - .35 * white));
          color *= mix(vec3(.97, .99, 1.03), vec3(1.02, 1.008, .988), smoothstep(.045, .64, y));
          color *= (1.0 - data.optics.y * r2 * (.34 + .66 * r2)) * (1.0 + .08 * white);
          color += vec3(.07 * diffusion);
          float frameIndex = mod(floor(frame.currentTime * 60.0), 4096.0);
          vec3 grain = sensorNoise(vec3(floor(gl_FragCoord.xy), frameIndex));
          vec3 signal = sqrt(max(color, 0.0) + data.sensor.z);
          signal += (grain.rrr * data.sensor.x + grain * data.sensor.y) * (1.0 - .75 * white);
          float mask = 1.0 - smoothstep(data.optics.z - data.optics.w, data.optics.z, r);
          color = mix(vec3(.026 * white + .004 * y), signal * signal, mask);
      }
      outColor = vec4(clamp(color, 0.0, 1.0), 1.0);
  }
