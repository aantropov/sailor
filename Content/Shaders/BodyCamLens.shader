---
includes:
- Shaders/Constants.glsl
- Shaders/Temporal.glsl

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
      vec4 projection; // central magnification inverse, radial coefficients, lateral colour
      vec4 optics;     // field softness, natural falloff, image circle, bezel softness
      vec4 sensor;     // luma noise, chroma noise, black level, saturation
  } data;
  layout(set=1, binding=1) uniform sampler2D colorSampler;
  layout(location=0) in vec2 uv;
  layout(location=0) out vec4 outColor;

  vec3 readPlate(vec2 p)
  {
      return textureLod(colorSampler, p, 0.0).rgb;
  }

  // Integrate the three images through the same off-axis footprint.
  vec3 readLens(vec2 p, vec2 fringe)
  {
      return vec3(readPlate(p+fringe).r, readPlate(p).g, readPlate(p-fringe).b);
  }

  // A fresh sensor sample each exposure, independent of jittered TAA history.
  vec3 noise3(vec3 p)
  {
      p = fract(p * vec3(.1031, .1030, .0973));
      p += dot(p, p.yxz + 33.33);
      return fract((p.xxy + p.yzz) * p.zyx);
  }

  void main()
  {
      vec2 size = vec2(textureSize(colorSampler, 0));
      vec2 p = uv * 2.0 - 1.0;
      vec2 screen = p * size / length(size);
      float r2 = dot(screen, screen);
      float r = sqrt(r2);
      // Inverse lens map keeps the centre pixel and both sight axes invariant.
      vec2 q = .5 + .5 * p * (data.projection.x + r2 * (data.projection.y + data.projection.z * r2));
      float mask = 1.0 - smoothstep(data.optics.z - data.optics.w, data.optics.z, r);
      vec2 radial = screen / max(.00001, r);
      vec2 across = vec2(-radial.y, radial.x);
      float outer = smoothstep(.38, .94, r);
      vec3 color;
      float diffusion = 0.0;
      if (outer < .001)
      {
          color = readPlate(q);
      }
      else
      {
          float extent = min(size.x, size.y);
          vec2 fringe = screen * (data.projection.w * r2 * extent) / size;
          color = readLens(q, fringe);
          if (outer > .08)
          {
              // Field curvature and astigmatism. Preserve the small colour
              // separation through the soft edge, including bright reflections.
              float blur = data.optics.x * outer * outer * extent;
              vec2 x = radial * blur / size;
              vec2 y = across * (.79 * blur) / size;
              vec2 a = .51*x + .36*y;
              vec2 b = .36*x - .51*y;
              vec3 mid = readLens(q+a, fringe) + readLens(q-a, fringe) +
                         readLens(q+b, fringe) + readLens(q-b, fringe);
              vec3 rim = readPlate(q+x) + readPlate(q-x) + readPlate(q+y) + readPlate(q-y);
              float weight = smoothstep(.08, .82, outer);
              color = mix(color, .1675 * mid + .0825 * rim, .87 * weight);
              diffusion = weight * max(0.0, dot(rim * .25 - color, vec3(.2126, .7152, .0722)));
          }
      }
      // The film pass has already exposed and tone-mapped the scene. Work in
      // display linear here. A bright source flares against the lens housing.
      float y = dot(color, vec3(.2126, .7152, .0722));
      float white = smoothstep(.34, .94, y);
      float sat = data.sensor.w * (1.0 - .35 * white);
      color = mix(vec3(y), color, sat);
      color *= mix(vec3(.97, .99, 1.03), vec3(1.02, 1.008, .988), smoothstep(.045, .64, y));
      color *= (1.0 - data.optics.y * r2 * (.34 + .66 * r2)) * (1.0 + .08 * white);
      color += vec3(.07 * diffusion);
      float frameNumber = mod(floor(frame.currentTime * 60.0), 4096.0);
      vec3 grain = noise3(vec3(floor(gl_FragCoord.xy), frameNumber)) - .5;
      vec3 signal = sqrt(max(vec3(0), color) + data.sensor.z);
      float strength = 1.0 - .75 * white;
      signal += (grain.rrr * data.sensor.x + grain * data.sensor.y) * strength;
      vec3 plate = signal * signal;
      float glare = .026 * white + .004 * y;
      outColor = vec4(clamp(mix(vec3(glare), plate, mask), 0.0, 1.0), 1.0);
  }
