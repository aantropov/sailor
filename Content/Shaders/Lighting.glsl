const float EVSM_C1 = 40.0f;
const float EVSM_C2 = 40.0f;
const float EVSM_RECEIVER_LIGHT_OFFSET = 0.005f;
const float EVSM_RECEIVER_NORMAL_OFFSET = 0.02f;
const float PCF_DEPTH_QUANTIZATION = 1.0f / 65535.0f;
const uint SHADOW_TYPE_NONE = 0u;
const uint SHADOW_TYPE_PCF = 1u;
const uint SHADOW_TYPE_EVSM = 2u;
const uint INVALID_SHADOW_MAP_INDEX = 0xFFFFFFFFu;
const uint SOFT_SHADOW_MAP_BIT = 0x80000000u;
const uint SHADOW_MAP_INDEX_MASK = 0x7FFFFFFFu;
const uint HARD_DIRECTIONAL_PCF_BIT = 0x80000000u;

uint DecodeDirectionalCascadeCount(uint packedCount)
{
  return packedCount & ~HARD_DIRECTIONAL_PCF_BIT;
}

bool UsesHardDirectionalPcf(uint packedCount)
{
  return (packedCount & HARD_DIRECTIONAL_PCF_BIT) != 0u;
}

uint GetDirectionalCascadeShadowType(uint lightShadowType, int cascadeLayer)
{
  if (lightShadowType == SHADOW_TYPE_NONE)
  {
    return SHADOW_TYPE_NONE;
  }

  // The renderer stores the near cascade using the light's requested mode,
  // while all wider cascades use depth-only PCF maps. Sampling a PCF map as
  // EVSM moments produces a dark band during the cross-cascade blend.
  return cascadeLayer == 0 ? lightShadowType : SHADOW_TYPE_PCF;
}

layout(std430)
struct LightData
{
  uint type;
  uint shadowType;
  uint activeCascadeCount;
  float shadowBias;
  vec3 worldPosition;
  float shadowDistance;
  vec3 direction;
  float shadowDetailDistance;
  vec3 intensity;
  vec2 cutOff;
  vec3 bounds;
};

const uint INVALID_LIGHT_TYPE = 0xFFFFFFFFu;
const uint LIGHT_TILE_OVERFLOW_BIT = 0x80000000u;
const uint LIGHT_TILE_COUNT_MASK = 0x7FFFFFFFu;

layout(std430)
struct LightsGrid
{
  uint offset;
  uint num;
}; 

uint GetLightTileIndex(vec2 fragmentPosition, ivec2 viewportSize)
{
  const ivec2 safeViewportSize = max(viewportSize, ivec2(1));
  const ivec2 numTiles =
    (safeViewportSize + ivec2(LIGHTS_CULLING_TILE_SIZE - 1)) /
    LIGHTS_CULLING_TILE_SIZE;
  const ivec2 tileId = clamp(
    ivec2(fragmentPosition) / LIGHTS_CULLING_TILE_SIZE,
    ivec2(0),
    numTiles - ivec2(1));
  return uint(tileId.y * numTiles.x + tileId.x);
}

float CalculateLocalLightRangeAttenuation(LightData light, float distanceToLight)
{
  const float safeRadius = max(light.bounds.x, 0.00001f);
  const float normalizedDistance = clamp(distanceToLight / safeRadius, 0.0f, 1.0f);
  const float minimumDistance = 0.01f;
  const float safeDistance = max(distanceToLight, minimumDistance);
  const float inverseSquareFalloff = 1.0f / (safeDistance * safeDistance);

  // Radius is a culling range in world metres, not a brightness parameter.
  // This is the KHR_lights_punctual range window: inverse-square falloff is
  // preserved near the source and reaches zero with a continuous derivative.
  const float normalizedDistanceSquared =
    normalizedDistance * normalizedDistance;
  const float rangeBase = clamp(
    1.0f - normalizedDistanceSquared * normalizedDistanceSquared,
    0.0f,
    1.0f);
  const float rangeWindow = rangeBase * rangeBase;
  return inverseSquareFalloff * rangeWindow;
}

float CalculateSpotLightAngularAttenuation(
  LightData light,
  vec3 surfaceToLightDirection)
{
  const float coneRange = max(light.cutOff.x - light.cutOff.y, 0.00001f);
  const float actualCosine = dot(
    surfaceToLightDirection,
    normalize(-light.direction));
  const float angularBase = clamp(
    (actualCosine - light.cutOff.y) / coneRange,
    0.0f,
    1.0f);
  return angularBase * angularBase;
}

vec3 CalculateLambertDiffuseBRDF(vec3 diffuseWeight, vec3 albedo)
{
  return diffuseWeight * albedo / PI;
}

vec3 NormalizeOrFallback(vec3 value, vec3 fallback)
{
  const float lengthSquared = dot(value, value);
  return lengthSquared > 1e-12 ?
    value * inversesqrt(lengthSquared) :
    fallback;
}

// Interpolate one tangent and its UV orientation on the mobile path. Rebuild
// the bitangent after interpolation, including the two-sided normal flip.
#if defined(SAILOR_IOS) && defined(SAILOR_MOBILE_TANGENTS)
  #define FORWARD_TANGENT_FRAME vec4
  #define PACKED_FORWARD_TANGENTS
#else
  #define FORWARD_TANGENT_FRAME mat3
#endif

#ifdef FRAGMENT
void ResolveFragmentSurfaceGeometry(
  vec3 worldPosition,
  vec3 surfaceToCamera,
  vec3 interpolatedNormal,
  FORWARD_TANGENT_FRAME interpolatedTangentBasis,
  out vec3 geometricNormal,
  out vec3 vertexNormal,
  out mat3 tangentBasis)
{
  const vec3 derivativeNormal = cross(
    dFdx(worldPosition),
    dFdy(worldPosition));
  const float derivativeLengthSquared = dot(
    derivativeNormal,
    derivativeNormal);
  const vec3 interpolatedNormalFallback = NormalizeOrFallback(
    interpolatedNormal,
    vec3(0.0, 1.0, 0.0));
  geometricNormal = derivativeLengthSquared > 1e-12 ?
    derivativeNormal * inversesqrt(derivativeLengthSquared) :
    interpolatedNormalFallback;
  if(dot(geometricNormal, surfaceToCamera) < 0.0)
  {
    geometricNormal *= -1.0;
  }
  vertexNormal = NormalizeOrFallback(
    interpolatedNormal,
    geometricNormal);
#ifdef PACKED_FORWARD_TANGENTS
  vec3 tangent = interpolatedTangentBasis.xyz;
  const float handedness = interpolatedTangentBasis.w < 0.0 ? -1.0 : 1.0;
#else
  tangentBasis = interpolatedTangentBasis;
#endif
  if(dot(vertexNormal, geometricNormal) < 0.0)
  {
    vertexNormal *= -1.0;
#ifndef PACKED_FORWARD_TANGENTS
    tangentBasis[1] *= -1.0;
#endif
  }

#ifdef PACKED_FORWARD_TANGENTS
  tangent -= vertexNormal * dot(vertexNormal, tangent);
#else
  vec3 tangent = tangentBasis[0] -
    vertexNormal * dot(vertexNormal, tangentBasis[0]);
#endif
  const float tangentLengthSquared = dot(tangent, tangent);
  if(tangentLengthSquared <= 1e-12)
  {
    const vec3 fallbackAxis = abs(vertexNormal.y) < 0.999
      ? vec3(0.0, 1.0, 0.0)
      : vec3(1.0, 0.0, 0.0);
    tangent = cross(fallbackAxis, vertexNormal);
  }
  tangent = normalize(tangent);
  const vec3 canonicalBitangent = normalize(cross(vertexNormal, tangent));
#ifndef PACKED_FORWARD_TANGENTS
  const float handedness = dot(
    canonicalBitangent,
    tangentBasis[1]) < 0.0 ? -1.0 : 1.0;
#endif
  tangentBasis = mat3(
    tangent,
    canonicalBitangent * handedness,
    vertexNormal);
}

