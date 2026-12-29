---
includes:
- Shaders/Constants.glsl
- Shaders/Math.glsl
- Shaders/Lighting.glsl
- Shaders/GlobalIllumination.glsl
- Shaders/Motions.glsl
- Shaders/ForwardLighting.glsl

defines:
 - ALPHA_CUTOUT
 - SKINNING
 - CLEAR_COAT
 - SHEEN
 - TRANSMISSION
 - MATERIAL_IOR
 - SUPPORT_LIGHTS_OVERFLOW
 - MOTIONS
 - DEPTH_ONLY
 - SSLR_SURFACE
 - SSLR

defaultUniformsVec4:
  material.baseColorFactor: [1, 1, 1, 1]
  material.emissiveFactor: [0, 0, 0, 0]
defaultUniformsFloat:
  material.roughnessFactor: 1
  material.metallicFactor: 0
  material.normalScale: 1
  material.alphaCutoff: 0.5
  material.occlusionStrength: 1

glslCommon: |
  #version 460
  #define SAILOR_MOBILE_TANGENTS
  #define SSLR_CONTINUOUS_DEPTH
  #extension GL_ARB_separate_shader_objects : enable
  #extension GL_EXT_nonuniform_qualifier : require

glslVertex: |
  layout(location=DefaultPositionBinding) in vec3 inPosition;
  layout(location=DefaultNormalBinding) in vec3 inNormal;
  layout(location=DefaultTexcoordBinding) in vec2 inTexcoord;
  layout(location=DefaultColorBinding) in vec4 inColor;
  layout(location=DefaultTangentBinding) in vec3 inTangent;
  layout(location=DefaultBitangentBinding) in vec3 inBitangent;
  #ifdef SKINNING
    layout(location=DefaultBoneIdsBinding) in uvec4 inBoneIds;
    layout(location=DefaultBoneWeightsBinding) in vec4 inBoneWeights;
  #endif

  layout(location=0)
  flat out uint materialInstance;
  
  layout(location=1) out Vertex
  {
    vec2 texcoord;
    vec3 worldPosition;
    vec3 normal;
    vec4 color;
    FORWARD_TANGENT_FRAME tangentBasis;
  #ifdef TRANSMISSION
    flat vec3 modelScale;
  #endif
  } vout;
  
  struct BoneData
  {
    mat4 matrix;
  };

  const uint INVALID_SKELETON_OFFSET = 0xFFFFFFFFu;
  
  #ifdef SKINNING
  layout(std430, set = 5, binding = 0) readonly buffer BoneMatricesSSBO
  {
      BoneData instance[];
  } bones;
  #endif
  
  void main()
  {
    uint instanceIndex = instanceIndices.instance[gl_InstanceIndex];
    mat4 modelMatrix = data.instance[instanceIndex].model;
  #if defined(TRANSMISSION) && !defined(DEPTH_ONLY)
    mat3 instanceLinearMatrix = mat3(modelMatrix);
    vout.modelScale = vec3(
      length(instanceLinearMatrix[0]),
      length(instanceLinearMatrix[1]),
      length(instanceLinearMatrix[2])) *
      data.instance[instanceIndex].bakedVolumeScale.xyz;
  #endif
  #ifdef SKINNING
    uint offset = data.instance[instanceIndex].skeletonOffset;

    if (offset != INVALID_SKELETON_OFFSET)
    {
      mat4 skinMatrix = bones.instance[offset + inBoneIds.x].matrix * inBoneWeights.x +
                        bones.instance[offset + inBoneIds.y].matrix * inBoneWeights.y +
                        bones.instance[offset + inBoneIds.z].matrix * inBoneWeights.z +
                        bones.instance[offset + inBoneIds.w].matrix * inBoneWeights.w;

      modelMatrix *= skinMatrix;
    }
  #endif

  #ifdef DEPTH_ONLY
    vec4 vertexPosition = modelMatrix * vec4(inPosition, 1.0);
    gl_Position = frame.projection * (frame.view * vertexPosition);
  #else
    BuildForwardVertexFrame(
      modelMatrix,
      inPosition,
      inNormal,
      inTangent,
      inBitangent,
      vout.worldPosition,
      vout.normal,
      vout.tangentBasis);
    reflectionProbeIndex = data.instance[instanceIndex].reflectionProbeIndex;
  #endif

    vout.color = inColor;
    vout.texcoord = inTexcoord;
    materialInstance = data.instance[instanceIndex].materialInstance;
  #if defined(MOTIONS) && !defined(DEPTH_ONLY)
    ObjectMotionData motion = data.instance[instanceIndex].motion;
    bool historyValid = motion.state.y != 0u;
    vec4 oldPosition = vec4(inPosition, 1.0);
  #ifdef SKINNING
    if(data.instance[instanceIndex].skeletonOffset != INVALID_SKELETON_OFFSET)
      oldPosition = PreviousMotionPosition(inPosition, inBoneIds, inBoneWeights, motion.state.x, historyValid);
  #endif
    WriteMotionVertex(gl_Position, previousFrame.projection *
      (previousFrame.view * (motion.previousModel * oldPosition)), historyValid, motion.state.z != 0u);
  #endif
  }

