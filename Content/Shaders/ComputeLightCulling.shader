includes:
- Shaders/Constants.glsl
- Shaders/Math.glsl
- Shaders/Lighting.glsl

defines:
- FRUSTUM_ONLY
glslCommon: |
  #version 460
  #extension GL_ARB_separate_shader_objects : enable
glslCompute: |
  #ifdef FRUSTUM_ONLY
  // No per-pixel reduction. One workgroup still covers a full screen tile.
  layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
  #else
  layout(local_size_x = LIGHTS_CULLING_TILE_SIZE, local_size_y = LIGHTS_CULLING_TILE_SIZE, local_size_z = 1) in;
  #endif
  layout(push_constant) uniform Constants
  {
    mat4 invViewProjection;
    ivec2 viewportSize;
    ivec2 numTiles;
    int lightsNum;
  } PushConstants;

  layout(std430, set = 0, binding = 0) readonly buffer LightDataSSBO
  {
      LightData instance[];
  } light;

  layout(std430, set = 1, binding = 0) buffer CulledLightsSSBO
  {
      uint indices[];
  } culledLights;

  layout(std430, set = 1, binding = 1) writeonly buffer LightsGridSSBO
  {
      LightsGrid instance[];
  } lightsGrid;

  #ifndef FRUSTUM_ONLY
  layout(set = 1, binding = 2) uniform sampler2D linearDepth;
  shared uint minDepthInt;
  shared uint maxDepthInt;
  #endif

  layout(set = 2, binding = 0) uniform FrameData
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

  shared ViewFrustum tileFrustum;
  shared int lightCountForTile;
  ViewFrustum CreateTileFrustum(ivec2 tileId)
  {
      const vec2 viewportSize = vec2(PushConstants.viewportSize);
      const vec2 framebufferTileMin = vec2(tileId * LIGHTS_CULLING_TILE_SIZE);
      const vec2 framebufferTileMax = min(
          vec2((tileId + ivec2(1)) * LIGHTS_CULLING_TILE_SIZE),
          viewportSize);

      // The graphics viewport has a negative height, so framebuffer Y grows
      // opposite to the projection-space Y expected by inverse projection.
      const vec2 projectionTileMin = vec2(
          framebufferTileMin.x,
          viewportSize.y - framebufferTileMax.y);
      const vec2 projectionTileMax = vec2(
          framebufferTileMax.x,
          viewportSize.y - framebufferTileMin.y);
      const vec2 projectionTileCenter =
          (projectionTileMin + projectionTileMax) * 0.5f;
      const vec3 eyePosition = vec3(0.0f);
      vec3 corners[4];

      corners[0] = ScreenSpaceToViewSpace(
          vec4(projectionTileMin, NdcNearPlane, 1.0f),
          PushConstants.viewportSize,
          frame.invProjection).xyz;
      corners[1] = ScreenSpaceToViewSpace(
          vec4(projectionTileMax.x, projectionTileMin.y, NdcNearPlane, 1.0f),
          PushConstants.viewportSize,
          frame.invProjection).xyz;
      corners[2] = ScreenSpaceToViewSpace(
          vec4(projectionTileMin.x, projectionTileMax.y, NdcNearPlane, 1.0f),
          PushConstants.viewportSize,
          frame.invProjection).xyz;
      corners[3] = ScreenSpaceToViewSpace(
          vec4(projectionTileMax, NdcNearPlane, 1.0f),
          PushConstants.viewportSize,
          frame.invProjection).xyz;

      ViewFrustum result;
      result.planes[0] = ComputePlane(eyePosition, corners[2], corners[0]);
      result.planes[1] = ComputePlane(eyePosition, corners[1], corners[3]);
      result.planes[2] = ComputePlane(eyePosition, corners[0], corners[1]);
      result.planes[3] = ComputePlane(eyePosition, corners[3], corners[2]);
      result.center = ScreenSpaceToViewSpace(
          vec4(projectionTileCenter, NdcNearPlane, 1.0f),
          PushConstants.viewportSize,
          frame.invProjection).xy;

      return result;
  }

  bool SphereTileOverlaps(vec3 lightPosition, float radius,
      ViewFrustum frustum, float zNear, float zFar)
  {
      // Every tile frustum starts at the camera. If the camera is inside the
      // light volume, rejecting a tile from its reduced depth interval can
      // expose 16x16 discontinuities at foreground vegetation. Keep the light
      // for every tile and let the fragment shader apply the exact 3D range.
      if(dot(lightPosition, lightPosition) <= radius * radius)
      {
          return true;
      }

      if(lightPosition.z - radius > zFar || lightPosition.z + radius < zNear)
      {
          return false;
      }

      for(int i = 0; i < 4; ++i)
      {
          if(dot(frustum.planes[i].xyz, lightPosition) -
              frustum.planes[i].w < -radius)
          {
              return false;
          }
      }

      return true;
  }

  bool SpotConeOverlapsTile(vec3 position, vec3 axis, float radius, float outerCosine,
                           ViewFrustum frustum)
  {
      // The cone is clipped by the light's radial falloff. For each plane,
      // find the farthest point on that spherical sector along its normal.
      const float outerSine = sqrt(max(0.0, 1.0 - outerCosine * outerCosine));
      for (int i = 0; i < 4; ++i)
      {
          const vec3 normal = frustum.planes[i].xyz;
          const float axial = clamp(dot(normal, axis), -1.0, 1.0);
          const float support = axial >= outerCosine ? 1.0 :
              max(0.0, axial * outerCosine + sqrt(max(0.0, 1.0 - axial * axial)) * outerSine);
          if (dot(normal, position) - frustum.planes[i].w + radius * support < -0.01)
          {
              return false;
          }
      }
      return true;
  }

  void main()
  {
      ivec2 tileId = ivec2(gl_WorkGroupID.xy);
      ivec2 tileNumber = ivec2(gl_NumWorkGroups.xy);
      uint tileIndex = tileId.y * tileNumber.x + tileId.x;

      if (gl_LocalInvocationIndex == 0)
      {
          lightCountForTile = 0;
          tileFrustum = CreateTileFrustum(tileId);
          #ifndef FRUSTUM_ONLY
          maxDepthInt = 0;
          minDepthInt = 0xFFFFFFFF;
          #endif
      }

      barrier();

      #ifndef FRUSTUM_ONLY
      // Read the depth-prepass pixel that belongs to this framebuffer tile from
      // the R32F target produced by the graphics linearization pass.
      ivec2 location = ivec2(gl_GlobalInvocationID.xy);
      const bool isInsideViewport = all(lessThan(location, PushConstants.viewportSize));
      if (isInsideViewport)
      {
          const float viewDepth = texelFetch(linearDepth, location, 0).x;

          // Positive IEEE floats preserve ordering when reduced through uint atomics.
          const uint depthInt = floatBitsToUint(viewDepth);
          atomicMax(maxDepthInt, depthInt);
          atomicMin(minDepthInt, depthInt);
      }

      barrier();
      #endif

      const uint threadCount = gl_WorkGroupSize.x * gl_WorkGroupSize.y;
      uint passCount = (PushConstants.lightsNum + threadCount - 1) / threadCount;

      for (uint i = 0; i < passCount; i++)
      {
          // Get the lightIndex to test for this thread / pass. If the index is >= light count, then this thread can stop testing lights
          uint lightIndex = i * threadCount + gl_LocalInvocationIndex;
          if (lightIndex >= PushConstants.lightsNum)
          {
              break;
          }

          if(light.instance[lightIndex].type == INVALID_LIGHT_TYPE)
          {
              continue;
          }

          // Directional light
          if(light.instance[lightIndex].type == 0)
          {
              uint offset = atomicAdd(lightCountForTile, 1);
              if(offset < LIGHTS_PER_TILE)
              {
                  culledLights.indices[
                      tileIndex * LIGHTS_PER_TILE + offset] =
                      lightIndex;
              }
              continue;
          }

          const float radius = light.instance[lightIndex].bounds.x;
          vec4 lightPosViewSpace = frame.view * vec4(light.instance[lightIndex].worldPosition, 1);
          lightPosViewSpace /= lightPosViewSpace.w;

          // Reverse Z
          lightPosViewSpace.z *= -1;

          #ifdef FRUSTUM_ONLY
          // The surface shader evaluates exact range and attenuation.
          const float zNear = 0.0;
          const float zFar = 3.402823e38;
          #else
          const float zNear = uintBitsToFloat(minDepthInt);
          const float zFar = uintBitsToFloat(maxDepthInt);
          #endif
          if (!SphereTileOverlaps(lightPosViewSpace.xyz, radius, tileFrustum, zNear, zFar))
          {
              continue;
          }
          if (light.instance[lightIndex].type == 2u)
          {
              vec3 axis = normalize(mat3(frame.view) * light.instance[lightIndex].direction);
              axis.z *= -1.0;
              if (!SpotConeOverlapsTile(lightPosViewSpace.xyz, axis, radius,
                  light.instance[lightIndex].cutOff.y, tileFrustum))
              {
                  continue;
              }
          }

          uint offset = atomicAdd(lightCountForTile, 1);
          if (offset < LIGHTS_PER_TILE)
          {
              culledLights.indices[tileIndex * LIGHTS_PER_TILE + offset] = lightIndex;
          }
      }
      barrier();

      if(gl_LocalInvocationIndex == 0)
      {
          // Fill lightsGrid
          const uint uncappedNumLights = uint(lightCountForTile);
          const uint numLights = min(uncappedNumLights, uint(LIGHTS_PER_TILE));
          const uint offset = tileIndex * LIGHTS_PER_TILE;

          const bool lightsOverflow = uncappedNumLights > LIGHTS_PER_TILE;
          lightsGrid.instance[tileIndex].num = lightsOverflow ?
              (uint(PushConstants.lightsNum) | LIGHT_TILE_OVERFLOW_BIT) :
              numLights;
          lightsGrid.instance[tileIndex].offset = offset;
      }
  }