vec3 KeepShadingNormalOnGeometricSurface(
  vec3 shadingNormal,
  vec3 geometricNormal)
{
  const float geometricCosine = dot(shadingNormal, geometricNormal);
  return normalize(shadingNormal -
    2.0 * min(geometricCosine, 0.0) * geometricNormal);
}
#endif

// Importance sample GGX normal distribution function for a fixed roughness value.
// This returns normalized half-vector between Li & Lo.
// For derivation see: http://blog.tobias-franke.eu/2014/03/30/notes_on_importance_sampling.html
vec3 SampleGGX(float u1, float u2, float roughness)
{
  float alpha = max(roughness * roughness, 0.001);

  float cosTheta = sqrt((1.0 - u2) / (1.0 + (alpha*alpha - 1.0) * u2));
  float sinTheta = sqrt(max(1.0 - cosTheta*cosTheta, 0.0)); // Trig. identity
  float phi = TwoPI * u1;

  // Convert to Cartesian upon return.
  return vec3(sinTheta * cos(phi), sinTheta * sin(phi), cosTheta);
}

// Importance sample the Charlie distribution used by KHR_materials_sheen.
vec3 SampleCharlie(float u1, float u2, float roughness)
{
  const float alpha = max(roughness * roughness, 0.000001);
  const float sinTheta = pow(
    clamp(u2, 0.000001, 0.999999),
    alpha / (2.0 * alpha + 1.0));
  const float cosTheta = sqrt(max(1.0 - sinTheta * sinTheta, 0.0));
  const float phi = TwoPI * u1;
  return vec3(
    sinTheta * cos(phi),
    sinTheta * sin(phi),
    cosTheta);
}

// GGX/Towbridge-Reitz normal distribution function.
// Uses Disney's reparametrization of alpha = roughness^2.
float NdfGGX(float cosLh, float roughness)
{
  float alpha   = max(roughness * roughness, 0.001);
  float alphaSq = alpha * alpha;

  float denom = (cosLh * cosLh) * (alphaSq - 1.0) + 1.0;
  return alphaSq / max(PI * denom * denom, 1e-7);
}

// Height-correlated Smith masking-shadowing for isotropic GGX.
float GeometrySmithGGXCorrelated(float cosLi, float cosLo, float roughness)
{
  const float nDotL = clamp(cosLi, 0.0, 1.0);
  const float nDotV = clamp(cosLo, 0.0, 1.0);
  if(nDotL <= 0.0 || nDotV <= 0.0)
  {
    return 0.0;
  }

  const float alpha = max(roughness * roughness, 0.001);
  const float alphaSq = alpha * alpha;
  const float lambdaV = nDotL * sqrt(
    nDotV * nDotV * (1.0 - alphaSq) + alphaSq);
  const float lambdaL = nDotV * sqrt(
    nDotL * nDotL * (1.0 - alphaSq) + alphaSq);
  return 2.0 * nDotL * nDotV /
    max(lambdaV + lambdaL, 1e-7);
}

// Charlie microfacet normal distribution function used for cloth-like sheen.
float NdfCharlie(float cosLh, float roughness)
{
  const float alpha = max(roughness * roughness, 0.000001);
  float invAlpha = 1.0 / alpha;
  float cos2h = cosLh * cosLh;
  float sin2h = max(1.0 - cos2h, 0.0);
  return (2.0 + invAlpha) * pow(sin2h, 0.5 * invAlpha) / (2.0 * PI);
}

// Compatibility with project shaders using the original two-argument sheen term.
float GeometryNeubelt(float cosLi, float cosLo)
{
  return 1.0 / max(4.0 * (cosLi + cosLo - cosLi * cosLo), 0.000001);
}

float LambdaSheenNumericHelper(float cosine, float alpha)
{
  const float oneMinusAlphaSquared =
    (1.0 - alpha) * (1.0 - alpha);
  const float a = mix(21.5473, 25.3245, oneMinusAlphaSquared);
  const float b = mix(3.82987, 3.32435, oneMinusAlphaSquared);
  const float c = mix(0.19823, 0.16801, oneMinusAlphaSquared);
  const float d = mix(-1.97760, -1.27393, oneMinusAlphaSquared);
  const float e = mix(-4.32054, -4.85967, oneMinusAlphaSquared);
  const float x = clamp(cosine, 0.0, 1.0);
  return a / (1.0 + b * pow(x, c)) + d * x + e;
}

float LambdaSheen(float cosine, float alpha)
{
  const float x = clamp(abs(cosine), 0.0, 1.0);
  return x < 0.5 ?
    exp(LambdaSheenNumericHelper(x, alpha)) :
    exp(
      2.0 * LambdaSheenNumericHelper(0.5, alpha) -
      LambdaSheenNumericHelper(1.0 - x, alpha));
}

// Charlie masking-shadowing visibility fitted to the production sheen model.
float VisibilitySheen(float cosLi, float cosLo, float roughness)
{
  const float clampedCosLi = clamp(cosLi, 0.0, 1.0);
  const float clampedCosLo = clamp(cosLo, 0.0, 1.0);
  if(clampedCosLi <= 0.0 || clampedCosLo <= 0.0)
  {
    return 0.0;
  }

  const float alpha = max(roughness * roughness, 0.000001);
  const float denominator =
    (1.0 +
      LambdaSheen(clampedCosLo, alpha) +
      LambdaSheen(clampedCosLi, alpha)) *
    4.0 * clampedCosLo * clampedCosLi;
  return 1.0 / max(denominator, 1e-7);
}

// Schlick's approximation of the Fresnel factor.
vec3 FresnelSchlick(vec3 F0, float cosTheta)
{
  const vec3 clampedF0 = clamp(F0, vec3(0.0), vec3(1.0));
  const float clampedCosine = clamp(cosTheta, 0.0, 1.0);
  return clampedF0 + (vec3(1.0) - clampedF0) *
    pow(1.0 - clampedCosine, 5.0);
}