glslFragment: |
  layout(location=0)
  flat in uint materialInstance;
  
  layout(location=1) in Vertex
  {   
    vec2 texcoord;
    vec3 worldPosition;
    vec3 normal;
    vec4 color;
    FORWARD_TANGENT_FRAME tangentBasis;
  #ifdef TRANSMISSION
    flat vec3 modelScale;
  #endif
  } vin;
  
  #ifndef DEPTH_ONLY
  layout(location=0) out vec4 outColor;
  #ifdef SSLR_SURFACE
  layout(location=2) out vec4 outReflectionSurface;
  layout(location=3) out vec4 outReflectionFallback;
  #endif
  #if defined(SSLR) && defined(TRANSMISSION)
  layout(set=2, binding=3) uniform sampler2D g_sceneDepthSampler;
  #endif
  #endif

  #ifdef SHEEN
  layout(set=1, binding=19) uniform samplerCube g_sheenEnvCubemap;
  #endif
  
  struct MaterialData
  {
    vec4 baseColorFactor;
    vec4 emissiveFactor;

    float metallicFactor;
    float roughnessFactor;
    float occlusionStrength;
    float normalScale;
    float alphaCutoff;

    uint baseColorSampler;
    uint normalSampler;
    uint ormSampler;
    uint occlusionSampler;
    uint emissiveSampler;

    float clearcoatFactor;
    float clearcoatRoughnessFactor;
    float clearcoatNormalScale;

    float sheenRoughnessFactor;
    vec4 sheenColorFactor;

    uint clearcoatSampler;
    uint clearcoatRoughnessSampler;
    uint clearcoatNormalSampler;
    uint sheenColorSampler;
    uint sheenRoughnessSampler;

  #ifdef TRANSMISSION
    float transmissionFactor;
    uint transmissionSampler;
    float thicknessFactor;
    float attenuationDistance;
  #endif
  #if defined(TRANSMISSION) || defined(MATERIAL_IOR)
    float indexOfRefraction;
  #endif
  #ifdef TRANSMISSION
    uint thicknessSampler;
    vec4 attenuationColor;
  #endif
  };
  
  layout(std430, set = 3, binding = 0) readonly buffer MaterialDataSSBO
  {
      MaterialData instance[];
  } material;
  
  MaterialData GetMaterialData()
  {
      return material.instance[materialInstance];
  }

  float ResolveMaterialIndexOfRefraction(MaterialData materialData)
  {
  #if defined(TRANSMISSION) || defined(MATERIAL_IOR)
    return max(materialData.indexOfRefraction, 1.0);
  #else
    return 1.5;
  #endif
  }

  #ifdef TRANSMISSION
  float ApplyIorToRoughness(float roughness, float ior)
  {
    return roughness * clamp(ior * 2.0 - 2.0, 0.0, 1.0);
  }

  float NdfGGXAlpha(float cosLh, float alphaRoughness)
  {
    float alphaSq = alphaRoughness * alphaRoughness;
    float denominator = cosLh * cosLh * (alphaSq - 1.0) + 1.0;
    return alphaSq / max(PI * denominator * denominator, Epsilon);
  }

  float VisibilityGGXAlpha(float cosLi, float cosLo, float alphaRoughness)
  {
    float alphaSq = alphaRoughness * alphaRoughness;
    float ggxV = cosLi * sqrt(cosLo * cosLo * (1.0 - alphaSq) + alphaSq);
    float ggxL = cosLo * sqrt(cosLi * cosLi * (1.0 - alphaSq) + alphaSq);
    float ggx = ggxV + ggxL;
    return ggx > Epsilon ? 0.5 / ggx : 0.0;
  }

  vec3 GetRefractionDirection(
    vec3 normal,
    vec3 view,
    float ior)
  {
    vec3 refractedDirection = refract(-view, normalize(normal), 1.0 / ior);
    float refractedLengthSquared = dot(refractedDirection, refractedDirection);
    if(refractedLengthSquared <= Epsilon)
    {
      return vec3(0.0);
    }

    return refractedDirection * inversesqrt(refractedLengthSquared);
  }

  vec3 GetVolumeTransmissionRay(
    vec3 refractedDirection,
    float thickness,
    vec3 modelScale)
  {
    return refractedDirection * thickness * modelScale;
  }

  vec3 GetVolumeAttenuation(
    float transmissionDistance,
    vec3 attenuationColor,
    float attenuationDistance)
  {
    if(transmissionDistance <= Epsilon ||
      attenuationDistance >= 3.402823466e+38)
    {
      return vec3(1.0);
    }

    float attenuationExponent = transmissionDistance /
      max(attenuationDistance, Epsilon);
    bvec3 fullyAbsorbed = lessThanEqual(attenuationColor, vec3(0.0));
    vec3 attenuation = pow(
      max(attenuationColor, vec3(Epsilon)),
      vec3(attenuationExponent));
    return mix(attenuation, vec3(0.0), fullyAbsorbed);
  }
  #endif

  vec3 CalculateLighting(
    LightData lightData,
    ForwardLightSample lightSample,
    MaterialData materialData,
    ForwardPbrMaterial forwardMaterial,
    vec3 surfaceToCamera,
    float cosLo,
    vec3 normal,
    vec3 worldPosition)
  {
    vec3 directLighting = EvaluateForwardPbrDirectLighting(
      lightSample,
      forwardMaterial,
      surfaceToCamera,
      cosLo,
      normal);
    const float falloff = lightSample.falloff;
    const float shadow = lightSample.shadow;
    const vec3 lightRadiance = lightSample.radiance;

  #ifdef TRANSMISSION
    vec3 refractionNormal = normal;
    vec3 refractionDirection = GetRefractionDirection(
      refractionNormal,
      surfaceToCamera,
      materialData.indexOfRefraction);
    vec3 transmissionRay = GetVolumeTransmissionRay(
      refractionDirection,
      materialData.thicknessFactor,
      vin.modelScale);
    float transmissionRayLength = length(transmissionRay);
    float canTransmit = step(Epsilon, dot(
      refractionDirection,
      refractionDirection));
    float dielectricTransmission = materialData.transmissionFactor *
      (1.0 - clamp(materialData.metallicFactor, 0.0, 1.0));

    if(canTransmit > 0.0 &&
      dielectricTransmission > Epsilon)
    {
      vec3 exitPointToLight = lightData.type == 0 ?
        -lightData.direction :
        lightData.worldPosition - (worldPosition + transmissionRay);
      float exitPointToLightLength = length(exitPointToLight);
      if(exitPointToLightLength > Epsilon)
      {
        vec3 transmissionLi = exitPointToLight / exitPointToLightLength;
        vec3 mirroredLiVector =
          transmissionLi +
          2.0 * refractionNormal *
            dot(-transmissionLi, refractionNormal);
        float mirroredLiLengthSquared = dot(
          mirroredLiVector,
          mirroredLiVector);
        if(mirroredLiLengthSquared > Epsilon)
        {
          vec3 mirroredLi = mirroredLiVector *
            inversesqrt(mirroredLiLengthSquared);
          vec3 transmissionHalfVector = mirroredLi + surfaceToCamera;
          float transmissionHalfLengthSquared = dot(
            transmissionHalfVector,
            transmissionHalfVector);
          if(transmissionHalfLengthSquared > Epsilon)
          {
            vec3 transmissionH = transmissionHalfVector *
              inversesqrt(transmissionHalfLengthSquared);
            float alphaRoughness = ApplyIorToRoughness(
              materialData.roughnessFactor * materialData.roughnessFactor,
              materialData.indexOfRefraction);
            float transmissionDistribution = NdfGGXAlpha(
              clamp(dot(refractionNormal, transmissionH), 0.0, 1.0),
              max(alphaRoughness, Epsilon));
            float transmissionCosLi = clamp(
              dot(refractionNormal, mirroredLi),
              0.0,
              1.0);
            float transmissionCosLo = clamp(
              dot(refractionNormal, surfaceToCamera),
              0.0,
              1.0);
            float transmissionVisibility = VisibilityGGXAlpha(
              transmissionCosLi,
              transmissionCosLo,
              max(alphaRoughness, Epsilon));
            vec3 transmissionFresnel = vec3(FresnelDielectric(
              clamp(abs(dot(surfaceToCamera, transmissionH)), 0.0, 1.0),
              1.0,
              materialData.indexOfRefraction));

            float transmissionFalloff = falloff;
            if(lightData.type == 1)
            {
              transmissionFalloff = CalculateLocalLightRangeAttenuation(
                lightData,
                exitPointToLightLength);
            }
            else if(lightData.type == 2)
            {
              transmissionFalloff = CalculateLocalLightRangeAttenuation(
                lightData,
                exitPointToLightLength) *
                CalculateSpotLightAngularAttenuation(
                  lightData,
                  transmissionLi);
            }

            vec3 volumeAttenuation = GetVolumeAttenuation(
              transmissionRayLength,
              materialData.attenuationColor.rgb,
              materialData.attenuationDistance);
            directLighting += materialData.baseColorFactor.rgb *
              transmissionDistribution * transmissionVisibility *
              volumeAttenuation * (vec3(1.0) - transmissionFresnel) *
              dielectricTransmission * lightRadiance * transmissionFalloff;
          }
        }
      }
    }
  #endif

    // Total contribution for this light.
    return shadow * directLighting;
  }
  
  #ifdef CLEAR_COAT
  vec3 ClearCoatLighting(
    ForwardLightSample lightSample,
    float factor,
    float roughness,
    vec3 surfaceToCamera,
    float cosLo,
    vec3 normal,
    out float layerWeight)
  {
    vec3 halfVector = lightSample.direction + surfaceToCamera;
    float halfVectorLengthSquared = dot(halfVector, halfVector);
    vec3 halfDirection = halfVectorLengthSquared > Epsilon
      ? halfVector * inversesqrt(halfVectorLengthSquared)
      : normal;
    float halfViewCosine = clamp(
      abs(dot(halfDirection, surfaceToCamera)),
      0.0,
      1.0);
    layerWeight = clamp(
      factor * FresnelSchlick(Fdielectric, halfViewCosine).x,
      0.0,
      1.0);
    float cosLi = max(0.0, dot(normal, lightSample.direction));
    float cosLh = max(0.0, dot(normal, halfDirection));
    float distribution = NdfGGX(cosLh, roughness);
    float visibility = GeometrySmithGGXCorrelated(
      cosLi,
      cosLo,
      roughness);
    vec3 specularBrdf = vec3(
      distribution * visibility /
        max(Epsilon, 4.0 * cosLi * cosLo));
    return lightSample.shadow * specularBrdf *
      lightSample.radiance * cosLi * lightSample.falloff;
  }

  vec3 ClearCoatAmbientLighting(
    float roughness,
    vec3 reflectionDirection,
    vec3 worldPosition,
    float cosLo,
    float ambientOcclusion,
    float environmentVisibility)
  {
    vec3 specularIrradiance = SampleForwardEnvironment(g_envCubemap, g_localEnvCubemap,
      worldPosition, reflectionDirection, roughness, cosLo, ambientOcclusion, environmentVisibility);
    vec2 clearcoatBrdf = texture(
      g_brdfSampler,
      vec2(clamp(cosLo, 0.0, 1.0), roughness)).rg;
    float integratedCoatResponse = max(
      clearcoatBrdf.x + clearcoatBrdf.y,
      0.0);
    return specularIrradiance * integratedCoatResponse;
  }
  #endif

  #ifdef SHEEN
  float ResolveSheenAlbedoScaling(
    float cosine,
    float roughness,
    vec3 color)
  {
    float directionalAlbedo = texture(
      g_brdfSampler,
      clamp(vec2(cosine, roughness), vec2(0.0), vec2(1.0))).b;
    float maximumColor = max(color.r, max(color.g, color.b));
    return clamp(
      1.0 - maximumColor * directionalAlbedo,
      0.0,
      1.0);
  }

  vec3 SheenLighting(
    ForwardLightSample lightSample,
    float roughness,
    vec3 color,
    vec3 surfaceToCamera,
    float cosLo,
    vec3 normal,
    out float albedoScaling)
  {
    vec3 halfVector = lightSample.direction + surfaceToCamera;
    float halfVectorLengthSquared = dot(halfVector, halfVector);
    vec3 halfDirection = halfVectorLengthSquared > Epsilon
      ? halfVector * inversesqrt(halfVectorLengthSquared)
      : normal;
    float cosLi = max(0.0, dot(normal, lightSample.direction));
    float cosLh = max(0.0, dot(normal, halfDirection));
    float distribution = NdfCharlie(cosLh, roughness);
    float visibility = VisibilitySheen(cosLi, cosLo, roughness);
    albedoScaling = min(
      ResolveSheenAlbedoScaling(cosLo, roughness, color),
      ResolveSheenAlbedoScaling(cosLi, roughness, color));
    vec3 specularBrdf = color * distribution * visibility;
    return lightSample.shadow * specularBrdf *
      lightSample.radiance * cosLi * lightSample.falloff;
  }

  vec3 SheenAmbientLighting(
    float roughness,
    vec3 color,
    vec3 reflectionDirection,
    vec3 worldPosition,
    float cosLo,
    float ambientOcclusion,
    float environmentVisibility)
  {
    vec3 specularIrradiance = SampleForwardEnvironment(g_sheenEnvCubemap, g_localSheenEnvCubemap,
      worldPosition, reflectionDirection, roughness, cosLo, ambientOcclusion, environmentVisibility, true);
    float directionalAlbedo = texture(
      g_brdfSampler,
      clamp(vec2(cosLo, roughness), vec2(0.0), vec2(1.0))).b;
    return color * directionalAlbedo *
      specularIrradiance;
  }
  #endif
  
  void main() 
  {
  #if !defined(DEPTH_ONLY) || defined(ALPHA_CUTOUT)
    MaterialData material = GetMaterialData();
    if(material.baseColorSampler != 0)
    {
      material.baseColorFactor = material.baseColorFactor * texture(textureSamplers[nonuniformEXT(ResolveTextureSamplerIndex(material.baseColorSampler))], vin.texcoord);
    }
    material.baseColorFactor *= vin.color;

  #ifdef ALPHA_CUTOUT
    if(material.baseColorFactor.a < material.alphaCutoff)
    {
      discard;
    }
  #endif

  #endif
  #ifndef DEPTH_ONLY
    const vec3 viewDirection = normalize(vin.worldPosition - frame.cameraPosition.xyz);
    // gl_FragCoord is expressed in the full scene render extent. AO and the
    // resolved GI target are lower-resolution resources, so their texture size
    // must not be used to normalize the screen coordinate.
    const vec2 viewportUv = gl_FragCoord.xy *
      rcp(vec2(frame.viewportSize));

    if(material.ormSampler != 0)
    {
      vec4 orm = texture(textureSamplers[nonuniformEXT(ResolveTextureSamplerIndex(material.ormSampler))], vin.texcoord);
      material.metallicFactor = material.metallicFactor * orm.b;
      material.roughnessFactor = material.roughnessFactor * orm.g;
    }
    material.metallicFactor = clamp(
      material.metallicFactor,
      0.0,
      1.0);
    material.roughnessFactor = clamp(
      material.roughnessFactor,
      0.001,
      1.0);

    float screenSpaceOcclusion = 1.0;
  #ifndef DISABLE_SCREEN_SPACE_AO
    screenSpaceOcclusion = texture(g_aoSampler, viewportUv).r;
  #endif
    float occlusion = screenSpaceOcclusion;
    if(material.occlusionSampler != 0)
    {
      float occlusionTex = texture(textureSamplers[nonuniformEXT(ResolveTextureSamplerIndex(material.occlusionSampler))], vin.texcoord).r;
      float mixed = mix(1.0, occlusionTex, material.occlusionStrength);
      occlusion = min(occlusion, mixed);
    }
    material.occlusionStrength = occlusion;

    if(material.emissiveSampler != 0)
    {
      material.emissiveFactor = material.emissiveFactor * texture(textureSamplers[nonuniformEXT(ResolveTextureSamplerIndex(material.emissiveSampler))], vin.texcoord);
    }

  #ifdef CLEAR_COAT
    if(material.clearcoatSampler != 0)
    {
      material.clearcoatFactor = material.clearcoatFactor * texture(textureSamplers[nonuniformEXT(ResolveTextureSamplerIndex(material.clearcoatSampler))], vin.texcoord).r;
    }
    if(material.clearcoatRoughnessSampler != 0)
    {
      material.clearcoatRoughnessFactor = material.clearcoatRoughnessFactor * texture(textureSamplers[nonuniformEXT(ResolveTextureSamplerIndex(material.clearcoatRoughnessSampler))], vin.texcoord).g;
    }
    material.clearcoatFactor = clamp(
      material.clearcoatFactor,
      0.0,
      1.0);
    material.clearcoatRoughnessFactor = clamp(
      material.clearcoatRoughnessFactor,
      0.001,
      1.0);
  #endif
  #ifdef SHEEN
    if(material.sheenColorSampler != 0)
    {
      material.sheenColorFactor.rgb = material.sheenColorFactor.rgb * texture(textureSamplers[nonuniformEXT(ResolveTextureSamplerIndex(material.sheenColorSampler))], vin.texcoord).rgb;
    }
    if(material.sheenRoughnessSampler != 0)
    {
      material.sheenRoughnessFactor = material.sheenRoughnessFactor * texture(textureSamplers[nonuniformEXT(ResolveTextureSamplerIndex(material.sheenRoughnessSampler))], vin.texcoord).a;
    }
    material.sheenColorFactor = clamp(
      material.sheenColorFactor,
      vec4(0.0),
      vec4(1.0));
    material.sheenRoughnessFactor = clamp(
      material.sheenRoughnessFactor,
      0.001,
      1.0);
  #endif
  #if defined(TRANSMISSION) || defined(MATERIAL_IOR)
    material.indexOfRefraction = max(material.indexOfRefraction, 1.0);
  #endif
  #ifdef TRANSMISSION
    material.transmissionFactor = clamp(material.transmissionFactor, 0.0, 1.0);
    if(material.transmissionSampler != 0)
    {
      material.transmissionFactor *= texture(textureSamplers[nonuniformEXT(ResolveTextureSamplerIndex(material.transmissionSampler))], vin.texcoord).r;
    }
    material.thicknessFactor = max(material.thicknessFactor, 0.0);
    if(material.thicknessSampler != 0)
    {
      material.thicknessFactor *= texture(textureSamplers[nonuniformEXT(ResolveTextureSamplerIndex(material.thicknessSampler))], vin.texcoord).g;
    }
    material.attenuationDistance = max(material.attenuationDistance, Epsilon);
    material.attenuationColor = clamp(material.attenuationColor, vec4(0.0), vec4(1.0));
  #endif

    float diffuseWeight = 1.0;
  #ifdef TRANSMISSION
    diffuseWeight -= material.transmissionFactor;
  #endif
    const ForwardPbrMaterial forwardMaterial = ForwardPbrMaterial(
      material.baseColorFactor.xyz,
      material.metallicFactor,
      material.roughnessFactor,
      material.occlusionStrength,
      diffuseWeight,
      ResolveMaterialIndexOfRefraction(material));

    vec3 geometricNormal;
    vec3 vertexNormal;
    mat3 tangentBasis;
    ResolveFragmentSurfaceGeometry(
      vin.worldPosition,
      -viewDirection,
      vin.normal,
      vin.tangentBasis,
      geometricNormal,
      vertexNormal,
      tangentBasis);
    vec3 normal;
    if(material.normalSampler != 0)
    {
      normal = 2.0 * texture(textureSamplers[nonuniformEXT(ResolveTextureSamplerIndex(material.normalSampler))], vin.texcoord).rgb - 1.0;
      normal.xy *= material.normalScale;
      normal = NormalizeOrFallback(
        tangentBasis * normal,
        vertexNormal);
      normal = KeepShadingNormalOnGeometricSurface(
        normal,
        geometricNormal);
    }
    else
    {
      normal = vertexNormal;
    }

  #ifdef CLEAR_COAT
    vec3 clearcoatNormal = vertexNormal;
    if(material.clearcoatNormalSampler != 0)
    {
      clearcoatNormal = 2.0 * texture(textureSamplers[nonuniformEXT(ResolveTextureSamplerIndex(material.clearcoatNormalSampler))], vin.texcoord).rgb - 1.0;
      clearcoatNormal.xy *= material.clearcoatNormalScale;
      clearcoatNormal = NormalizeOrFallback(
        tangentBasis * clearcoatNormal,
        vertexNormal);
      clearcoatNormal = KeepShadingNormalOnGeometricSurface(
        clearcoatNormal,
        geometricNormal);
    }
    float cosLoCC = max(0.0, dot(clearcoatNormal, -viewDirection));
    vec3 LrCC = 2.0 * cosLoCC * clearcoatNormal + viewDirection;
    float clearcoatViewLayerWeight = clamp(
      material.clearcoatFactor *
        FresnelSchlick(Fdielectric, cosLoCC).x,
      0.0,
      1.0);
  #endif

    const bool bEvaluateDirectLighting =
      !GlobalIlluminationDebugSuppressesDirectLighting();
    vec3 emissiveLighting = material.emissiveFactor.xyz;
  #ifdef CLEAR_COAT
    emissiveLighting *= 1.0 - clearcoatViewLayerWeight;
  #endif
    outColor.xyz = bEvaluateDirectLighting
      ? emissiveLighting
      : vec3(0.0);
    
    // Angle between surface normal and outgoing light direction.
    float cosLo = max(0.0, dot(normal, -viewDirection));
    
    // Specular reflection vector.
    vec3 Lr = 2.0 * cosLo * normal + viewDirection;
    
    // Fresnel reflectance at normal incidence (for metals use albedo color).
  #if defined(TRANSMISSION) || defined(MATERIAL_IOR)
    float iorFresnel = (material.indexOfRefraction - 1.0) / (material.indexOfRefraction + 1.0);
    vec3 F0 = mix(vec3(iorFresnel * iorFresnel), material.baseColorFactor.xyz, material.metallicFactor);
  #else
    vec3 F0 = mix(Fdielectric, material.baseColorFactor.xyz, material.metallicFactor);
  #endif
    
    ForwardLightList lightList = ForwardLightList(0u, 0u, false);
    const bool bEvaluateIndirectMaterialLighting =
      !GlobalIlluminationDebugUsesProbeData();
    if(bEvaluateDirectLighting)
    {
      lightList = ResolveForwardLightList(gl_FragCoord.xy);
    }
    
    float environmentVisibility = 1.0;
    vec3 specularFallback;
    vec3 ambientLighting = CalculateForwardAmbientLighting(
      forwardMaterial,
      F0,
      Lr,
      normal,
      geometricNormal,
      vin.worldPosition,
      -viewDirection,
      cosLo,
      viewportUv,
      environmentVisibility,
      specularFallback);
    if(bEvaluateIndirectMaterialLighting)
    {
  #if defined(SSLR) && defined(TRANSMISSION)
      vec3 receiver = (frame.view * vec4(vin.worldPosition, 1.0)).xyz;
      float receiverDistance = length(receiver);
      float screenWeight = (1.0 - smoothstep(65.0, 100.0, receiverDistance)) *
        (1.0 - smoothstep(0.58, 0.8, material.roughnessFactor));
      if (screenWeight > 0.0)
      {
        vec3 viewNormal = normalize(mat3(frame.view) * normal);
        vec4 reflection = TraceScreenSpaceReflection(g_sceneDepthSampler,
          g_transmissionFramebufferSampler, frame.projection, receiver + viewNormal * 0.028,
          reflect(normalize(receiver), viewNormal), frame.cameraZNearZFar.y,
          70.0, 0.48, 20, material.roughnessFactor);
        vec2 brdf = texture(g_brdfSampler, vec2(cosLo, material.roughnessFactor)).rg;
        float confidence = reflection.a * screenWeight;
        vec3 resolved = ResolveScreenSpaceReflection(specularFallback,
          vec4(reflection.rgb * (F0 * brdf.x + brdf.y) * confidence, confidence));
        ambientLighting += resolved - specularFallback;
      }
  #endif
  #ifdef SHEEN
      const float sheenAlbedoScale = ResolveSheenAlbedoScaling(
        cosLo, material.sheenRoughnessFactor, material.sheenColorFactor.rgb);
      specularFallback *= sheenAlbedoScale;
      ambientLighting = SheenAmbientLighting(
        material.sheenRoughnessFactor,
        material.sheenColorFactor.rgb,
        Lr,
        vin.worldPosition,
        cosLo,
        material.occlusionStrength, environmentVisibility) +
        ambientLighting * sheenAlbedoScale;
  #endif
  #ifdef CLEAR_COAT
      specularFallback *= 1.0 - clearcoatViewLayerWeight;
      ambientLighting = mix(
        ambientLighting,
        ClearCoatAmbientLighting(
          material.clearcoatRoughnessFactor,
          LrCC,
          vin.worldPosition,
          cosLoCC,
          material.occlusionStrength, environmentVisibility),
        clearcoatViewLayerWeight);
  #endif
    }
    outColor.xyz += ambientLighting;
    
    if(bEvaluateDirectLighting)
    {
      for(uint i = 0u; i < lightList.count; ++i)
      {
        const uint index = ResolveForwardLightIndex(lightList, i);
        if(index == uint(-1) ||
            index >= uint(light.instance.length()) ||
            light.instance[index].type == INVALID_LIGHT_TYPE)
        {
            continue;
        }

        const LightData lightData = light.instance[index];
        const ForwardLightSample lightSample = ResolveForwardLightSample(
          lightData,
          index,
          vin.worldPosition,
          geometricNormal);
        vec3 directLighting = CalculateLighting(
          lightData,
          lightSample,
          material,
          forwardMaterial,
          -viewDirection,
          cosLo,
          normal,
          vin.worldPosition);
  #ifdef SHEEN
        float sheenAlbedoScaling = 1.0;
        directLighting = SheenLighting(
          lightSample,
          material.sheenRoughnessFactor,
          material.sheenColorFactor.rgb,
          -viewDirection,
          cosLo,
          normal,
          sheenAlbedoScaling) +
          directLighting * sheenAlbedoScaling;
  #endif
  #ifdef CLEAR_COAT
        float clearcoatDirectLayerWeight = 0.0;
        directLighting = mix(
          directLighting,
          ClearCoatLighting(
            lightSample,
            material.clearcoatFactor,
            material.clearcoatRoughnessFactor,
            -viewDirection,
            cosLoCC,
            clearcoatNormal,
            clearcoatDirectLayerWeight),
          clearcoatDirectLayerWeight);
  #endif
        outColor.xyz += directLighting;
      }
    }

  #ifdef TRANSMISSION
    if(bEvaluateIndirectMaterialLighting)
    {
      float dielectricFresnel =
      (material.indexOfRefraction - 1.0) /
      (material.indexOfRefraction + 1.0);
    vec3 dielectricF0 = vec3(dielectricFresnel * dielectricFresnel);
    vec2 transmissionBrdf = texture(
      g_brdfSampler,
      clamp(vec2(cosLo, material.roughnessFactor), vec2(0.0), vec2(1.0))).rg;
    vec3 transmissionFresnel = clamp(
      dielectricF0 * transmissionBrdf.x + transmissionBrdf.y,
      vec3(0.0),
      vec3(1.0));
    vec3 refractionNormal = normal;
    vec3 refractionDirection = GetRefractionDirection(
      refractionNormal,
      -viewDirection,
      material.indexOfRefraction);
    vec3 transmissionRay = GetVolumeTransmissionRay(
      refractionDirection,
      material.thicknessFactor,
      vin.modelScale);
    float canTransmit = step(Epsilon, dot(
      refractionDirection,
      refractionDirection));
    vec4 exitClip = frame.projection * frame.view * vec4(vin.worldPosition + transmissionRay, 1.0);
    vec2 transmissionUv = viewportUv;
    float transmissionUvWeight = 0.0;
    if(exitClip.w > Epsilon)
    {
      vec2 exitNdc = exitClip.xy / exitClip.w;
      vec2 exitUv = vec2(
        exitNdc.x * 0.5 + 0.5,
        0.5 - exitNdc.y * 0.5);
      float exitEdgeDistance = min(
        min(exitUv.x, 1.0 - exitUv.x),
        min(exitUv.y, 1.0 - exitUv.y));
      transmissionUvWeight = smoothstep(0.0, 0.025, exitEdgeDistance);
      transmissionUv = clamp(exitUv, vec2(0.0), vec2(1.0));
    }

    float transmissionDistance = length(transmissionRay);
    vec3 volumeAttenuation = GetVolumeAttenuation(
      transmissionDistance,
      material.attenuationColor.rgb,
      material.attenuationDistance);

    float transmissionRoughness = ApplyIorToRoughness(
      material.roughnessFactor,
      material.indexOfRefraction);
    int transmissionMipCount = textureQueryLevels(g_transmissionFramebufferSampler);
    float transmissionFramebufferWidth = float(max(
      textureSize(g_transmissionFramebufferSampler, 0).x,
      1));
    float transmissionLod = clamp(
      log2(transmissionFramebufferWidth) * transmissionRoughness,
      0.0,
      float(max(transmissionMipCount - 1, 0)));
    vec3 framebufferRadiance = textureLod(
      g_transmissionFramebufferSampler,
      transmissionUv,
      transmissionLod).rgb;
    vec3 environmentDirection = mix(
      -viewDirection,
      refractionDirection,
      canTransmit);
    vec3 environmentRadiance = SampleForwardEnvironment(g_envCubemap, g_localEnvCubemap,
      vin.worldPosition, environmentDirection, transmissionRoughness, cosLo, 1.0, 1.0);
    vec3 transmittedColor = mix(
      environmentRadiance,
      framebufferRadiance,
      transmissionUvWeight);
    transmittedColor *= material.baseColorFactor.rgb * volumeAttenuation;
    float dielectricTransmission = material.transmissionFactor *
      (1.0 - clamp(material.metallicFactor, 0.0, 1.0)) *
      canTransmit;
    vec3 transmittedLighting = transmittedColor *
      (vec3(1.0) - transmissionFresnel) *
      dielectricTransmission;
  #ifdef SHEEN
    transmittedLighting *= ResolveSheenAlbedoScaling(
      cosLo,
      material.sheenRoughnessFactor,
      material.sheenColorFactor.rgb);
  #endif
  #ifdef CLEAR_COAT
    transmittedLighting *= 1.0 - clearcoatViewLayerWeight;
  #endif
    outColor.xyz += transmittedLighting;
    }
  #endif

    outColor.a = material.baseColorFactor.a;
  #ifdef SSLR_SURFACE
    vec3 reflectionFresnel = FresnelSchlick(F0, cosLo);
    float reflectionWeight = max(max(reflectionFresnel.r, reflectionFresnel.g), reflectionFresnel.b);
    #ifdef SHEEN
    reflectionWeight *= ResolveSheenAlbedoScaling(
      cosLo, material.sheenRoughnessFactor, material.sheenColorFactor.rgb);
    #endif
    #ifdef CLEAR_COAT
    reflectionWeight *= 1.0 - clearcoatViewLayerWeight;
    #endif
    reflectionWeight = bEvaluateIndirectMaterialLighting ?
      clamp(reflectionWeight * material.occlusionStrength, 0.0, 1.0) : 0.0;
    outReflectionSurface = vec4(EncodeSslrNormal(normalize(mat3(frame.view) * normal)),
      material.roughnessFactor, reflectionWeight);
    outReflectionFallback = vec4(specularFallback, 0.0);
  #endif
  #ifdef MOTIONS
    WriteMotionFragment(outColor.a);
  #endif
  #endif
  }
