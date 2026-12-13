--- 
includes:
- Shaders/Constants.glsl
- Shaders/Math.glsl
- Shaders/Noise.glsl

defines:
- FILL
- SUN
- COMPOSE
- CLOUDS
- DITHER

depthAttachment :
- UNDEFINED

glslCommon: |
  #version 450

glslVertex: |
  layout(location=DefaultPositionBinding) in vec3 inPosition;
  layout(location=DefaultTexcoordBinding) in vec2 inTexcoord;
  
  layout(location=0) out vec2 fragTexcoord;

  #if defined(CLOUDS)
  layout(push_constant) uniform Constants
  {
    uint ditherPattern;
  } PushConstants;
  #endif
  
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
  
  layout(set=1, binding=0) uniform PostProcessDataUBO
  {
      vec4 lightDirection;
      vec4 sunIlluminance;
      vec4 groundRadiance;
      float cloudsAttenuation1;
    float cloudsAttenuation2;
    float cloudsDensity;
    float cloudsCoverage;
    float phaseInfluence1;
    float phaseInfluence2;
    float eccentrisy1;
    float eccentrisy2;
    float fog;
    float cloudScatteringScale;
    float ambient;
    int   scatteringSteps;
    float scatteringDensity;
    float scatteringIntensity;
    float scatteringPhase;
    float sunShaftsIntensity;
    int   sunShaftsDistance;
    float nightSkyLuminance;
    int   cloudLightSamples;
  } data;

  #if defined(COMPOSE)
    layout(set=1, binding=1) uniform sampler2D skySampler;
    layout(set=1, binding=2) uniform sampler2D sunSampler;
  #elif defined(SUN)
    layout(set=1, binding=6) uniform sampler2D cloudsSampler;
  #elif defined(CLOUDS)
    layout(set=1, binding=1) uniform sampler2D skySampler;
    layout(set=1, binding=3) uniform sampler2D cloudsMapSampler;
    layout(set=1, binding=4) uniform sampler3D cloudsNoiseLowSampler;
    layout(set=1, binding=5) uniform sampler3D cloudsNoiseHighSampler;
    layout(set=1, binding=7) uniform sampler2D g_ditherPatternSampler;
    layout(set=1, binding=8) uniform sampler2D g_noiseSampler;
  #endif
  
  void main() 
  {
      gl_Position = vec4(inPosition, 1);
      fragTexcoord = inTexcoord;

      // WebGPU renders clouds and the sun's transmittance lookup in the
      // same top-left framebuffer space as the composite pass.
      #if !defined(COMPOSE) && !(defined(SAILOR_WEBGPU) && defined(CLOUDS))
        fragTexcoord.y = 1.0f - fragTexcoord.y;
      #endif
  }
  