float FresnelDielectric(float cosTheta, float fromIor, float toIor)
{
  const float etaI = max(fromIor, 0.0001);
  const float etaT = max(toIor, 0.0001);
  if(abs(etaI - etaT) <= 0.0001)
  {
    return 0.0;
  }
  // KHR_materials_ior uses zero as the specular-glossiness compatibility
  // value. The importer represents its effective infinite IOR with 1e6.
  if(etaI >= 100000.0 || etaT >= 100000.0)
  {
    return 1.0;
  }

  const float cosThetaI = clamp(abs(cosTheta), 0.0, 1.0);
  const float sinThetaISquared = max(
    0.0,
    1.0 - cosThetaI * cosThetaI);
  const float eta = etaI / etaT;
  const float sinThetaTSquared =
    eta * eta * sinThetaISquared;
  if(sinThetaTSquared >= 1.0)
  {
    return 1.0;
  }

  const float cosThetaT = sqrt(max(
    0.0,
    1.0 - sinThetaTSquared));
  const float parallelNumerator =
    etaT * cosThetaI - etaI * cosThetaT;
  const float parallelDenominator =
    etaT * cosThetaI + etaI * cosThetaT;
  const float perpendicularNumerator =
    etaI * cosThetaI - etaT * cosThetaT;
  const float perpendicularDenominator =
    etaI * cosThetaI + etaT * cosThetaT;
  const float parallel = abs(parallelDenominator) > 0.0001 ?
    parallelNumerator / parallelDenominator : 1.0;
  const float perpendicular = abs(perpendicularDenominator) > 0.0001 ?
    perpendicularNumerator / perpendicularDenominator : 1.0;
  return clamp(
    0.5 * (parallel * parallel + perpendicular * perpendicular),
    0.0,
    1.0);
}

vec3 FresnelSchlickRoughness(float cosTheta, vec3 F0, float roughness)
{
    const vec3 clampedF0 = clamp(F0, vec3(0.0), vec3(1.0));
    const float clampedRoughness = clamp(roughness, 0.0, 1.0);
    return clampedF0 +
      (max(vec3(1.0 - clampedRoughness), clampedF0) - clampedF0) *
      pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
} 

// Screen-space ambient occlusion describes the visibility of indirect light.
// Diffuse IBL can use the visibility directly, while glossy reflections need
// a view- and roughness-dependent approximation to avoid over-darkening.
float CalculateSpecularOcclusion(float ambientOcclusion, float cosLo, float roughness)
{
  const float ao = clamp(ambientOcclusion, 0.0, 1.0);
  const float nDotV = clamp(cosLo, 0.0, 1.0);
  const float clampedRoughness = clamp(roughness, 0.0, 1.0);
  const float exponent = exp2(-16.0 * clampedRoughness - 1.0);
  return clamp(pow(nDotV + ao, exponent) - 1.0 + ao, 0.0, 1.0);
}

float CalculateSpecularEnvironmentLod(int mipLevelCount, float roughness)
{
  const int maximumMipLevel = max(mipLevelCount - 1, 0);
  return clamp(roughness, 0.0, 1.0) * float(maximumMipLevel);
}

