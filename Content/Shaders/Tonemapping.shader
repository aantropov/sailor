--- 
includes:
- Shaders/Constants.glsl
- Shaders/Formats.glsl

defines:
- ACES
- AGX
- PHOTOGRAPHIC
- ENVIRONMENT_EXPOSURE
- UNCHARTED2
- LUMINANCE
- FILM
- FILM_NEAR_DOF
- FILM_LENS_DIRT
- COMPOSITE_BLOOM

glslCommon: |
  #version 460
  #extension GL_ARB_separate_shader_objects : enable

glslVertex: |
  layout(location=DefaultPositionBinding) in vec3 inPosition;
  layout(location=DefaultTexcoordBinding) in vec2 inTexcoord;
  
  layout(location=0) out vec2 fragTexcoord;
  
  void main() 
  {
      gl_Position = vec4(inPosition, 1);
      fragTexcoord = inTexcoord;
  }
  
glslFragment: |
  layout(set = 0, binding = 0) uniform FrameData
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
  
  layout(set = 0, binding = 1) uniform PreviousFrameData
  {
      mat4 view;
      mat4 projection;
      mat4 invProjection;
      vec4 cameraPosition;
      ivec2 viewportSize;
      vec2 cameraZNearZFar;
      float currentTime;
      float deltaTime;
  } previousFrame;
  
  layout(set=1, binding=0) uniform PostProcessDataUBO
  {
    vec4 whitePoint; // RGB scene white. W optionally sets the photographic knee in linear display space.
    vec4 exposureCompensation;
  #ifdef COMPOSITE_BLOOM
    vec4 bloomIntensity;
  #endif
  #ifdef FILM
  #ifdef PHOTOGRAPHIC
    vec4 localExposure; // Shadow lift, highlight hold, maximum lift in EV, white balance strength.
    vec4 farLens; // Start and end in metres, maximum radius at 1080p, relative depth tolerance.
  #endif
    vec4 filmGrade; // Contrast, saturation, split tone strength, vignette.
    vec4 filmGrain; // Grain amplitude in display code values.
  #ifdef FILM_LENS_DIRT
    vec4 filmLensDirt; // Mask intensity in metered light.
  #endif
  #endif
  } data;
  
  layout(set=1, binding=1) uniform sampler2D colorSampler;
  #if defined(ENVIRONMENT_EXPOSURE) || defined(PHOTOGRAPHIC)
  layout(set=2, binding=3) uniform samplerCube g_irradianceCubemap;
  #endif
  #ifndef ENVIRONMENT_EXPOSURE
  layout(set=1, binding=2) uniform sampler2D averageLuminanceSampler;
  #endif
  #if defined(FILM) && defined(FILM_NEAR_DOF)
  layout(set=1, binding=3) uniform sampler2D nearBlurSampler;
  #endif
  
  #if defined(FILM) && defined(FILM_LENS_DIRT)
  layout(set=1, binding=4) uniform sampler2D lensDirtSampler;

  vec3 LensDirt(vec2 uv)
  {
    // Main's coarsest bloom levels contain metered light. Use the broad
    // illumination here so the lens marks extend beyond the tight bloom core.
    float mip = float(clamp(textureQueryLevels(colorSampler) - 1, 0, 7));
    vec3 flare = max(textureLod(colorSampler, uv, mip).rgb, vec3(0.0)) * data.filmLensDirt.x;
    // Cap the added light around extremely bright emitters without changing its hue.
    flare *= min(1.0, 0.18 / max(max(flare.r, flare.g), max(flare.b, 0.0001)));
    vec3 mask = sqrt(max(textureLod(lensDirtSampler, uv, 0.0).rgb, vec3(0.0)));
    return flare * mask;
  }
  #endif

  layout(location=0) in vec2 fragTexcoord;
  layout(location=0) out vec4 outColor;
  
  #if defined(PHOTOGRAPHIC) && defined(FILM)
  layout(set=1, binding=5) uniform sampler2D depthSampler;

  vec3 FarField(vec2 uv, vec3 center)
  {
      if (data.farLens.z <= 0.0)
      {
          return center;
      }
      float depth = textureLod(depthSampler, uv, 0.0).r;
      vec2 size = vec2(textureSize(colorSampler, 0));
      float radius = data.farLens.z * size.y / 1080.0 *
          smoothstep(data.farLens.x, max(data.farLens.x + 1.0, data.farLens.y), depth);
      if (radius < 0.1) return center;

      vec3 sum = center * 2.0;
      float weight = 2.0;
      float range = max(depth * data.farLens.w, 1.0);
      for (int i = 0; i < 4; ++i)
      {
          vec2 offset = vec2((i & 1) == 0 ? -1.0 : 1.0, (i & 2) == 0 ? -1.0 : 1.0);
          vec2 tap = clamp(uv + offset * (radius * 0.7071) / size, 0.5 / size, 1.0 - 0.5 / size);
          float z = textureLod(depthSampler, tap, 0.0).r;
          float w = 1.0 - smoothstep(range * 0.25, range, abs(z - depth));
          sum += textureLod(colorSampler, tap, 0.0).rgb * w;
          weight += w;
      }
      return sum / weight;
  }

  vec3 AdaptColour(vec3 color, vec2 uv)
  {
      int level = min(6, textureQueryLevels(colorSampler) - 1);
      float localEV = level > 0 ? textureLod(colorSampler, uv, float(level)).a : 0.0;
      float correction = clamp(-localEV * (localEV < 0.0 ? data.localExposure.x : data.localExposure.y),
                               -1.6, max(0.0, data.localExposure.z));
      vec3 sky = max(textureLod(g_irradianceCubemap, vec3(0, 1, 0), 0.0).rgb, vec3(0.0001));
      vec3 balance = pow(clamp(vec3(sky.g) / sky, vec3(0.65), vec3(1.55)), vec3(data.localExposure.w));
      return color * balance * exp2(correction);
  }
  #endif

  #ifdef ACES
  //
  // This code is modified from 'Baking Lab' by MJP and David Neubelt (licensed under the MIT license):
  // https://github.com/TheRealMJP/BakingLab/blob/master/BakingLab/ACES.hlsl
  //
  // which states
  //
  // "The code in this file was originally written by Stephen Hill (@self_shadow), who deserves all
  // credit for coming up with this fit and implementing it. Buy him a beer next time you see him. :)"
  //
  
  // sRGB => XYZ => D65_2_D60 => AP1 => RRT_SAT
  const mat3 ACES_input_matrix = mat3(
      0.59719, 0.07600, 0.02840,
      0.35458, 0.90834, 0.13383,
      0.04823, 0.01566, 0.83777
  );
  
  // ODT_SAT => XYZ => D60_2_D65 => sRGB
  const mat3 ACES_output_matrix = mat3(
      1.60475, -0.10208, -0.00327,
      -0.53108, 1.10813, -0.07276,
      -0.07367, -0.00605, 1.07602
  );
  
  vec3 ACES_RRTAndODTFit(vec3 v)
  {
      vec3 a = v * (v + 0.0245786) - 0.000090537;
      vec3 b = v * (0.983729 * v + 0.4329510) + 0.238081;
      return a / b;
  }
  
  vec3 ACES_tonemap(vec3 color)
  {
      color = ACES_input_matrix * color;
  
      // Apply RRT and ODT
      color = ACES_RRTAndODTFit(color);
  
      color = ACES_output_matrix * color;
  
      // Clamp to [0, 1]
      color = clamp(color, vec3(0.0), vec3(1.0));
  
      return color;
  }
  #endif //ACES

  float interleavedGradientNoise(vec2 pixel)
  {
      return fract(
        52.9829189f * fract(dot(
          pixel,
          vec2(0.06711056f, 0.00583715f))));
  }

  #if defined(AGX) || defined(FILM)
  // AgX maps a wide scene-linear range into SDR while keeping saturated
  // highlights inside the display gamut. The constants and default contrast
  // approximation follow the reference implementation used by Filament.
  const mat3 AGX_inset_matrix = mat3(
      0.842479062253094, 0.0423282422610123, 0.0423756549057051,
      0.0784335999999992, 0.878468636469772, 0.0784336,
      0.0792237451477643, 0.0791661274605434, 0.879142973793104
  );

  const mat3 AGX_outset_matrix = mat3(
      1.19687900512017, -0.0528968517574562, -0.0529716355144438,
      -0.0980208811401368, 1.15190312990417, -0.0980434501171241,
      -0.0990297440797205, -0.0989611768448433, 1.15107367264116
  );

  vec3 AGX_default_contrast(vec3 x)
  {
      vec3 x2 = x * x;
      vec3 x4 = x2 * x2;
      vec3 x6 = x4 * x2;
      return -17.86f * x6 * x +
        78.01f * x6 -
        126.7f * x4 * x +
        92.06f * x4 -
        28.72f * x2 * x +
        4.361f * x2 -
        0.1718f * x +
        0.002857f;
  }

  #ifdef FILM
  vec3 ApplyFilmGrade(vec3 color, vec2 uv, vec2 pixel)
  {
      color = clamp(color, vec3(0.0f), vec3(1.0f));
      float contrast = clamp(data.filmGrade.x, 0.0f, 1.0f);
      // Keep the endpoints fixed while adding contrast through the middle tones.
      color += contrast * (color - 0.5f) * (4.0f * color * (1.0f - color));
      float luma = dot(color, vec3(0.2126f, 0.7152f, 0.0722f));
      float shadows = 1.0f - smoothstep(0.10f, 0.48f, luma);
      float highlights = smoothstep(0.55f, 0.95f, luma);
      float saturation = clamp(data.filmGrade.y, 0.0f, 1.25f) *
          (1.0f - 0.10f * shadows - 0.12f * highlights);
      color = mix(vec3(luma), color, saturation);

      // Split the color temperature gently without raising the black level.
      float splitTone = clamp(data.filmGrade.z, 0.0f, 1.0f);
      const vec3 cool = vec3(-0.10f, 0.015f, 0.085f);
      const vec3 warm = vec3(0.045f, 0.005f, -0.055f);
      color *= 1.0f + splitTone * (shadows * cool + highlights * warm);
      vec2 edge = uv * 2.0f - 1.0f;
      float vignette = smoothstep(0.28f, 1.0f, dot(edge, edge) * 0.5f);
      color *= 1.0f - clamp(data.filmGrade.w, 0.0f, 0.5f) * vignette;

      float grainFrame = mod(floor(frame.currentTime * 24.0f), 256.0f);
      vec2 grainPixel = pixel + vec2(19.27f, 7.37f) * grainFrame;
      float grain = interleavedGradientNoise(grainPixel) +
          interleavedGradientNoise(grainPixel.yx + vec2(97.0f, 19.0f)) - 1.0f;
      float grainWeight = smoothstep(0.04f, 0.24f, luma) * (1.0f - smoothstep(0.6f, 0.98f, luma));
      return color + grain * grainWeight * clamp(data.filmGrain.x, 0.0f, 0.1f);
  }
  #endif

  #if defined(PHOTOGRAPHIC) && defined(FILM)
  // Smooth toe and a rational shoulder with an explicit scene-linear white point.
  vec3 PrintCurve(vec3 x)
  {
      vec3 white = max(data.whitePoint.rgb, vec3(1.0));
      vec3 v = x * (x + 0.006) / (x + 0.018);
      vec3 mapped = v * (1.0 + v / (white * white)) / (1.0 + v);
      float knee = data.whitePoint.w;
      if (knee > 0.0 && knee < 1.0)
      {
          // Unit slope at the join. Keep texture above scene white on illuminated surfaces.
          float range = 1.0 - knee;
          vec3 over = max(mapped - knee, vec3(0.0));
          mapped = min(mapped, vec3(knee)) + range * (over / (range + over));
      }
      return mapped;
  }

  vec3 Photographic(vec3 hdr, float dither)
  {
      vec3 x = clamp(AdaptColour(hdr, fragTexcoord), vec3(0.0), vec3(65504.0));
      float peak = max(max(x.r, x.g), max(x.b, 0.00001));
      vec3 hue = x * (PrintCurve(vec3(peak)) / peak);
      vec3 mapped = clamp(mix(PrintCurve(x), hue, 0.55), vec3(0.0), vec3(1.0));
      vec3 display = mix(12.92 * mapped, 1.055 * pow(mapped, vec3(1.0 / 2.4)) - 0.055,
                         greaterThan(mapped, vec3(0.0031308)));
      display = clamp(ApplyFilmGrade(display, fragTexcoord, gl_FragCoord.xy) + dither, 0.0, 1.0);
      return mix(display / 12.92, pow((display + 0.055) / 1.055, vec3(2.4)),
                 greaterThan(display, vec3(0.04045)));
  }
  #endif

  vec3 AGX_tonemap(vec3 color, float displayDither)
  {
      const float minEV = -12.47393f;
      const float maxEV = 4.026069f;

      color = AGX_inset_matrix * max(color, vec3(0.0f));
      color = log2(max(color, vec3(0.0000000001f)));
      color = clamp((color - minEV) / (maxEV - minEV), 0.0f, 1.0f);
      color = AGX_default_contrast(color);
      color = AGX_outset_matrix * color;
  #ifdef FILM
      color = ApplyFilmGrade(color, fragTexcoord, gl_FragCoord.xy);
  #endif

      // Dither in AgX display space before the final 8-bit conversion. This
      // reuses the existing display-to-linear power operation below.
      color = clamp(
        color + vec3(displayDither),
        vec3(0.0f),
        vec3(1.0f));

      // The AgX outset is display encoded. Return to linear Rec.709 because
      // Sailor performs the final sRGB conversion when writing the viewport.
      return pow(max(color, vec3(0.0f)), vec3(2.2f));
  }
  #endif //AGX
  
  #ifdef UNCHARTED2
  // This code is taken from http://filmicworlds.com/blog/filmic-tonemapping-with-piecewise-power-curves/
  
  vec3 uncharted2_tonemap_partial(vec3 x)
  {
      float A = 0.15f;
      float B = 0.50f;
      float C = 0.10f;
      float D = 0.20f;
      float E = 0.02f;
      float F = 0.30f;
      return ((x*(A*x+C*B)+D*E)/(x*(A*x+B)+D*F))-E/F;
  }
  
  vec3 uncharted2_filmic(vec3 v, vec3 whitePoint)
  {
      vec3 curr = uncharted2_tonemap_partial(v);
      if(any(isnan(whitePoint)) || any(isinf(whitePoint)))
      {
          whitePoint = vec3(11.2f);
      }
      vec3 white_scale = vec3(1.0f) / max(
        uncharted2_tonemap_partial(max(whitePoint, vec3(0.001f))),
        vec3(0.000001f));
      return curr * white_scale;
  }

  #endif //UNCHARTED2

  void main() 
  {
      outColor = texture(colorSampler, fragTexcoord);
      vec3 hdrColor = outColor.xyz;
  #if defined(PHOTOGRAPHIC) && defined(FILM)
      hdrColor = FarField(fragTexcoord, hdrColor);
  #endif
  #if defined(FILM) && defined(FILM_NEAR_DOF)
      vec4 foreground = textureLod(nearBlurSampler, fragTexcoord, 0.0f);
      hdrColor = hdrColor * (1.0f - foreground.a) + foreground.rgb;
  #endif
      hdrColor = mix(hdrColor, vec3(0.0f), isnan(hdrColor));
      // A positive overflow in RGBA16F is a highlight, not black.
      hdrColor = clamp(hdrColor, vec3(0.0f), vec3(65504.0f));

  #ifdef ENVIRONMENT_EXPOSURE
      // Use upward diffuse irradiance so passing geometry cannot change the exposure.
      // A floor of EV100 0 keeps night lighting visible with a black sky.
      vec3 ambient = textureLod(g_irradianceCubemap, vec3(0, 1, 0), 0.0).rgb;
      float avgLum = max(dot(ambient, vec3(0.2126, 0.7152, 0.0722)), 0.125);
  #else
      float avgLum = texelFetch(averageLuminanceSampler, ivec2(0), 0).x;
  #endif
      if(isnan(avgLum) || isinf(avgLum) || avgLum <= 0.0f)
      {
          avgLum = 1.0f;
      }
      // Exposure compensation is expressed in EV stops: +1 doubles exposure,
      // -1 halves it. Zero keeps the metered exposure unchanged.
      float exposureEV = data.exposureCompensation.x;
      if(isnan(exposureEV) || isinf(exposureEV))
      {
          exposureEV = 0.0f;
      }
      const float exposureScale = exp2(clamp(exposureEV, -16.0f, 16.0f));
      // The meter uses EV100 = log2(8 * L). The matching photographic camera
      // exposure is 1 / (1.2 * 2^EV100), so a metered luminance L must be
      // scaled by 1 / (9.6 * L). Using 18% gray here applies a second,
      // incompatible calibration and overexposes the frame by about 0.8 EV.
      const float photographicExposureKey = 1.0f / 9.6f;
      const float meteredExposure =
        photographicExposureKey / max(avgLum, 0.000001f);
      vec3 color = hdrColor * exposureScale * meteredExposure;
  #ifdef COMPOSITE_BLOOM
      // Mip one already contains metered light. The inverse metering in
      // Bloom's full-size composite cancels the camera exposure above.
      if (textureQueryLevels(colorSampler) > 1)
      {
          color += textureLod(colorSampler, fragTexcoord, 1.0).rgb * (data.bloomIntensity.x * exposureScale);
      }
  #endif
  #if defined(FILM) && defined(FILM_LENS_DIRT)
      color += LensDirt(fragTexcoord) * exposureScale;
  #endif
      
  #if defined(LUMINANCE)
      // Yxy.x is Y, the luminance
      const float sourceLuminance = dot(
        hdrColor,
        vec3(0.2126729f, 0.7151522f, 0.0721750f));
      vec3 Yxy = sourceLuminance > 0.000001f
        ? convertRGB2Yxy(hdrColor)
        : vec3(0.0f, 0.3127f, 0.3290f);
      float lp = Yxy.x * exposureScale * meteredExposure;
      
      color = vec3(lp);
  #endif

  #if defined(AGX) || defined(FILM)
      const float displayDither =
        (interleavedGradientNoise(gl_FragCoord.xy) - 0.5f) / 255.0f;
  #if defined(PHOTOGRAPHIC) && defined(FILM)
      color = Photographic(color, displayDither);
  #else
      color = AGX_tonemap(color, displayDither);
  #endif
  #elif defined(ACES)
      color = ACES_tonemap(color);
  #elif defined(UNCHARTED2)
      color = uncharted2_filmic(color, data.whitePoint.xyz);
  #endif 
  
  #if defined(LUMINANCE)
      outColor.xyz = color.x > 0.0f
        ? convertYxy2RGB(vec3(color.x, Yxy.y, Yxy.z))
        : vec3(0.0f);
  #else
      outColor.xyz = color;
  #endif

      if(any(isnan(outColor.xyz)) || any(isinf(outColor.xyz)))
      {
          outColor.xyz = vec3(0.0f);
      }
      outColor.xyz = clamp(outColor.xyz, vec3(0.0f), vec3(1.0f));
      outColor.a = 1.0f;
  }
