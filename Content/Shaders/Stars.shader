---
includes:
- Shaders/Constants.glsl
- Shaders/Math.glsl

defines: ~

glslCommon: |
  #version 450
  #extension GL_ARB_separate_shader_objects : enable

glslVertex: |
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
  
  layout(push_constant) uniform Constants
  {
  	mat4 model;
  } PushConstants;
  
  layout(location=DefaultPositionBinding) in vec3 inPosition;
  layout(location=DefaultColorBinding) in vec4 inColor;
  
  layout(location=0) out vec4 fragColor;
  layout(location=1) out vec3 starDirection;

  void main()
  {
    starDirection = mat3(PushConstants.model) * inPosition;
    gl_Position = frame.projection * vec4(mat3(frame.view) * starDirection, 0.0);
    // A celestial direction belongs on the reverse-Z far plane at every camera position.
    gl_Position.z = 0.0;
    gl_PointSize = 1.0;
    fragColor = inColor;
  }

glslFragment: |
  layout(location=0) in vec4 fragColor;
  layout(location=1) in vec3 starDirection;
  layout(location=0) out vec4 outColor;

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
    vec4 lightDirection;
  } data;
  
  // SkyNode composites the cloud layer over the stars in the next draw.

  const float earthRadius = 6371000.0f;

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

  float PlanetHeight(vec3 position)
  {
    const float verticalRadius = earthRadius + position.y;
    const float horizontalDistanceSquared = dot(position.xz, position.xz);
    const float radialDistance = sqrt(
      verticalRadius * verticalRadius + horizontalDistanceSquared);
    return position.y + horizontalDistanceSquared /
      max(radialDistance + verticalRadius, 1.0f);
  }

  float RadialMotion(vec3 position, vec3 direction)
  {
    return dot(direction, vec3(
      position.x,
      earthRadius + position.y,
      position.z));
  }

  bool RayCanReachSky(vec3 origin, vec3 direction)
  {
    const float height = PlanetHeight(origin);
    const float boundaryTolerance = 0.001f;
    if(height < -boundaryTolerance)
    {
      if(RadialMotion(origin, direction) < 0.0f)
      {
        return false;
      }

      const vec2 intersections =
        RaySphereAtAltitude(origin, direction, 0.0f);
      return max(intersections.x, intersections.y) >= 0.0f;
    }

    if(abs(height) <= boundaryTolerance)
    {
      return RadialMotion(origin, direction) >= 0.0f;
    }

    const vec2 intersections =
      RaySphereAtAltitude(origin, direction, 0.0f);
    const bool entersPlanet =
      intersections.x > 0.0f || intersections.y > 0.0f;
    return !entersPlanet;
  }
  
  void main()
  { 
    const vec3 origin = frame.cameraPosition.xyz;
    vec3 direction = normalize(starDirection);
    if (!RayCanReachSky(origin, direction))
    {
      discard;
    }

    vec3 up = normalize(origin + vec3(0.0, earthRadius, 0.0));
    float solarHeight = dot(normalize(-data.lightDirection.xyz), up);
    float night = 1.0 - smoothstep(sin(radians(-18.0)), sin(radians(-6.0)), solarHeight);
    float elevation = max(dot(direction, up), 0.0);
    float transmission = exp(-0.14 / max(elevation, 0.025));
    const float magnitudeTwoRadiance = 8.0;
    outColor = vec4(fragColor.rgb * (magnitudeTwoRadiance * fragColor.a * night * transmission), 0.0);
  }