vec4 GaussianBlur_Evsm(sampler2D textureSampler, vec2 uv, vec2 texelSize, ivec2 radius)
{
  const int stepCount = 12;
  
  const float weights[stepCount][stepCount] = {
    { 0.5, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    { 0.281088, 0.218912, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    { 0.197159, 0.176426, 0.126415, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    { 0.152068, 0.142855, 0.118431, 0.0866459, 0, 0, 0, 0, 0, 0, 0, 0},
    { 0.123827, 0.118971, 0.105518, 0.0863909, 0.0652929, 0, 0, 0, 0, 0, 0, 0},
    { 0.104454, 0.101593, 0.0934699, 0.0813492, 0.0669741, 0.0521595, 0, 0, 0, 0, 0, 0},
    { 0.0903332, 0.0885083, 0.083252, 0.0751759, 0.0651684, 0.0542336, 0.0433285, 0, 0, 0, 0, 0},
    { 0.07958, 0.0783462, 0.0747585, 0.0691403, 0.061977, 0.0538465, 0.0453433, 0.0370081, 0, 0, 0, 0},
    { 0.0711171, 0.0702445, 0.0676904, 0.0636383, 0.0583697, 0.0522315, 0.0455989, 0.0388376, 0.0322721, 0, 0, 0},
    { 0.0642825, 0.0636429, 0.0617619, 0.0587498, 0.0547779, 0.0500633, 0.0448484, 0.0393811, 0.0338957, 0.0285966, 0, 0},
    { 0.0586472, 0.0581645, 0.0567402, 0.0544433, 0.0513831, 0.0476999, 0.0435548, 0.039118, 0.0345572, 0.0300277, 0.0256641, 0},
    { 0.0539209, 0.0535478, 0.0524437, 0.050654, 0.0482506, 0.0453272, 0.0419936, 0.0383686, 0.034573, 0.0307232, 0.0269255, 0.0232718}};

    // A zero-radius lobe uses the one-tap identity filter.
    const uint blurRadius1 = uint(clamp(radius.x, 1, stepCount));
    const uint blurRadius2 = uint(clamp(radius.y, 1, stepCount));
    const uint blurRadius = max(blurRadius1, blurRadius2);

    vec4 pixelSum = vec4(0.0f);
  
    for(int i = 0; i < blurRadius; i++)
    {  
        vec2 texCoordOffset = i * texelSize;
        vec4 umbra = vec4(0.0f);
        vec4 penumbra = vec4(0.0f);
        
        if(i < blurRadius1)
        {
            umbra.zw = texture(textureSampler, uv + texCoordOffset).zw + texture(textureSampler, uv - texCoordOffset).zw;
            pixelSum += umbra * weights[blurRadius1-1][i];
        }
        
        if(i < blurRadius2)
        {
            penumbra.xy = texture(textureSampler, uv + texCoordOffset).xy + texture(textureSampler, uv - texCoordOffset).xy;
            pixelSum += penumbra * weights[blurRadius2-1][i];
        }
    }

    return pixelSum;
}

vec4 GaussianBlur(sampler2D textureSampler, vec2 uv, vec2 texelSize, uint radius)
{
  const int stepCount = 12;
  
  const float weights[stepCount][stepCount] = {
    { 0.5, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    { 0.281088, 0.218912, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    { 0.197159, 0.176426, 0.126415, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    { 0.152068, 0.142855, 0.118431, 0.0866459, 0, 0, 0, 0, 0, 0, 0, 0},
    { 0.123827, 0.118971, 0.105518, 0.0863909, 0.0652929, 0, 0, 0, 0, 0, 0, 0},
    { 0.104454, 0.101593, 0.0934699, 0.0813492, 0.0669741, 0.0521595, 0, 0, 0, 0, 0, 0},
    { 0.0903332, 0.0885083, 0.083252, 0.0751759, 0.0651684, 0.0542336, 0.0433285, 0, 0, 0, 0, 0},
    { 0.07958, 0.0783462, 0.0747585, 0.0691403, 0.061977, 0.0538465, 0.0453433, 0.0370081, 0, 0, 0, 0},
    { 0.0711171, 0.0702445, 0.0676904, 0.0636383, 0.0583697, 0.0522315, 0.0455989, 0.0388376, 0.0322721, 0, 0, 0},
    { 0.0642825, 0.0636429, 0.0617619, 0.0587498, 0.0547779, 0.0500633, 0.0448484, 0.0393811, 0.0338957, 0.0285966, 0, 0},
    { 0.0586472, 0.0581645, 0.0567402, 0.0544433, 0.0513831, 0.0476999, 0.0435548, 0.039118, 0.0345572, 0.0300277, 0.0256641, 0},
    { 0.0539209, 0.0535478, 0.0524437, 0.050654, 0.0482506, 0.0453272, 0.0419936, 0.0383686, 0.034573, 0.0307232, 0.0269255, 0.0232718}};

    const uint blurRadius = min(radius, stepCount);

    vec4 pixelSum = vec4(0.0f);
  
    for(int i = 0; i < blurRadius; i++)
    {  
        vec2 texCoordOffset = i * texelSize;
        vec4 color = texture(textureSampler, uv + texCoordOffset) + texture(textureSampler, uv - texCoordOffset);
        pixelSum += color * weights[blurRadius-1][i];
    }

    return pixelSum;
}

float LuminanceCzm(vec3 rgb)
{
    // Algorithm from Chapter 10 of Graphics Shaders.
    const vec3 w = vec3(0.2125, 0.7154, 0.0721);
    return dot(rgb, w);
}

#ifdef SAILOR_WEBGPU
// WebGPU uses separate views of the native cascades. The local shadow tiles
// keep the engine's atlas and page indices.
layout(set = 1, binding = 26) uniform sampler2D webCascade1;
layout(set = 1, binding = 27) uniform sampler2D webCascade2;
layout(set = 1, binding = 28) uniform sampler2D webCascade3;
layout(set = 1, binding = 29) uniform sampler2DArray webLocalShadows;
int webCascade;
int webLocalPage;

float WebShadowDepth(sampler2D first, ivec2 texel)
{
  switch (webCascade)
  {
    case 1: return texelFetch(webCascade1, texel, 0).r;
    case 2: return texelFetch(webCascade2, texel, 0).r;
    case 3: return texelFetch(webCascade3, texel, 0).r;
  }
  return texelFetch(first, texel, 0).r;
}

ivec2 WebCascadeSize(sampler2D first)
{
  switch (webCascade)
  {
    case 1: return textureSize(webCascade1, 0);
    case 2: return textureSize(webCascade2, 0);
    case 3: return textureSize(webCascade3, 0);
  }
  return textureSize(first, 0);
}
#endif

float SampleDirectionalShadowDepth(
  sampler2D shadowMap,
  vec2 sampleUv,
  vec2 receiverUv,
  float receiverDepth,
  vec2 receiverDepthGradient,
  ivec2 mapSize,
  vec2 texelSize)
{
  const ivec2 texel = ivec2(floor(sampleUv * vec2(mapSize)));
  if(any(lessThan(texel, ivec2(0))) || any(greaterThanEqual(texel, mapSize)))
  {
    return 1.0f;
  }
  const vec2 texelCenterUv = (vec2(texel) + 0.5f) * texelSize;
  const float depthAtTexel = receiverDepth +
    dot(receiverDepthGradient, texelCenterUv - receiverUv);
#ifdef SAILOR_WEBGPU
  const float shadowDepth = WebShadowDepth(shadowMap, texel);
#else
  const float shadowDepth = texelFetch(shadowMap, texel, 0).r;
#endif
  return shadowDepth == 0.0f || depthAtTexel > shadowDepth ? 1.0f : 0.0f;
}

float FilterDirectionalShadowDepth(
  sampler2D shadowMap,
  vec2 sampleUv,
  vec2 receiverUv,
  float receiverDepth,
  vec2 receiverDepthGradient,
  ivec2 mapSize,
  vec2 texelSize)
{
  // Filter comparison results, never stored depths. Point comparisons give a
  // discontinuous PCF kernel when the receiver moves across a shadow texel.
  const vec2 position = sampleUv * vec2(mapSize) - 0.5f;
  const vec2 base = floor(position);
  const vec2 weight = fract(position);
  const vec2 uv = (base + 0.5f) * texelSize;
  const float bottomLeft = SampleDirectionalShadowDepth(shadowMap,
    uv, receiverUv, receiverDepth, receiverDepthGradient, mapSize, texelSize);
  const float bottomRight = SampleDirectionalShadowDepth(shadowMap,
    uv + vec2(texelSize.x, 0.0f), receiverUv, receiverDepth, receiverDepthGradient, mapSize, texelSize);
  const float topLeft = SampleDirectionalShadowDepth(shadowMap,
    uv + vec2(0.0f, texelSize.y), receiverUv, receiverDepth, receiverDepthGradient, mapSize, texelSize);
  const float topRight = SampleDirectionalShadowDepth(shadowMap,
    uv + texelSize, receiverUv, receiverDepth, receiverDepthGradient, mapSize, texelSize);
  return mix(mix(bottomLeft, bottomRight, weight.x),
    mix(topLeft, topRight, weight.x), weight.y);
}

float ManualPCF(
  sampler2D shadowMap,
  vec3 projCoords,
  float currentDepth,
  vec2 receiverDepthGradient,
  bool hardFilter)
{
   float shadow = 0.0;
#ifdef SAILOR_WEBGPU
   const ivec2 mapSize = WebCascadeSize(shadowMap);
#else
   const ivec2 mapSize = textureSize(shadowMap, 0);
#endif
   const vec2 texelSize = 1.0 / vec2(mapSize);
   if(hardFilter)
   {
     return SampleDirectionalShadowDepth(shadowMap, projCoords.xy, projCoords.xy,
       currentDepth, receiverDepthGradient, mapSize, texelSize);
   }
#if defined(SAILOR_IOS)
   // Four rotated bilinear footprints keep the sun penumbra smooth at mobile fill rates.
   const int samples = 4;
   const float radius = 1.0;
   const vec2 poissonDisk[4] = vec2[](
       vec2(-0.875, -0.375), vec2(0.375, -0.875),
       vec2(0.875, 0.375), vec2(-0.375, 0.875)
   );
#else
   int samples = 16; // Number of samples
   float radius = 2.0; // Radius of the kernel

   // Poisson disk sampling pattern
   vec2 poissonDisk[16] = vec2[](
       vec2(-0.94201624, -0.39906216), vec2(0.94558609, -0.76890725), 
       vec2(-0.094184101, -0.92938870), vec2(0.34495938, 0.29387760), 
       vec2(-0.91588581, 0.45771432), vec2(-0.81544232, -0.87912464), 
       vec2(-0.38277543, 0.27676845), vec2(0.97484398, 0.75648379), 
       vec2(0.44323325, -0.97511554), vec2(0.53742981, -0.47373420), 
       vec2(-0.26496911, -0.41893023), vec2(0.79197514, 0.19090188), 
       vec2(-0.24188840, 0.99706507), vec2(-0.81409955, 0.91437590), 
       vec2(0.19984126, 0.78641367), vec2(0.14383161, -0.14100790)
   );
#endif

#ifndef SAILOR_WEBGPU
   // All sixteen bilinear footprints fit inside the same six-texel box.
   // Test it once. At the edge the scalar path treats outside taps as lit.
   const vec2 center = projCoords.xy * vec2(mapSize) - 0.5;
   if (all(greaterThanEqual(center, vec2(radius))) &&
       all(lessThan(center, vec2(mapSize) - (radius + 1.0))))
   {
     const vec2 slope = receiverDepthGradient * texelSize;
     const vec4 correction = vec4(0.0, slope.x, slope.y, slope.x + slope.y);
     for (int i = 0; i < samples; ++i)
     {
       const vec2 tap = center + poissonDisk[i] * radius;
       const vec2 base = floor(tap);
       const vec2 w = fract(tap);
       // Gather order is (01, 11, 10, 00). Compare before interpolation.
       const vec4 depths = textureGather(shadowMap, (base + 1.0) * texelSize, 0).wzxy;
       const vec4 plane = (currentDepth + dot(slope, base - center)) + correction;
       const vec4 lit = max(vec4(equal(depths, vec4(0.0))), vec4(greaterThan(plane, depths)));
       shadow += mix(mix(lit.x, lit.y, w.x), mix(lit.z, lit.w, w.x), w.y);
     }
     return shadow / float(samples);
   }
#endif
   for(int i = 0; i < samples; ++i)
   {
       const vec2 offset = poissonDisk[i] * radius * texelSize;
       const vec2 sampleUv = projCoords.xy + offset;
       shadow += FilterDirectionalShadowDepth(shadowMap, sampleUv, projCoords.xy,
         currentDepth, receiverDepthGradient, mapSize, texelSize);
   }

   shadow /= float(samples);
   
   return shadow;
}

uint SelectPointShadowFace(vec3 lightToReceiver)
{
  const vec3 axis = abs(lightToReceiver);
  if(axis.x >= axis.y && axis.x >= axis.z)
  {
    return lightToReceiver.x >= 0.0f ? 0u : 1u;
  }
  if(axis.y >= axis.z)
  {
    return lightToReceiver.y >= 0.0f ? 2u : 3u;
  }
  return lightToReceiver.z >= 0.0f ? 4u : 5u;
}

vec4 DecodeShadowAtlasRect(uint packedTile)
{
  const uint tileX = packedTile & 63u;
  const uint tileY = (packedTile >> 6u) & 63u;
  const uint tileCells = 1u << ((packedTile >> 12u) & 7u);
  return vec4(tileX, tileY, tileCells, tileCells) / 64.0f;
}

uint DecodeShadowAtlasIndex(uint packedTile)
{
  return packedTile >> 15u;
}

vec2 CalculateLocalShadowReceiverDepthGradient(
  mat4 lightMatrix,
  vec3 projectedPosition,
  vec3 surfaceNormal)
{
  const vec3 lightW = vec3(lightMatrix[0][3], lightMatrix[1][3], lightMatrix[2][3]);
  // Jacobian of perspective division. Its common 1/w scale cancels in the
  // inverse-transpose normal ratios, so this also handles translated lights.
  const vec3 lightX = vec3(lightMatrix[0][0], lightMatrix[1][0], lightMatrix[2][0]) -
    projectedPosition.x * lightW;
  const vec3 lightY = vec3(lightMatrix[0][1], lightMatrix[1][1], lightMatrix[2][1]) -
    projectedPosition.y * lightW;
  const vec3 lightZ = vec3(lightMatrix[0][2], lightMatrix[1][2], lightMatrix[2][2]) -
    projectedPosition.z * lightW;
  const vec3 normal = NormalizeOrFallback(surfaceNormal, vec3(0.0f, 1.0f, 0.0f));
  const vec3 depthAxis = cross(lightX, lightY);
  const float depthAxisLength = length(depthAxis);
  const float planeDepth = dot(depthAxis, normal);
  if(depthAxisLength <= 1e-12f || abs(planeDepth) < 0.001f * depthAxisLength)
  {
    return vec2(0.0f);
  }

  const vec2 planeXY = vec2(
    dot(cross(lightY, lightZ), normal),
    dot(cross(lightZ, lightX), normal));
  return vec2(-2.0f, 2.0f) * planeXY / planeDepth;
}

float SampleLocalShadowReceiverPlane(
  sampler2D shadowMap,
  vec2 sampleUv,
  vec2 receiverUv,
  float receiverDepth,
  vec2 receiverDepthGradient)
{
#ifdef SAILOR_WEBGPU
  const ivec2 mapSize = textureSize(webLocalShadows, 0).xy;
#else
  const ivec2 mapSize = textureSize(shadowMap, 0);
#endif
  const ivec2 texel = clamp(ivec2(floor(sampleUv * vec2(mapSize))),
    ivec2(0), mapSize - ivec2(1));
  const vec2 texelCenterUv = (vec2(texel) + 0.5f) / vec2(mapSize);
  const float depthAtTexel = receiverDepth +
    dot(receiverDepthGradient, texelCenterUv - receiverUv);
#ifdef SAILOR_WEBGPU
  const float shadowDepth = texelFetch(webLocalShadows, ivec3(texel, webLocalPage), 0).r;
#else
  const float shadowDepth = texelFetch(shadowMap, texel, 0).r;
#endif
  return shadowDepth == 0.0f || depthAtTexel > shadowDepth ? 1.0f : 0.0f;
}

float CalculateLocalPcfShadow(
  sampler2D shadowMap,
  mat4 lightMatrix,
  vec4 atlasRect,
  vec3 worldPosition,
  vec3 surfaceNormal,
  bool softShadow,
  float receiverBiasScale)
{
  const vec4 fragPosLightSpace = lightMatrix * vec4(worldPosition, 1.0f);
  if(fragPosLightSpace.w <= 0.0f)
  {
    return 1.0f;
  }
  vec3 projCoords = fragPosLightSpace.xyz / fragPosLightSpace.w;
  const vec2 tileDepthGradient = CalculateLocalShadowReceiverDepthGradient(
    lightMatrix, projCoords, surfaceNormal);
  projCoords.xy = projCoords.xy * 0.5f + 0.5f;
  projCoords.y = 1.0f - projCoords.y;
  if(any(lessThan(projCoords, vec3(0.0f))) ||
     any(greaterThan(projCoords, vec3(1.0f))))
  {
    return 1.0f;
  }

#ifdef SAILOR_WEBGPU
  const vec2 atlasTexelSize = 1.0f / textureSize(webLocalShadows, 0).xy;
#else
  const vec2 atlasTexelSize = 1.0f / textureSize(shadowMap, 0);
#endif
  const vec2 tileMin = atlasRect.xy + atlasTexelSize * 0.5f;
  const vec2 tileMax = atlasRect.xy + atlasRect.zw - atlasTexelSize * 0.5f;
  const vec2 atlasUv = clamp(
    atlasRect.xy + projCoords.xy * atlasRect.zw,
    tileMin,
    tileMax);
  const vec2 receiverUv = atlasRect.xy + projCoords.xy * atlasRect.zw;
  const vec2 receiverDepthGradient = tileDepthGradient / max(atlasRect.zw, atlasTexelSize);
  // The atlas stores R16_UNORM color depth. World-space offsets can disappear
  // after that quantization, and they displace shadows differently per triangle.
  const float depthQuantization = 1.0f / 65535.0f;
  const float receiverDepth = projCoords.z + receiverBiasScale * depthQuantization;
  if(softShadow)
  {
    // Reconstruct the visibility comparisons with a separable tent. Each
    // axis sums to two. At a texel boundary the departing tap fades to zero.
    const vec2 pixel = atlasUv / atlasTexelSize - 0.5f;
    const vec2 phase = fract(pixel);
    const vec2 origin = floor(pixel) + 0.5f;
    float lit = 0.0f;
    for(int y = -1; y <= 2; ++y)
    {
      for(int x = -1; x <= 2; ++x)
      {
        const vec2 offset = vec2(x, y);
        const vec2 weight = 1.0f - 0.5f * abs(offset - phase);
        const vec2 sampleUv = clamp((origin + offset) * atlasTexelSize, tileMin, tileMax);
        lit += weight.x * weight.y * SampleLocalShadowReceiverPlane(
          shadowMap, sampleUv, receiverUv, receiverDepth, receiverDepthGradient);
      }
    }
    return lit * 0.25f;
  }

  return SampleLocalShadowReceiverPlane(shadowMap, atlasUv, receiverUv,
    receiverDepth, receiverDepthGradient);
}


float GetActiveShadowCascadeLevel(int cascadeLayer, uint activeCascadeCount, float detailFraction)
{
  const uint safeCascadeCount = clamp(activeCascadeCount, 1u, uint(NUM_CSM_CASCADES));
  const int layer = clamp(cascadeLayer, 0, int(safeCascadeCount) - 1);
  const int levelIndex = NUM_CSM_CASCADES - int(safeCascadeCount) + layer;
  if(layer + 1 < int(safeCascadeCount) && detailFraction > 0.0 && detailFraction < 1.0)
  {
    return detailFraction * ShadowCascadeLevels[levelIndex + 1];
  }
  return ShadowCascadeLevels[levelIndex];
}

int SelectCascade(
  mat4 view,
  vec3 worldPosition,
  vec2 cameraZNearZFar,
  uint activeCascadeCount,
  float shadowDistance, float shadowDetailDistance)
{
  vec4 fragPosViewSpace = view * vec4(worldPosition, 1.0);
  float depthValue = abs(fragPosViewSpace.z / fragPosViewSpace.w);
  float shadowFarPlane = min(cameraZNearZFar.y, shadowDistance);
  float detailFraction = shadowDetailDistance / max(shadowFarPlane, 0.0001);
  const uint safeCascadeCount = clamp(activeCascadeCount, 1u, uint(NUM_CSM_CASCADES));
  
  int layer = int(safeCascadeCount);
  for (int i = 0; i < int(safeCascadeCount); ++i)
  {
      if (depthValue < shadowFarPlane *
        GetActiveShadowCascadeLevel(i, safeCascadeCount, detailFraction))
      {
          layer = i;
          break;
      }
  }

  return layer;
}

float CalculateCascadeBlend(
  mat4 view,
  vec3 worldPosition,
  vec2 cameraZNearZFar,
  int cascadeLayer,
  uint activeCascadeCount,
  float shadowDistance, float shadowDetailDistance)
{
  const uint safeCascadeCount = clamp(activeCascadeCount, 1u, uint(NUM_CSM_CASCADES));
  if(cascadeLayer < 0 || cascadeLayer >= int(safeCascadeCount) - 1)
  {
    return 0.0f;
  }

  vec4 fragPosViewSpace = view * vec4(worldPosition, 1.0f);
  float depthValue = abs(fragPosViewSpace.z / fragPosViewSpace.w);
  float shadowFarPlane = min(cameraZNearZFar.y, shadowDistance);
  float detailFraction = shadowDetailDistance / max(shadowFarPlane, 0.0001);
  float cascadeNear = cascadeLayer == 0 ?
    cameraZNearZFar.x :
    shadowFarPlane * GetActiveShadowCascadeLevel(
      cascadeLayer - 1, safeCascadeCount, detailFraction);
  float cascadeFar = shadowFarPlane * GetActiveShadowCascadeLevel(
    cascadeLayer, safeCascadeCount, detailFraction);
  float blendStart = cascadeFar -
    (cascadeFar - cascadeNear) * ShadowCascadeBlendFraction;
  return smoothstep(blendStart, cascadeFar, depthValue);
}

float CalculateShadowDistanceFade(
  mat4 view,
  vec3 worldPosition,
  vec2 cameraZNearZFar,
  int cascadeLayer,
  uint activeCascadeCount,
  float shadowDistance, float shadowDetailDistance)
{
  const uint safeCascadeCount = clamp(activeCascadeCount, 1u, uint(NUM_CSM_CASCADES));
  if(cascadeLayer != int(safeCascadeCount) - 1)
  {
    return 0.0f;
  }

  const vec4 fragPosViewSpace = view * vec4(worldPosition, 1.0f);
  const float depthValue = abs(fragPosViewSpace.z / fragPosViewSpace.w);
  const float shadowFarPlane = min(cameraZNearZFar.y, shadowDistance);
  float detailFraction = shadowDetailDistance / max(shadowFarPlane, 0.0001);
  const float cascadeNear = safeCascadeCount > 1u ?
    shadowFarPlane * GetActiveShadowCascadeLevel(
      int(safeCascadeCount) - 2, safeCascadeCount, detailFraction) :
    cameraZNearZFar.x;
  const float fadeStart = shadowFarPlane -
    (shadowFarPlane - cascadeNear) * ShadowCascadeBlendFraction;
  return smoothstep(fadeStart, shadowFarPlane, depthValue);
}
  
float Linstep(float minVal, float maxVal, float val) 
{
	return clamp((val - minVal) / (maxVal - minVal), 0.0, 1.0);
}

float GetActiveShadowCascadeLevel(int layer, uint count)
{
  return GetActiveShadowCascadeLevel(layer, count, 0.0);
}
int SelectCascade(mat4 view, vec3 p, vec2 planes, uint count, float distance)
{
  return SelectCascade(view, p, planes, count, distance, 0.0);
}
float CalculateCascadeBlend(mat4 view, vec3 p, vec2 planes, int layer, uint count, float distance)
{
  return CalculateCascadeBlend(view, p, planes, layer, count, distance, 0.0);
}
float CalculateShadowDistanceFade(mat4 view, vec3 p, vec2 planes, int layer, uint count, float distance)
{
  return CalculateShadowDistanceFade(view, p, planes, layer, count, distance, 0.0);
}

float ReduceLightBleed(float p_max, float amount) 
{
	return Linstep(amount, 1.0, p_max);
}

float Chebyshev(vec2 moments, float currentDepth, float minVariance, float linstep)
{
    float d = currentDepth - moments.x;
    
    if(d < 0)
    {
        return 1.0;
    }
    
    float variance = max(minVariance, moments.y - moments.x * moments.x);
    
    return ReduceLightBleed(variance / (variance + d * d), linstep);
}

float ShadowCalculation_Pcf(
  sampler2D shadowMap,
  vec4 fragPosLightSpace,
  vec2 receiverDepthGradient,
  float receiverBiasScale,
  bool hardFilter)
{
  vec3 projCoords = fragPosLightSpace.xyz / fragPosLightSpace.w;
  projCoords.xy = projCoords.xy * 0.5 + 0.5;
  projCoords.y = 1.0f - projCoords.y;
  
  if(projCoords.x > 1.0f || projCoords.y > 1.0f ||
     projCoords.x < 0.0f || projCoords.y < 0.0f ||
     projCoords.z < 0.0f || projCoords.z > 1.0f)
  {
    return 1.0f;
  }
  
  // PCF depth is stored in R16_UNORM, independently of the raster depth buffer.
  const float currentDepth = projCoords.z +
    receiverBiasScale * PCF_DEPTH_QUANTIZATION;
  
  float shadow = ManualPCF(shadowMap, projCoords, currentDepth, receiverDepthGradient, hardFilter);
  return shadow;  
}

float ShadowCalculation_Evsm(sampler2D shadowMap, vec4 fragPosLightSpace, int cascadeLayer)
{
  vec3 projCoords = fragPosLightSpace.xyz / fragPosLightSpace.w;
  projCoords.xy = projCoords.xy * 0.5 + 0.5;
  projCoords.y = 1.0f - projCoords.y;
  
  if(projCoords.x > 1.0f || projCoords.y > 1.0f ||
     projCoords.x < 0.0f || projCoords.y < 0.0f ||
     projCoords.z < 0.0f || projCoords.z > 1.0f)
  {
    return 1.0f;
  }
  
#ifdef SAILOR_WEBGPU
  // rgba32float filtering is optional in WebGPU. Interpolate the blurred
  // moments explicitly so the full exponent range works on every adapter.
  ivec2 size = textureSize(shadowMap, 0);
  vec2 xy = clamp(projCoords.xy * vec2(size) - 0.5, vec2(0), vec2(size - 1));
  ivec2 a = ivec2(xy), b = min(a + 1, size - 1);
  vec2 f = fract(xy);
  vec4 shadow = mix(mix(texelFetch(shadowMap, a, 0), texelFetch(shadowMap, ivec2(b.x, a.y), 0), f.x),
    mix(texelFetch(shadowMap, ivec2(a.x, b.y), 0), texelFetch(shadowMap, b, 0), f.x), f.y);
#else
  vec4 shadow = textureLod(shadowMap, projCoords.xy, 0.0f);
#endif
  const float currentDepth = exp(EVSM_C1 * projCoords.z);
  const float negCurrentDepth = -exp(-EVSM_C2 * projCoords.z);
  
  float posValue = Chebyshev(shadow.xy, currentDepth, 0.01, 0);
  float negValue = Chebyshev(shadow.zw, negCurrentDepth, 0, 0) * (cascadeLayer > 2 ? 0 : 1);
  
  return clamp(1 - max(posValue, negValue), 0, 1);
}

vec2 CalculateShadowReceiverDepthGradient(mat4 lightMatrix, vec3 surfaceNormal)
{
  const vec3 lightX = vec3(lightMatrix[0][0], lightMatrix[1][0], lightMatrix[2][0]);
  const vec3 lightY = vec3(lightMatrix[0][1], lightMatrix[1][1], lightMatrix[2][1]);
  const vec3 lightZ = vec3(lightMatrix[0][2], lightMatrix[1][2], lightMatrix[2][2]);
  const vec3 normal = normalize(surfaceNormal);
  const vec3 lightDepthAxis = cross(lightX, lightY);
  if(abs(dot(normal, normalize(lightDepthAxis))) < 0.001f)
  {
    return vec2(0.0f);
  }

  // Transform the plane normal by the inverse transpose. The common
  // determinant cancels in the depth gradient, including for scaled parents.
  const vec3 clipNormal = vec3(
    dot(cross(lightY, lightZ), normal),
    dot(cross(lightZ, lightX), normal),
    dot(lightDepthAxis, normal));
  // Clip-to-UV scale, with the texture Y axis flipped.
  return vec2(-2.0f, 2.0f) * clipNormal.xy / clipNormal.z;
}

vec3 OffsetEvsmShadowReceiver(
  vec3 worldPosition,
  vec3 surfaceNormal,
  vec3 surfaceToLightDirection,
  float receiverBiasScale)
{
  const vec3 normal = normalize(surfaceNormal);
  const vec3 toLight = normalize(surfaceToLightDirection);
  const float cosTheta = clamp(dot(normal, toLight), 0.0f, 1.0f);
  const float sinTheta = sqrt(max(1.0f - cosTheta * cosTheta, 0.0f));
  return worldPosition + receiverBiasScale * (
    toLight * EVSM_RECEIVER_LIGHT_OFFSET +
    normal * (EVSM_RECEIVER_NORMAL_OFFSET * sinTheta));
}

float CalculateDirectionalShadow(
  uint shadowType,
  sampler2D shadowMap,
  mat4 lightMatrix,
  vec3 worldPosition,
  vec3 surfaceNormal,
  float receiverBiasScale,
  bool hardPcf,
  int cascadeLayer)
{
  if (shadowType == SHADOW_TYPE_NONE)
  {
    return 1.0f;
  }

  if (shadowType == SHADOW_TYPE_EVSM && cascadeLayer == 0)
  {
    const vec3 lightX = vec3(lightMatrix[0][0], lightMatrix[1][0], lightMatrix[2][0]);
    const vec3 lightY = vec3(lightMatrix[0][1], lightMatrix[1][1], lightMatrix[2][1]);
    const vec3 lightZ = vec3(lightMatrix[0][2], lightMatrix[1][2], lightMatrix[2][2]);
    const vec3 lightDepthAxis = cross(lightX, lightY);
    const vec3 toLight = normalize(lightDepthAxis) * sign(dot(lightDepthAxis, lightZ));
    const vec3 receiverPosition = OffsetEvsmShadowReceiver(
      worldPosition, surfaceNormal, toLight, receiverBiasScale);
    return ShadowCalculation_Evsm(
      shadowMap,
      lightMatrix * vec4(receiverPosition, 1.0f),
      cascadeLayer);
  }

#ifdef SAILOR_WEBGPU
  webCascade = cascadeLayer;
#endif
  return ShadowCalculation_Pcf(
    shadowMap,
    lightMatrix * vec4(worldPosition, 1.0f),
    CalculateShadowReceiverDepthGradient(lightMatrix, surfaceNormal),
    receiverBiasScale,
    hardPcf);
}

// Project shaders authored before the per-cascade hard PCF option.
float CalculateDirectionalShadow(uint shadowType, sampler2D shadowMap, mat4 lightMatrix,
  vec3 worldPosition, vec3 surfaceNormal, float receiverBiasScale, int cascadeLayer)
{
  return CalculateDirectionalShadow(shadowType, shadowMap, lightMatrix, worldPosition,
    surfaceNormal, receiverBiasScale, false, cascadeLayer);
}

#if defined(FRAGMENT) && (defined(SSLR) || defined(SSLR_SURFACE))
float SslrSign(float value)
{
  return value < 0.0 ? -1.0 : 1.0;
}

vec2 EncodeSslrNormal(vec3 normal)
{
  normal /= abs(normal.x) + abs(normal.y) + abs(normal.z);
  if (normal.z < 0.0)
  {
    normal.xy = (1.0 - abs(normal.yx)) * vec2(SslrSign(normal.x), SslrSign(normal.y));
  }
  return normal.xy * 0.5 + 0.5;
}

vec3 DecodeSslrNormal(vec2 encoded)
{
  vec2 xy = encoded * 2.0 - 1.0;
  vec3 normal = vec3(xy, 1.0 - abs(xy.x) - abs(xy.y));
  if (normal.z < 0.0)
  {
    normal.xy = (1.0 - abs(xy.yx)) * vec2(SslrSign(xy.x), SslrSign(xy.y));
  }
  return normalize(normal);
}

#ifdef SSLR
#ifdef SSLR_CONTINUOUS_DEPTH
float InterpolateSslrDepth(sampler2D sceneDepth, vec2 uv, float depth, float farPlane,
                           out float confidence)
{
  ivec2 extent = textureSize(sceneDepth, 0);
  vec2 position = uv * vec2(extent) - 0.5;
  ivec2 base = ivec2(floor(position));
  vec4 depths;
  for (int i = 0; i < 4; ++i)
  {
    ivec2 offset = ivec2(i & 1, i >> 1);
    depths[i] = texelFetch(sceneDepth, clamp(base + offset, ivec2(0), extent - 1), 0).r;
  }
  // A single sky or foreground sample used to invalidate the whole footprint.
  // Only interpolate reciprocal depth on the receiving surface. Fade at its
  // silhouette using both bilinear coverage and the number of compatible taps.
  vec2 t = fract(position);
  vec4 weights = vec4((1.0 - t.y) * vec2(1.0 - t.x, t.x), t.y * vec2(1.0 - t.x, t.x));
  float tolerance = 0.01 + depth * 0.008;
  vec4 support = 1.0 - smoothstep(vec4(tolerance), vec4(3.0 * tolerance), abs(depths - depth));
  support *= vec4(greaterThan(depths, vec4(0.0))) * vec4(lessThan(depths, vec4(farPlane * 0.999)));
  vec4 coverage = weights * support;
  float total = dot(coverage, vec4(1.0));
  float neighbors = dot(support, vec4(0.25));
  confidence = smoothstep(0.25, 1.0, total) * neighbors;
  return total > 0.0 ? total / dot(coverage, 1.0 / max(depths, vec4(1e-5))) : depth;
}
#endif

bool SampleSslrDepth(sampler2D sceneDepth, vec4 clip, float viewDepth, float farPlane,
                     bool refine, out vec2 uv, out float separation, out float confidence)
{
  confidence = 1.0;
  if (clip.w <= 0.0 || clip.z < 0.0 || clip.z > clip.w)
  {
    return false;
  }
  uv = clip.xy / clip.w * vec2(0.5, -0.5) + 0.5;
  if (any(lessThanEqual(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0))))
  {
    return false;
  }
  // A filtered coarse step can create a false crossing between unrelated surfaces.
  ivec2 size = textureSize(sceneDepth, 0);
  float surfaceDepth = texelFetch(sceneDepth, min(ivec2(uv * vec2(size)), size - 1), 0).r;
  #ifdef SSLR_CONTINUOUS_DEPTH
  if (refine)
  {
    surfaceDepth = InterpolateSslrDepth(sceneDepth, uv, surfaceDepth, farPlane, confidence);
  }
  #endif
  // Treat the sky as empty space in front of any later valid crossing.
  separation = surfaceDepth > 0.0 && surfaceDepth < farPlane * 0.999 ?
    viewDepth - surfaceDepth : -farPlane;
  return true;
}

vec4 TraceScreenSpaceReflection(sampler2D sceneDepth, sampler2D sceneColor,
                               mat4 projection, vec3 origin, vec3 direction, float farPlane,
                               float distanceLimit, float thickness, int steps, float roughness)
{
  vec4 clipOrigin = projection * vec4(origin, 1.0);
  vec4 clipDirection = projection * vec4(direction, 0.0);
  float previous = 0.0;
  #ifdef SSLR_CONTINUOUS_DEPTH
  float distanceAlongRay = 0.17;
  const float stepGrowth = 1.34;
  const float stepOffset = 0.20;
  const int refinementSteps = 7;
  #else
  float distanceAlongRay = 0.38;
  const float stepGrowth = 1.46;
  const float stepOffset = 0.38;
  const int refinementSteps = 4;
  #endif
  bool inFront = false;

  for (int step = 0; step < steps && distanceAlongRay <= distanceLimit; ++step)
  {
    vec2 uv;
    float separation;
    float confidence;
    if (!SampleSslrDepth(sceneDepth, clipOrigin + clipDirection * distanceAlongRay,
        -origin.z - direction.z * distanceAlongRay, farPlane, false, uv, separation, confidence))
    {
      break;
    }

    if (inFront && separation >= 0.0)
    {
      float low = previous;
      float high = distanceAlongRay;
      for (int refine = 0; refine < refinementSteps; ++refine)
      {
        float middle = (low + high) * 0.5;
        if (!SampleSslrDepth(sceneDepth, clipOrigin + clipDirection * middle,
            -origin.z - direction.z * middle, farPlane, true, uv, separation, confidence))
        {
          return vec4(0.0);
        }
        if (separation >= 0.0)
        {
          high = middle;
        }
        else
        {
          low = middle;
        }
      }

      if (SampleSslrDepth(sceneDepth, clipOrigin + clipDirection * high,
          -origin.z - direction.z * high, farPlane, true, uv, separation, confidence) &&
          confidence > 0.0 && separation >= -0.006 && separation < thickness)
      {
        vec2 edge = min(uv, 1.0 - uv);
        float visibility = smoothstep(0.004, 0.095, min(edge.x, edge.y)) *
          (1.0 - smoothstep(thickness * 0.2, thickness, separation)) *
          (1.0 - smoothstep(distanceLimit * 0.7, distanceLimit, high));
        float footprint = roughness * 3.0 + roughness * roughness * log2(1.0 + high * 0.35);
        // A depth jump is an occluder edge, not a confirmed ray intersection.
        // Fade to the environment rather than reflecting color across that edge.
        return vec4(textureLod(sceneColor, uv, footprint).rgb, visibility * confidence);
      }
      // Refinement can reject a depth discontinuity at a silhouette. Keep
      // tracing so a subsequent crossing on a continuous surface gets tested.
      separation = max(separation, 0.0);
    }

    inFront = separation < 0.0;
    previous = distanceAlongRay;
    distanceAlongRay = distanceAlongRay * stepGrowth + stepOffset;
  }

  return vec4(0.0);
}

vec3 ResolveScreenSpaceReflection(vec3 fallback, vec4 reflection)
{
  // RGB is premultiplied by confidence. A miss retains the environment reflection.
  return fallback * (1.0 - reflection.a) + reflection.rgb;
}
#endif
#endif