glslFragment: |

  #if defined(CLOUDS)
  layout(push_constant) uniform Constants
  {
    uint ditherPattern;
  } PushConstants;
  #endif
  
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
  
  layout(set=1, binding=0) uniform PostProcessDataUBO
  {
    vec4 lightDirection;
    vec4 sunIlluminance;
    vec4 groundRadiance;
    float cloudsAttenuation1;
    float cloudsAttenuation2;
    float cloudsDensity;
    float cloudsCoverage;
    float phaseInfluence1;
    float phaseInfluence2;
    float eccentrisy1;
    float eccentrisy2;
    float fog;
    float cloudScatteringScale;
    float ambient;
    int   scatteringSteps;
    float scatteringDensity;
    float scatteringIntensity;
    float scatteringPhase;
    float sunShaftsIntensity;
    int   sunShaftsDistance;
    float nightSkyLuminance;
    int   cloudLightSamples;
  } data;

  #if defined(COMPOSE)
    layout(set=1, binding=1) uniform sampler2D skySampler;
    layout(set=1, binding=2) uniform sampler2D sunSampler;
  #elif defined(SUN)
    layout(set=1, binding=6) uniform sampler2D cloudsSampler;
  #elif defined(CLOUDS)
    layout(set=1, binding=1) uniform sampler2D skySampler;
    layout(set=1, binding=3) uniform sampler2D cloudsMapSampler;
    layout(set=1, binding=4) uniform sampler3D cloudsNoiseLowSampler;
    layout(set=1, binding=5) uniform sampler3D cloudsNoiseHighSampler;
    layout(set=1, binding=7) uniform sampler2D g_ditherPatternSampler;
    layout(set=1, binding=8) uniform sampler2D g_noiseSampler;
  #endif
  
  layout(location=0) in vec2 fragTexcoord;
  layout(location=0) out vec4 outColor;
  
  #define INTEGRAL_STEPS 8
  
  // Physical and Artistic Constants
  const float earthRadius = 6371000.0f;        // Earth radius in meters
  const float atmosphereRadius = 160000.0f;    // Atmosphere thickness in meters
  const float cloudsStartHeight = 7000.0f;     // Height where clouds start above earth
  const float cloudsThickness = 15000.0f;      // Thickness of the cloud layer
  const float sunAngularRadius = radians(0.266f); // Sun's angular radius in radians
  const float maxHalfFloat = 65504.0f;
  const float bigDistance = 600000.0f;         // Used for max trace distance
  const uint integralSteps = 8u;               // Steps for density integration
  const uint integralSteps2 = 32u;            // Steps for atmospheric scattering
  #if defined(SUN)
  const uint sunTransmittanceSteps = 32u;
  #endif

  // Atmospheric positions are kept relative to the local tangent surface:
  // sea level is y=0 and the planet center is (0, -earthRadius, 0). This avoids
  // losing the low bits of meter-scale camera heights by adding earthRadius.
  float PlanetHeight(vec3 position)
  {
    const float verticalRadius = earthRadius + position.y;
    const float horizontalDistanceSquared = dot(position.xz, position.xz);
    const float radialDistance = sqrt(
      verticalRadius * verticalRadius + horizontalDistanceSquared);
    return position.y + horizontalDistanceSquared /
      max(radialDistance + verticalRadius, 1.0f);
  }

  vec2 RaySphereAtAltitude(vec3 origin, vec3 direction, float altitude)
  {
    const float a = dot(direction, direction);
    const float halfB = dot(direction, origin) + earthRadius * direction.y;
    const float heightDelta = origin.y - altitude;
    const float c = dot(origin.xz, origin.xz) +
      heightDelta * (2.0f * earthRadius + origin.y + altitude);
    const float discriminant = halfB * halfB - a * c;
    if(discriminant < 0.0f)
    {
      return vec2(-1.0f);
    }

    const float root = sqrt(discriminant);
    const float q = -halfB - (halfB >= 0.0f ? root : -root);
    if(abs(q) <= 0.000001f)
    {
      const float repeatedRoot = -halfB / max(a, 0.000001f);
      return vec2(repeatedRoot);
    }

    const float firstRoot = q / a;
    const float secondRoot = c / q;
    return firstRoot < secondRoot
      ? vec2(firstRoot, secondRoot)
      : vec2(secondRoot, firstRoot);
  }

  float NearestPositiveIntersection(vec2 intersections)
  {
    if(intersections.x > 0.0f)
    {
      return intersections.x;
    }

    return intersections.y > 0.0f ? intersections.y : -1.0f;
  }

  float RadialMotion(vec3 position, vec3 direction)
  {
    return dot(direction, vec3(
      position.x,
      earthRadius + position.y,
      position.z));
  }

  bool RayEntersAltitudeSphere(
    vec3 origin,
    vec3 direction,
    float altitude,
    out float distance)
  {
    const float heightFromBoundary = PlanetHeight(origin) - altitude;
    const float boundaryTolerance = 0.001f;
    distance = -1.0f;

    if(heightFromBoundary < -boundaryTolerance)
    {
      // The ray already starts inside this sphere. Its positive root exits the
      // sphere and therefore must not be treated as an opaque entry.
      return false;
    }

    if(abs(heightFromBoundary) <= boundaryTolerance)
    {
      if(RadialMotion(origin, direction) < 0.0f)
      {
        distance = 0.0f;
        return true;
      }

      return false;
    }

    distance = NearestPositiveIntersection(
      RaySphereAtAltitude(origin, direction, altitude));
    return distance > 0.0f;
  }

  bool ResolveAtmosphereRayOrigin(
    vec3 origin,
    vec3 direction,
    out vec3 atmosphereOrigin,
    out float distanceToAtmosphere)
  {
    atmosphereOrigin = origin;
    distanceToAtmosphere = 0.0f;
    if(PlanetHeight(origin) >= 0.0f)
    {
      return true;
    }

    // World-space zero is only the atmosphere datum, not a hard limit on game
    // coordinates. From below the datum, an outward ray enters the atmosphere
    // at the positive surface exit. An inward ray cannot see the sky.
    if(RadialMotion(origin, direction) < 0.0f)
    {
      return false;
    }

    const vec2 surfaceIntersections =
      RaySphereAtAltitude(origin, direction, 0.0f);
    const float surfaceExit = max(
      surfaceIntersections.x,
      surfaceIntersections.y);
    if(surfaceExit < 0.0f)
    {
      return false;
    }

    distanceToAtmosphere = surfaceExit;
    atmosphereOrigin = origin + direction * surfaceExit;
    return true;
  }

  float SunVisibility(vec3 position, vec3 directionToSun)
  {
    const vec3 radialPosition = vec3(
      position.x,
      earthRadius + position.y,
      position.z);
    const float motionTowardSun = dot(radialPosition, directionToSun);
    if(motionTowardSun >= 0.0f)
    {
      return 1.0f;
    }

    const float closestRadius = sqrt(max(
      dot(radialPosition, radialPosition) -
        motionTowardSun * motionTowardSun,
      0.0f));
    const float tangentAltitude = closestRadius - earthRadius;
    const float penumbraWidth = max(
      -motionTowardSun * tan(sunAngularRadius),
      1.0f);
    return smoothstep(
      -penumbraWidth,
      penumbraWidth,
      tangentAltitude);
  }
  
  vec2 LinearHeightDensity(float heightStart, float heightEnd, float distance)
  {
    // The eight equally spaced samples form a geometric series for both
    // exponential density profiles. Anchor it at the lowest sample to
    // keep the ratio <= 1 even for descending rays.
    const float heightStep = (heightEnd - heightStart) / INTEGRAL_STEPS;
    const float lowest = min(heightStart, heightStart + heightStep * 7.0f);
    const vec2 scaleHeight = vec2(7994.0f, 1200.0f);
    const vec2 ratio = exp(-abs(heightStep) / scaleHeight);
    const vec2 ratioSquared = ratio * ratio;
    const vec2 weights = (1.0f + ratio) * (1.0f + ratioSquared) *
      (1.0f + ratioSquared * ratioSquared);
    return exp(-lowest / scaleHeight) * (distance / INTEGRAL_STEPS) * weights;
  }

  #if defined(SUN)
  vec2 IntegrateSunDensity(
    vec3 origin,
    vec3 direction,
    float rangeStart,
    float rangeEnd,
    bool concentrateAtEnd)
  {
    if(rangeEnd <= rangeStart)
    {
      return vec2(0.0f);
    }

    const float rangeLength = rangeEnd - rangeStart;
    vec2 density = vec2(0.0f);
    for(uint index = 0u; index < sunTransmittanceSteps; ++index)
    {
      const float u0 = float(index) / float(sunTransmittanceSteps);
      const float u1 = float(index + 1u) / float(sunTransmittanceSteps);
      const float shapedU0 = concentrateAtEnd
        ? 1.0f - (1.0f - u0) * (1.0f - u0)
        : u0 * u0;
      const float shapedU1 = concentrateAtEnd
        ? 1.0f - (1.0f - u1) * (1.0f - u1)
        : u1 * u1;
      const float distance0 = rangeStart + rangeLength * shapedU0;
      const float distance1 = rangeStart + rangeLength * shapedU1;
      const float sampleDistance = 0.5f * (distance0 + distance1);
      const float stepLength = distance1 - distance0;
      const float height = max(
        PlanetHeight(origin + direction * sampleDistance),
        0.0f);
      density.x += exp(-height / 7994.0f) * stepLength;
      density.y += exp(-height / 1200.0f) * stepLength;
    }
    return density;
  }

  vec3 SunRayTransmittance(vec3 origin, vec3 directionToSun)
  {
    const float directionLengthSquared = dot(
      directionToSun,
      directionToSun);
    if(directionLengthSquared <= 0.000001f || PlanetHeight(origin) < 0.0f)
    {
      return vec3(0.0f);
    }

    const vec3 direction = directionToSun *
      inversesqrt(directionLengthSquared);
    float planetEntryDistance = -1.0f;
    if(RayEntersAltitudeSphere(
      origin,
      direction,
      0.0f,
      planetEntryDistance))
    {
      return vec3(0.0f);
    }

    const float originHeight = PlanetHeight(origin);
    const vec2 atmosphereIntersections = RaySphereAtAltitude(
      origin,
      direction,
      atmosphereRadius);
    float rangeStart = 0.0f;
    float rangeEnd = -1.0f;
    if(originHeight >= atmosphereRadius)
    {
      if(atmosphereIntersections.y <= 0.0f)
      {
        // No atmosphere lies between the observer and the Sun.
        return vec3(1.0f);
      }
      rangeStart = max(atmosphereIntersections.x, 0.0f);
      rangeEnd = atmosphereIntersections.y;
    }
    else
    {
      rangeEnd = max(
        atmosphereIntersections.x,
        atmosphereIntersections.y);
    }

    if(rangeEnd <= rangeStart)
    {
      return vec3(1.0f);
    }

    const vec3 radialPosition = vec3(
      origin.x,
      earthRadius + origin.y,
      origin.z);
    const float closestDistance = clamp(
      -dot(radialPosition, direction),
      rangeStart,
      rangeEnd);
    vec2 density = IntegrateSunDensity(
      origin,
      direction,
      rangeStart,
      closestDistance,
      true);
    density += IntegrateSunDensity(
      origin,
      direction,
      closestDistance,
      rangeEnd,
      false);

    const vec3 rayleighCoefficient = vec3(3.8e-6, 13.5e-6, 33.1e-6);
    const vec3 mieCoefficient = vec3(22e-6);
    return exp(
      -rayleighCoefficient * density.x -
      mieCoefficient * 1.1f * density.y);
  }

  vec3 SunDiskLighting(
    vec3 origin,
    vec3 direction,
    vec3 directionToSun)
  {
    const float theta = dot(direction, directionToSun);
    const float diskEdgeCosine = cos(sunAngularRadius);
    if(theta < diskEdgeCosine)
    {
      return vec3(0.0f);
    }

    const float normalizedRadius = clamp(
      (1.0f - theta) / max(1.0f - diskEdgeCosine, 0.000001f),
      0.0f,
      1.0f);
    const float limbDarkening = mix(
      0.83f,
      1.0f,
      1.0f - normalizedRadius * normalizedRadius);
    // Keep the explicit disk in Sailor's scene-linear emission scale. A true
    // lux-to-radiance conversion would exceed the R16F sky target and erase
    // the spectral energy loss by saturating every channel before bloom.
    const vec3 sourceEmission =
      max(data.sunIlluminance.xyz, vec3(0.0f));
    return min(
      limbDarkening * sourceEmission *
        SunRayTransmittance(origin, direction),
      vec3(maxHalfFloat));
  }
  #endif
  
  float PhaseR(float cosAngle)
  {
    return (3.0f / (16.0f * PI)) * (1.0f + cosAngle * cosAngle);
  }
  
  // The best variant with the precomputed values
  // taken from Github
  float PhaseMie(float x)
  {
    const vec3 c = vec3(.256098,.132268,.010016);
    const vec3 d = vec3(-1.5,-1.74,-1.98);
    const vec3 e = vec3(1.5625,1.7569,1.9801);
    return dot((x * x + 1.) * c / pow(d * x + e, vec3(1.5)),
      vec3(.33333333333)) / (4.0f * PI);
  }
  
  /*
  // Scratch pixel variant
  float PhaseMie(float cosAngle)
  {
    const float g = 0.76;
    const float phaseM = (3.0f / (8.0f * PI)) * ((1.0f - g * g) * (1.0f + cosAngle * cosAngle)) / 
    ((2.0f + g * g) * pow(1.0f + g * g - 2.0f * g * cosAngle, 1.5f));

    return phaseM;
  }*/
  
  float PhaseHenyeyGreenstein(float a, float g) 
  {
      const float safeCosine = clamp(a, -1.0f, 1.0f);
      const float safeEccentricity = clamp(g, -0.999f, 0.999f);
      const float g2 = safeEccentricity * safeEccentricity;
      const float denominator = max(
        1.0f + g2 - 2.0f * safeEccentricity * safeCosine,
        0.000001f);
      return (1.0f - g2) /
        (4.0f * PI * pow(denominator, 1.5f));
  }

  vec3 IntersectSphere(vec3 origin, vec3 direction, float innerHeight, float outerHeight)
  {
      vec2 intersections = RaySphereAtAltitude(origin, direction, outerHeight);
      float outer = NearestPositiveIntersection(intersections);

      if(outer <= 0.0f)
      {
        // Return just constant trace
        return origin;
      }
      
      // Max view distance
      const float maxCast = atmosphereRadius * 10;
      float shift = min(maxCast, outer);
      
      float inner = -1.0f;
      if(RayEntersAltitudeSphere(
        origin,
        direction,
        innerHeight,
        inner))
      {
          // The planet is opaque. Integrate only the atmosphere between the
          // observer and the first surface intersection.
          shift = min(shift, max(inner, 0.0f));
      }
      return origin + direction * shift;
  }

  vec3 DirectSunAtmosphereTransmittance(
    vec3 position,
    vec3 directionToSun)
  {
      const float visibility = SunVisibility(position, directionToSun);
      if(visibility <= 0.0f)
      {
          return vec3(0.0f);
      }

      const vec3 atmosphereExit = IntersectSphere(
        position,
        directionToSun,
        0.0f,
        atmosphereRadius);
      if(length(atmosphereExit - position) <= 0.01f)
      {
          return vec3(0.0f);
      }

      const vec3 rayleighCoefficient = vec3(3.8e-6, 13.5e-6, 33.1e-6);
      const vec3 mieCoefficient = vec3(22e-6);
      const vec2 density = LinearHeightDensity(
        PlanetHeight(position),
        PlanetHeight(atmosphereExit),
        length(atmosphereExit - position));
      return visibility * exp(
        -rayleighCoefficient * density.x -
        mieCoefficient * 1.1f * density.y);
  }
  
  vec3 SkyLighting(vec3 origin, vec3 direction, vec3 lightDirection)
  {
     #if defined(SUN)
       return SunDiskLighting(origin, direction, -lightDirection);
     #endif

     vec3 atmosphereOrigin;
     float distanceToAtmosphere;
     if(!ResolveAtmosphereRayOrigin(
       origin,
       direction,
       atmosphereOrigin,
       distanceToAtmosphere))
     {
       return vec3(0.0f);
     }

     origin = atmosphereOrigin;
     const vec3 destination = IntersectSphere(origin, direction, 0.0f, atmosphereRadius);
     float groundDistance;
     const bool hitsGround = RayEntersAltitudeSphere(origin, direction, 0.0f, groundDistance);
     
     if(length(destination - origin) < 0.01)
     {
         return hitsGround ? max(data.groundRadiance.xyz, vec3(0.0f)) : vec3(0.0f);
     }

     const float Angle = dot(normalize(destination - origin), -lightDirection);
           
     const vec3 span = destination - origin;
     
     // Constants for PhaseR
     const vec3 B0R = vec3(3.8e-6, 13.5e-6, 33.1e-6);
     const float H0R = 7994.0f;

     // Constants for PhaseMie
     const vec3 B0Mie = vec3(22e-6);
     const float H0Mie = 1200.0f;

     const float spanLength = length(span);
     
     vec3 resR = vec3(0.0f);
     vec3 resMie = vec3(0.0f);

     float densityR = 0.0f;
     float densityMie = 0.0f;
     
     #if defined(SUN)
       const float theta = dot(direction, -lightDirection);
       const float zeta = cos(sunAngularRadius);
       if(theta < zeta)
       {
         return vec3(0);
       }
     #endif
     
     float phaseR = PhaseR(Angle);
     float phaseMie = PhaseMie(Angle);
     
     for(uint i = 0; i < integralSteps2; i++)
     {
         // A grazing ray can lose world height while rising above the curved planet.
         // Only concentrate samples at the far end if the ray actually hits ground.
         const float t0 = float(i) / float(integralSteps2);
         const float t1 = float(i + 1u) / float(integralSteps2);
         const float nearT = hitsGround ? 1.0f - (1.0f - t0) * (1.0f - t0) : t0 * t0;
         const float farT = hitsGround ? 1.0f - (1.0f - t1) * (1.0f - t1) : t1 * t1;
         const float dStep = spanLength * (farT - nearT);
         const vec3 point = origin + span * ((nearT + farT) * 0.5f);
         const float h = max(PlanetHeight(point), 0.0f);
         
         const float hr = exp(-h/H0R)  * dStep;
         const float hm = exp(-h/H0Mie) * dStep;
         
         // Scattering is sampled at the midpoint. Keep the full optical depth for the next step.
         const vec2 densityAtPoint = vec2(densityR, densityMie) + 0.5f * vec2(hr, hm);
         densityR  += hr;
         densityMie += hm;

         const float sunVisibility = SunVisibility(
           point,
           -lightDirection);
         if(sunVisibility <= 0.0f)
         {
            continue;
         }

         const vec3  toLight = IntersectSphere(point, -lightDirection, 0.0f, atmosphereRadius);
         const float hLight  = max(PlanetHeight(toLight), 0.0f);
         const vec2 lightDensity = LinearHeightDensity(
           h, hLight, length(toLight - point));
         vec3 aggr = exp(-B0R * (densityAtPoint.x + lightDensity.x) -
           B0Mie * 1.1f * (densityAtPoint.y + lightDensity.y));
        resR  += aggr * hr * sunVisibility;
        resMie += aggr * hm * sunVisibility;
    }
    
    #if defined(SUN)
    // Sun disk
        float planetEntryDistance = -1.0f;
        if(!RayEntersAltitudeSphere(
          origin,
          direction,
          0.0f,
          planetEntryDistance))
        {
            const float t = (1 - pow((1 - theta)/(1-zeta), 2));
            const float diskEdgeAttenuation = mix(0.83, 1.0f, t);
            const float solidAngle = max(
              2.0f * PI * (1.0f - cos(sunAngularRadius)),
              0.000001f);
            const vec3 sunDiskRadiance =
              max(data.sunIlluminance.xyz, vec3(0.0f)) / solidAngle;
            const vec3 atmosphereTransmittance = exp(
              -B0R * densityR - B0Mie * 1.1f * densityMie);
            return min(
              diskEdgeAttenuation * sunDiskRadiance *
                atmosphereTransmittance,
              vec3(maxHalfFloat));
        }
        else
        {
            return vec3(0);
        }
    #else
        const vec3 scattering =
          B0R * resR * phaseR + B0Mie * resMie * phaseMie;
        const vec3 ground = hitsGround ? max(data.groundRadiance.xyz, vec3(0.0f)) *
          exp(-B0R * densityR - B0Mie * 1.1f * densityMie) : vec3(0.0f);
        return min(
          max(data.sunIlluminance.xyz, vec3(0.0f)) * scattering + ground +
          (hitsGround ? vec3(0.0f) : vec3(0.76, 1.02, 1.42) * data.nightSkyLuminance),
          vec3(maxHalfFloat));
    #endif
  }
  
  #if defined(CLOUDS)
  float CloudsGetHeight(vec3 position)
  {
    return clamp((PlanetHeight(position) - cloudsStartHeight) / cloudsThickness, 0, 1);
  }
  
  struct CloudsDensityFilter
  {
    float weatherLod;
    float shapeLod;
    float detailWeight;
  };

  float CloudsSampleDensity(vec3 position, CloudsDensityFilter densityFilter)
  {
    const float height = CloudsGetHeight(position);
    if(height <= 0.0f || height >= 1.0f)
    {
      return 0.0f;
    }

    position.xz += vec2(0.1f, 0.05f) * frame.currentTime * 1000.0f;
    const vec2 uv = position.xz / 409600.0f + vec2(0.2f, 0.1f);
    const vec4 weather = textureLod(cloudsMapSampler, uv, densityFilter.weatherLod);
    const float coverage = data.cloudsCoverage * max(weather.r,
      clamp(data.cloudsCoverage - 0.5f, 0.0f, 1.0f) * weather.g * 2.0f);
    if(coverage <= 0.0f || height >= weather.b || weather.a <= 0.0f)
    {
      return 0.0f;
    }

    const float shape = clamp(height / 0.07f, 0.0f, 1.0f) *
      clamp((weather.b - height) / (0.65f * weather.b), 0.0f, 1.0f);
    // Extra coverage can fill the cloud interior, but must still vanish at the shell boundary.
    const float threshold = max(1.0f - coverage, 0.0f) + min(1.0f - coverage, 0.0f) * shape;
    if(shape <= threshold)
    {
      return 0.0f;
    }

    const vec3 lowMotion = vec3(-0.0021f, 0.0017f, -0.02f) * frame.currentTime * -0.5f;
    const float low = textureLod(cloudsNoiseLowSampler,
      lowMotion + position / 9000.0f, densityFilter.shapeLod).r * 0.85f;
    if((low + 0.15f) * shape <= threshold)
    {
      return 0.0f;
    }

    float detail = 0.5f;
    if(densityFilter.detailWeight > 0.0f)
    {
      const vec3 highMotion = vec3(0.021f, 0.017f, 0.0f) * frame.currentTime * -0.2f;
      const float high = textureLod(cloudsNoiseHighSampler,
        highMotion + position / 1300.0f, 0.0f).r;
      detail = mix(detail, high, densityFilter.detailWeight);
    }
    const float envelope = height * height * clamp(height / 0.15f, 0.0f, 1.0f) *
      clamp((1.0f - height) / 0.1f, 0.0f, 1.0f) * weather.a * 2.0f * data.cloudsDensity;

    return clamp(((low + 0.15f * detail) * shape - threshold) / coverage, 0.0f, 1.0f) * envelope;
  }

  float CloudsSampleDirectDensity(
    vec3 position, vec3 dirToSun, int nearSamples, CloudsDensityFilter densityFilter)
  {
    const float stepSize = cloudsThickness * 0.01f;
    // Spend the additional samples near the shading point. One midpoint still
    // covers the longer, outer segment for every setting.
    const float nearStep = 3.0f / float(nearSamples);
    float nearDensity = 0.0f;
    for (int sampleIndex = 0; sampleIndex < nearSamples; ++sampleIndex)
    {
      const float distance = (float(sampleIndex) + 0.5f) * nearStep * stepSize;
      nearDensity += CloudsSampleDensity(position + dirToSun * distance, densityFilter);
    }
    const float farDensity = CloudsSampleDensity(position + dirToSun * (6.0f * stepSize), densityFilter);
    return (nearStep * nearDensity + 6.0f * farDensity) * stepSize;
  }

  vec4 CloudsMarching(
    vec3 origin, vec3 viewDir, vec3 dirToSun, float angularFootprint, float maxTraceDistance)
  {
    vec3 atmosphereOrigin;
    float distanceToAtmosphere;
    if(!ResolveAtmosphereRayOrigin(origin, viewDir, atmosphereOrigin, distanceToAtmosphere))
    {
      return vec4(0.0f);
    }

    origin = atmosphereOrigin;
    const vec2 outer = RaySphereAtAltitude(origin, viewDir, cloudsStartHeight + cloudsThickness);
    const vec2 inner = RaySphereAtAltitude(origin, viewDir, cloudsStartHeight);
    float traceNear = max(outer.x, 0.0f);
    float traceFar = min(maxTraceDistance - distanceToAtmosphere, outer.y);
    if(PlanetHeight(origin) < cloudsStartHeight)
    {
      traceNear = max(traceNear, inner.y);
    }
    else if(inner.x > traceNear)
    {
      traceFar = min(traceFar, inner.x);
    }
    const float distanceToGround = NearestPositiveIntersection(
      RaySphereAtAltitude(origin, viewDir, 0.0f));
    if(distanceToGround > 0.0f)
    {
      traceFar = min(traceFar, distanceToGround);
    }
    const float span = traceFar - traceNear;
    if(span <= 0.0f)
    {
      return vec4(0.0f);
    }

    // Spend more samples on long, low-elevation rays. The taper keeps the
    // sample budget continuous as the view crosses between grazing and overhead.
    // Overcast intervals also perform more lighting samples, so keep a
    // slightly tighter budget for their grazing rays.
    const float grazingBudget = mix(104.0f, 94.0f, smoothstep(1.05f, 1.5f, data.cloudsCoverage));
    const float maxSamples = mix(grazingBudget, 54.0f, smoothstep(0.4f, 0.8f, viewDir.y));
    const float sampleCount = clamp(span / 260.0f, 1.0f, maxSamples);
    const int samples = int(ceil(sampleCount));
    const float stepSize = span / sampleCount;
    // Keep one phase per ray so adjacent samples represent equal intervals.
    // Give neighboring rays different phases to keep their volume slices from lining up.
    const uvec2 pixel = uvec2(gl_FragCoord.xy);
    const uvec2 block = pixel >> 1u;
    const uint seed = (block.x + block.y * 65537u) * 747796405u + 2891336453u;
    const uint scrambled = ((seed >> ((seed >> 28u) + 4u)) ^ seed) * 277803737u;
    const float rotation = float(((scrambled >> 22u) ^ scrambled) >> 8u) * (1.0f / 16777216.0f);
    const uint stratum = (pixel.x & 1u) | ((pixel.y & 1u) << 1u);
    const float sampleOffset = mix(0.35f, 0.65f, fract(rotation + float(stratum) * 0.25f));
    const vec3 entry = origin + viewDir * traceNear;
    // A pixel covers a wider patch of the cloud layer at grazing angles.
    // Filter both that patch and the interval represented by each ray sample.
    const vec3 layerNormal = normalize(entry + vec3(0.0f, earthRadius, 0.0f));
    const float cloudDistance = distanceToAtmosphere + traceNear + span * 0.33f;
    const float pixelFootprint = angularFootprint * cloudDistance /
      max(abs(dot(layerNormal, viewDir)), 0.15f);
    const float footprint = max(pixelFootprint, stepSize * 0.55f);
    const float weatherTexelsPerMeter = float(textureSize(cloudsMapSampler, 0).x) / 409600.0f;
    const float shapeTexelsPerMeter = float(textureSize(cloudsNoiseLowSampler, 0).x) / 9000.0f;
    const CloudsDensityFilter densityFilter = CloudsDensityFilter(
      log2(max(footprint * weatherTexelsPerMeter, 1.0f)),
      clamp(log2(max(footprint * shapeTexelsPerMeter, 1.0f)), 0.0f, 4.0f),
      1.0f - smoothstep(180.0f, 900.0f, max(stepSize, pixelFootprint)));
    const vec3 directSun = max(data.sunIlluminance.xyz, vec3(0.0f)) *
      DirectSunAtmosphereTransmittance(entry, dirToSun);
    const bool hasSun = max(max(directSun.r, directSun.g), directSun.b) > 0.000001f;
    const int orders = clamp(data.scatteringSteps, 0, 10);
    const int nearLightSamples = clamp(data.cloudLightSamples, 2, 4) - 1;
    const float mu = clamp(dot(viewDir, dirToSun), -1.0f, 1.0f);
    float orderExtinction[10];
    float orderScattering[10];
    float orderDensity = 1.0f;
    float orderIntensity = 1.0f;
    float phaseScale = 1.0f;
    if(hasSun)
    {
      for(int order = 0; order < orders; ++order)
      {
        orderExtinction[order] = data.cloudsAttenuation1 * orderDensity;
        orderScattering[order] = orderIntensity * (
          data.phaseInfluence1 * PhaseHenyeyGreenstein(mu, phaseScale * data.eccentrisy1) +
          data.phaseInfluence2 * PhaseHenyeyGreenstein(mu, phaseScale * data.eccentrisy2));
        orderDensity *= data.scatteringDensity;
        orderIntensity *= data.scatteringIntensity;
        phaseScale *= data.scatteringPhase;
      }
    }

    const float extinction = max(data.cloudsAttenuation1, 0.0f);
    float transmittance = 1.0f;
    float radiance = 0.0f;
    float previousDistance = 0.0f;
    float previousDensity = CloudsSampleDensity(entry, densityFilter);
    for(int i = 0; i <= samples && previousDistance < span && transmittance > 0.01f; ++i)
    {
      const float distance = i == samples ? span : min(span, (float(i) + sampleOffset) * stepSize);
      const float intervalLength = distance - previousDistance;
      const float density = CloudsSampleDensity(entry + viewDir * distance, densityFilter);
      // Resolve steep changes at a visible cloud boundary without repeating the
      // extra density sample in empty space or deep inside an opaque cloud.
      const float opticalDepthVariation = abs(density - previousDensity) * extinction * intervalLength;
      int substeps = 1;
      if(transmittance > 0.12f && opticalDepthVariation > 0.07f)
      {
        substeps = opticalDepthVariation > 0.25f ? 4 : 2;
      }
      const float segmentLength = intervalLength / float(substeps);
      float leftDensity = previousDensity;
      for(int segment = 0; segment < substeps && transmittance > 0.01f; ++segment)
      {
        const float offset = previousDistance + float(segment) * segmentLength;
        const float rightDensity = segment + 1 == substeps ? density
          : CloudsSampleDensity(entry + viewDir * (offset + segmentLength), densityFilter);
        const float densitySum = leftDensity + rightDensity;
        const float center = densitySum > 0.0f
          ? (leftDensity + 2.0f * rightDensity) / (3.0f * densitySum)
          : 0.5f;
        const float opticalDepth = 0.5f * densitySum * segmentLength;
        leftDensity = rightDensity;
        if(opticalDepth <= 0.0f)
        {
          continue;
        }
        const vec3 position = entry + viewDir * (offset + center * segmentLength);
        const float tau = extinction * opticalDepth;
        const float segmentTransmittance = exp(-tau);
        const float visibility = hasSun ? SunVisibility(position, dirToSun) : 0.0f;
        if(visibility > 0.0f)
        {
          const float lightDepth = CloudsSampleDirectDensity(position, dirToSun, nearLightSamples, densityFilter);
          float scattering = 0.0f;
          for(int order = 0; order < orders; ++order)
          {
            scattering += orderScattering[order] * exp(-orderExtinction[order] * lightDepth);
          }
          // Integrate Beer–Lambert attenuation within the segment.
          const float integratedDensity = tau < 0.001f
            ? opticalDepth * (1.0f - 0.5f * tau + tau * tau / 6.0f)
            : (1.0f - segmentTransmittance) / extinction;
          radiance += visibility * scattering * data.cloudsAttenuation2 *
            integratedDensity * transmittance;
        }
        transmittance *= segmentTransmittance;
      }
      previousDistance = distance;
      previousDensity = density;
    }
    return vec4(min(data.cloudScatteringScale * directSun * radiance,
      vec3(maxHalfFloat)), 1.0f - transmittance);
  }

  #endif
  
  void BuildSunBasis(vec3 dirToSun, out vec3 right, out vec3 up)
  {
      const vec3 referenceAxis = abs(dirToSun.y) < 0.999f
        ? vec3(0.0f, 1.0f, 0.0f)
        : vec3(1.0f, 0.0f, 0.0f);
      right = normalize(cross(dirToSun, referenceAxis));
      up = normalize(cross(right, dirToSun));
  }
  
  void main()
  {
    outColor = vec4(0.0f, 0.0f, 0.0f, 1.0f);
    vec4 dirWorldSpace = vec4(0);
    
    // Keep the actual camera position. Atmospheric functions resolve a ray
    // crossing the datum geometrically, including cameras below world y=0.
    const vec3 origin = frame.cameraPosition.xyz;
    const vec3 dirToSun = normalize(-data.lightDirection.xyz);
    
    #if defined(COMPOSE)
       vec2 uv = fragTexcoord.xy;
       uv.y = 1 - uv.y;
       
       dirWorldSpace.xyz = ScreenSpaceToViewSpace(uv, 1.0f, frame.invProjection).xyz;
       dirWorldSpace.z *= -1;
       dirWorldSpace = vec4(normalize(transpose(mat3(frame.view)) * dirWorldSpace.xyz), 0.0f);
        
       outColor.xyz = textureLod(skySampler, fragTexcoord, 0.0).xyz;

       vec3 right;
       vec3 up;
       BuildSunBasis(dirToSun, right, up);

       float dx = dot(dirWorldSpace.xyz - dirToSun, right);
       float dy = dot(dirWorldSpace.xyz - dirToSun, up);
       
       const bool facesSun = dot(dirWorldSpace.xyz, dirToSun) > 0.0f;
            
       if(dx > -sunAngularRadius && 
          dy > -sunAngularRadius && 
          dx < sunAngularRadius && 
          dy < sunAngularRadius && 
          facesSun)
       {
         vec2 sunUv = ((vec2(dx, dy) / sunAngularRadius) + 1.0f) / 2.0f;
         sunUv.y = 1 - sunUv.y;
         sunUv.x = 1 - sunUv.x;
         const vec3 sunColor = textureLod(sunSampler, sunUv, 0.0).xyz;
         outColor.xyz += sunColor;
         if(any(greaterThan(sunColor, vec3(0.0f))))
         {
           // Reserve zero alpha on the opaque sky for the explicit solar disk.
           // Bloom uses it to retain solar energy without weakening the global
           // firefly filter for stars and isolated HDR pixels.
           outColor.a = 0.0f;
         }
       }

    #elif defined(CLOUDS)
      const float cloudsVisibilityEpsilon = 0.0001f;
      if(data.cloudsDensity <= cloudsVisibilityEpsilon ||
         data.cloudsCoverage <= cloudsVisibilityEpsilon)
      {
          outColor = vec4(0.0f);
          return;
      }

      vec2 uv = fragTexcoord.xy;
      uv.y = 1 - uv.y;
      dirWorldSpace.xyz = ScreenSpaceToViewSpace(uv, 1.0f, frame.invProjection).xyz;
      dirWorldSpace.z *= -1;
      const vec3 viewDir = normalize(transpose(mat3(frame.view)) * dirWorldSpace.xyz);
      // Evaluate derivatives before dithering or horizon culling makes the quad divergent.
      const float angularFootprint = max(length(dFdx(viewDir)), length(dFdy(viewDir)));

      #if defined(DITHER)
       vec2 ditherUv = vec2(mod(gl_FragCoord.x, 4), mod(gl_FragCoord.y, 4)) / 4.0f;
       float dither = mod(round(texture(g_ditherPatternSampler, ditherUv).r * 255), 4);
       if(dither != mod(PushConstants.ditherPattern, 4))
       {
           discard;
       }
      #endif

       float horizon = 1.0f;
       
       horizon -= exp(-abs(dot(viewDir, vec3(0.0, 1.0, 0.0))) * data.fog);
       horizon = horizon * horizon * horizon;
       horizon += 1 - clamp((cloudsStartHeight - PlanetHeight(origin)) / 500, 0, 1);
       horizon = clamp(horizon, 0, 1);
       
       if(horizon <= cloudsVisibilityEpsilon)
       {
         outColor = vec4(0.0f);
         return;
       }

       // Fill the background independently of the depth in partially covered pixels.
       const vec4 rawClouds = CloudsMarching(
         origin,
         viewDir,
         dirToSun,
         angularFootprint,
         bigDistance);
       const float opacity = clamp(rawClouds.a * horizon, 0.0f, 1.0f);
       if(opacity <= cloudsVisibilityEpsilon)
       {
           outColor = vec4(0.0f);
           return;
       }

       const vec3 skyRadiance = max(
         textureLod(skySampler, fragTexcoord, 0.0).xyz,
         vec3(0.0f));

       // CloudsMarching integrates direct radiance in premultiplied form.
       // Approximate hemispherical skylight with a bounded artistic weight and
       // keep it in the same HDR units as the atmospheric sky. The cloud pass
       // uses standard alpha blending, so convert the complete premultiplied
       // result to straight alpha exactly once before composition.
       const float ambientWeight = 1.0f - exp(-max(data.ambient, 0.0f));
       const vec3 ambientScattering =
         skyRadiance * ambientWeight * rawClouds.a;
       const vec3 premultipliedRadiance =
         (rawClouds.xyz + ambientScattering) * horizon;
       outColor = vec4(
         premultipliedRadiance / max(opacity, cloudsVisibilityEpsilon),
         opacity);
    #elif defined(SUN)
    
        // World space
        const vec2 sunAngular = vec2(mix(-sunAngularRadius, sunAngularRadius, fragTexcoord.x),
                                    mix(-sunAngularRadius, sunAngularRadius, fragTexcoord.y));

        vec3 right;
        vec3 up;
        BuildSunBasis(dirToSun, right, up);

        vec3 viewDir = Rotate(dirToSun, up, sunAngular.x);
        dirWorldSpace.xyz = normalize(Rotate(viewDir, cross(dirToSun, up), sunAngular.y));
        
        outColor = vec4(0,0,0,0);

        const vec4 sunClip = frame.projection * frame.view * dirWorldSpace;
        float cloudOpacity = 0.0f;
        if(sunClip.w > 0.000001f)
        {
            const vec2 sunNdc = sunClip.xy / sunClip.w;
            const vec2 sunUv = vec2(
              sunNdc.x * 0.5f + 0.5f,
              0.5f - sunNdc.y * 0.5f);
            if(all(greaterThanEqual(sunUv, vec2(0.0f))) &&
               all(lessThanEqual(sunUv, vec2(1.0f))))
            {
                cloudOpacity = textureLod(cloudsSampler, sunUv, 0.0).a;
            }
        }

        const float cloudTransmittance =
          1.0f - clamp(cloudOpacity, 0.0f, 1.0f);
        outColor.xyz = SkyLighting(origin, dirWorldSpace.xyz, -dirToSun) * cloudTransmittance;
        
    #else
        vec2 uv = fragTexcoord.xy;
        uv.y = 1 - uv.y;
      
        dirWorldSpace.xyz = ScreenSpaceToViewSpace(fragTexcoord.xy, 1.0f, frame.invProjection).xyz;
        dirWorldSpace.z *= -1;
        dirWorldSpace = normalize(inverse(frame.view) * dirWorldSpace);
        
        outColor.xyz = SkyLighting(origin, dirWorldSpace.xyz, -dirToSun);
    #endif

    if(any(isnan(outColor.xyz)) || any(isinf(outColor.xyz)))
    {
        outColor.xyz = vec3(0.0f);
    }
    outColor.xyz = clamp(outColor.xyz, vec3(0.0f), vec3(maxHalfFloat));
    if(isnan(outColor.a) || isinf(outColor.a))
    {
        outColor.a = 0.0f;
    }
    outColor.a = clamp(outColor.a, 0.0f, 1.0f);
  }
