#ifdef FRAGMENT
layout(set=0, binding=0) uniform FrameData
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

layout(set=0, binding=1) uniform PreviousFrameData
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

vec2 ProjectionOffset(mat4 projection)
{
  return abs(projection[2].w) > 0.0 ? projection[2].xy / projection[2].w : projection[3].xy;
}

// Motion vectors use the raster projections. History is resolved at pixel centres.
vec2 RemoveProjectionJitter(vec2 velocity)
{
  vec2 shift = ProjectionOffset(frame.projection) - ProjectionOffset(previousFrame.projection);
  return velocity - shift * vec2(0.5, -0.5);
}
#endif
