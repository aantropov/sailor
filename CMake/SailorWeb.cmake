# Build the engine and the workspace together. Browsers cannot load desktop modules.
find_package(glm CONFIG REQUIRED)
find_package(imgui CONFIG REQUIRED)
find_package(magic_enum CONFIG REQUIRED)
find_package(meshoptimizer CONFIG REQUIRED)
find_path(MINIAUDIO_INCLUDE_DIRS "miniaudio.h" REQUIRED)
find_package(yaml-cpp CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(Jolt CONFIG REQUIRED)
include(CMake/SailorJolt.cmake)
include(CMake/WorkspaceInterface.cmake)

set(SAILOR_WEB_SOURCE "" CACHE PATH "Workspace source directory")
set(SAILOR_WEB_OUTPUT "${CMAKE_BINARY_DIR}/web" CACHE PATH "Browser runtime output")
add_library(SailorWebRuntime STATIC
  Runtime/AssetRegistry/AssetLoading.cpp
  Runtime/AssetRegistry/Animation/AnimationAssetInfo.cpp
  Runtime/AssetRegistry/Animation/AnimationClipSampler.cpp
  Runtime/AssetRegistry/Animation/AnimationController.cpp
  Runtime/AssetRegistry/Animation/AnimationControllerAssetInfo.cpp
  Runtime/AssetRegistry/Animation/AnimationControllerImporter.cpp
  Runtime/AssetRegistry/Animation/AnimationImporter.cpp
  Runtime/AssetRegistry/Animation/AnimationPose.cpp
  Runtime/AssetRegistry/Audio/AudioAssetInfo.cpp
  Runtime/AssetRegistry/Audio/AudioImporter.cpp
  Runtime/AssetRegistry/FrameGraph/FrameGraphAssetInfo.cpp
  Runtime/AssetRegistry/FrameGraph/FrameGraphImporter.cpp
  Runtime/AssetRegistry/FrameGraph/FrameGraphParser.cpp
  Runtime/AssetRegistry/Landscape/LandscapeVegetationAsset.cpp
  Runtime/AssetRegistry/Material/Material.cpp
  Runtime/AssetRegistry/Material/MaterialAsset.cpp
  Runtime/AssetRegistry/Material/MaterialAssetInfo.cpp
  Runtime/AssetRegistry/Model/GltfAccessor.cpp
  Runtime/AssetRegistry/Model/GltfFileSystem.cpp
  Runtime/AssetRegistry/Model/GltfModelImporter.cpp
  Runtime/AssetRegistry/Model/GltfModelLoader.cpp
  Runtime/Raytracing/MaterialUtils.cpp
  Runtime/AssetRegistry/Model/ModelGeometry.cpp
  Runtime/AssetRegistry/Model/ModelLodGeneration.cpp
  Runtime/AssetRegistry/Model/GltfScene.cpp
  Runtime/AssetRegistry/Model/Model.cpp
  Runtime/AssetRegistry/Model/ModelAssetInfo.cpp
  Runtime/AssetRegistry/Shader/ShaderAsset.cpp
  Runtime/AssetRegistry/Shader/ShaderAssetInfo.cpp
  Runtime/AssetRegistry/Texture/TextureAssetInfo.cpp
  Runtime/AssetRegistry/Texture/TextureSamplers.cpp
  Runtime/AssetRegistry/Texture/TextureSource.cpp
  Runtime/AssetRegistry/Texture/TextureStreaming.cpp
  Runtime/AssetRegistry/FileId.cpp
  Runtime/AssetRegistry/Prefab/PrefabAssetInfo.cpp
  Runtime/AssetRegistry/World/WorldPrefabAssetInfo.cpp
  Runtime/AssetRegistry/World/WorldPrefabImporter.cpp
  Runtime/GlobalIllumination/GISettings.cpp
  Runtime/AssetRegistry/Prefab/PrefabImporter.cpp
  Runtime/AssetRegistry/Prefab/PrefabInstance.cpp
  Runtime/Audio/AudioSystem.cpp
  Runtime/Components/Component.cpp
  Runtime/Components/AnimatorComponent.cpp
  Runtime/Components/AudioListenerComponent.cpp
  Runtime/Components/AudioSourceComponent.cpp
  Runtime/Components/MeshRendererComponent.cpp
  Runtime/Components/CameraComponent.cpp
  Runtime/Components/LandscapeComponent.cpp
  Runtime/Components/EditorComponent.cpp
  Runtime/Components/LightComponent.cpp
  Runtime/Components/ReflectionProbeComponent.cpp
  Runtime/Components/SkyComponent.cpp
  Runtime/Components/CollisionShapeComponent.cpp
  Runtime/Components/ConvexCollisionComponent.cpp
  Runtime/Components/RigidBodyComponent.cpp
  Runtime/Components/BuoyancyComponent.cpp
  Runtime/Core/FileRevision.cpp
  Runtime/Core/Reflection.cpp
  Runtime/Core/ReflectionMetadata.cpp
  Runtime/Core/StringHash.cpp
  Runtime/Core/Submodule.cpp
  Runtime/Core/Utils.cpp
  Runtime/Core/YamlSerializable.cpp
  Runtime/Core/YamlUtils.cpp
  Runtime/Engine/Frame.cpp
  Runtime/Engine/GameObject.cpp
  Runtime/Engine/InstanceId.cpp
  Runtime/Engine/Object.cpp
  Runtime/Engine/World.cpp
  Runtime/Engine/WorldPrefab.cpp
  Runtime/Engine/WorldPrefabLinks.cpp
  Runtime/ECS/ECS.cpp
  Runtime/ECS/AnimationECS.cpp
  Runtime/ECS/AudioECS.cpp
  Runtime/ECS/ReflectionsECS.cpp
  Runtime/ECS/ReflectionProbeRendering.cpp
  Runtime/ECS/LightingReflection.cpp
  Runtime/ECS/StaticMeshRendererECS.cpp
  Runtime/ECS/TransformECS.cpp
  Runtime/ECS/CameraECS.cpp
  Runtime/ECS/LandscapeECS.cpp
  Runtime/ECS/LightingECS.cpp
  Runtime/ECS/LightingCSM.cpp
  Runtime/ECS/LightingLocalShadows.cpp
  Runtime/ECS/LightingScene.cpp
  Runtime/ECS/PhysicsECS.cpp
  Runtime/Landscape/LandscapeData.cpp
  Runtime/Landscape/LandscapeGeometry.cpp
  Runtime/Landscape/LandscapeStreaming.cpp
  Runtime/Landscape/LandscapeVegetation.cpp
  Runtime/Math/Bounds.cpp
  Runtime/Math/Math.cpp
  Runtime/Math/Noise.cpp
  Runtime/Math/Transform.cpp
  Runtime/Memory/HeapAllocator.cpp
  Runtime/Memory/ObjectPtr.cpp
  Runtime/Physics/JoltRuntime.cpp
  Runtime/Physics/PhysicsTypes.cpp
  Runtime/Physics/PhysicsWorld.cpp
  Runtime/Raytracing/SkyEnvironmentGenerator.cpp
  Runtime/RHI/Buffer.cpp
  Runtime/RHI/CommandList.cpp
  Runtime/RHI/Cubemap.cpp
  Runtime/RHI/DebugContext.cpp
  Runtime/RHI/Fence.cpp
  Runtime/RHI/GlobalIllumination.cpp
  Runtime/RHI/GraphicsDriver.cpp
  Runtime/RHI/Material.cpp
  Runtime/RHI/Mesh.cpp
  Runtime/RHI/MotionHistory.cpp
  Runtime/RHI/PackedDraw.cpp
  Runtime/RHI/RenderTarget.cpp
  Runtime/RHI/Scene.cpp
  Runtime/RHI/SceneView.cpp
  Runtime/RHI/Shader.cpp
  Runtime/RHI/ShaderLayout.cpp
  Runtime/RHI/Types.cpp
  Runtime/RHI/VertexDescription.cpp
  Runtime/RHI/ViewSubmissionResources.cpp
  Runtime/RHI/ScreenCoverage.cpp
  Runtime/Platform/Win32/Input.cpp
  Runtime/Platform/Web/Assets.cpp
  Runtime/Platform/Web/FileSystem.cpp
  Runtime/Platform/Web/Landscape.cpp
  Runtime/Components/WorldStreamingComponent.cpp
  Runtime/WorldStreaming/WorldChunkStreamer.cpp
  Runtime/WorldStreaming/WorldChunkManifest.cpp
  Runtime/Settings/GraphicsSettings.cpp
  Runtime/Settings/GraphicsSettingsYaml.cpp
  Runtime/GlobalIllumination/RuntimeGIProbesSettings.cpp
  Runtime/Workspace/WorkspacePathEncoding.cpp
)
target_compile_features(SailorWebRuntime PUBLIC cxx_std_20)
target_compile_definitions(SailorWebRuntime PUBLIC SAILOR_WEBGPU TINYGLTF_NO_STB_IMAGE_WRITE SAILOR_ENGINE_VERSION="${PROJECT_VERSION}")
target_include_directories(SailorWebRuntime PUBLIC Runtime External "${CMAKE_BINARY_DIR}/include" PRIVATE "${MINIAUDIO_INCLUDE_DIRS}")
set_source_files_properties(Runtime/AssetRegistry/Model/GltfModelLoader.cpp
  Runtime/AssetRegistry/Model/ModelLodGeneration.cpp PROPERTIES COMPILE_DEFINITIONS SAILOR_HAS_MESHOPT)
target_compile_options(SailorWebRuntime PUBLIC --use-port=emdawnwebgpu -fwasm-exceptions -include type_traits)
target_link_libraries(SailorWebRuntime PUBLIC glm::glm imgui::imgui magic_enum::magic_enum yaml-cpp::yaml-cpp
  nlohmann_json::nlohmann_json Jolt::Jolt meshoptimizer::meshoptimizer)
sailor_generate_workspace_interface(SailorWebRuntime "${PROJECT_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/include" "webgpu")

# Bake the shared Perlin-Worley volumes once per build tree. Use the same
# compiler even on hosts with no native Sailor SDK or graphics device.
add_executable(SailorWebClouds Tools/SailorBuild/WebGPU/Clouds.cpp Runtime/Math/Noise.cpp)
target_link_libraries(SailorWebClouds PRIVATE glm::glm)
target_include_directories(SailorWebClouds PRIVATE Runtime)
target_compile_features(SailorWebClouds PRIVATE cxx_std_20)
target_compile_options(SailorWebClouds PRIVATE -O3)
target_link_options(SailorWebClouds PRIVATE -O3 -sENVIRONMENT=node -sNODERAWFS=1)
add_custom_command(OUTPUT Clouds.bin
  COMMAND SailorWebClouds
  COMMAND "${CMAKE_COMMAND}" -E rename Clouds.bin.tmp Clouds.bin
  DEPENDS SailorWebClouds VERBATIM)
add_custom_target(SailorCloudVolumes DEPENDS Clouds.bin)

# Node factories register at static initialization, so link their objects directly.
add_library(SailorWebObjects OBJECT
  Runtime/GraphicsDriver/WebGPU/WebGPUBindings.cpp
  Runtime/GraphicsDriver/WebGPU/WebGPUGraphicsDriver.cpp
  Runtime/GraphicsDriver/WebGPU/WebGPUPasses.cpp
  Runtime/GraphicsDriver/WebGPU/WebGPUPipelines.cpp
  Runtime/GraphicsDriver/WebGPU/WebGPUTextures.cpp
  Runtime/Platform/Web/App.cpp
  Runtime/Platform/Web/Render.cpp
  Runtime/Platform/Web/Package.cpp
  Runtime/Platform/Web/Stream.cpp
  Runtime/Platform/Web/Shaders.cpp
  Runtime/RHI/Renderer.cpp
  Runtime/Tasks/Scheduler.cpp
  Runtime/Tasks/Tasks.cpp
  Runtime/FrameGraph/AtmosphericFogNode.cpp
  Runtime/FrameGraph/BaseFrameGraphNode.cpp
  Runtime/FrameGraph/BlitNode.cpp
  Runtime/FrameGraph/BloomNode.cpp
  Runtime/FrameGraph/ClearNode.cpp
  Runtime/FrameGraph/DebugDrawNode.cpp
  Runtime/FrameGraph/DebugViewNode.cpp
  Runtime/FrameGraph/DepthHighZNode.cpp
  Runtime/FrameGraph/ContactShadowsNode.cpp
  Runtime/FrameGraph/DepthPrepassNode.cpp
  Runtime/FrameGraph/EnvironmentNode.cpp
  Runtime/FrameGraph/ReflectionFilter.cpp
  Runtime/FrameGraph/EnvironmentSource.cpp
  Runtime/FrameGraph/EyeAdaptationNode.cpp
  Runtime/FrameGraph/FrameGraphNode.cpp
  Runtime/FrameGraph/LightCullingNode.cpp
  Runtime/FrameGraph/LinearizeDepthNode.cpp
  Runtime/FrameGraph/MotionBlurNode.cpp
  Runtime/FrameGraph/TAANode.cpp
  Runtime/FrameGraph/ParticlesNode.cpp
  Runtime/FrameGraph/PostProcessNode.cpp
  Runtime/FrameGraph/RenderImGuiNode.cpp
  Runtime/FrameGraph/RenderSceneNode.cpp
  Runtime/FrameGraph/RHIFrameGraph.cpp
  Runtime/FrameGraph/ShadowPrepassNode.cpp
  Runtime/FrameGraph/SkyNode.cpp
)
target_precompile_headers(SailorWebObjects PRIVATE <Sailor.h> <RHI/Shader.h> <RHI/Material.h> <AssetRegistry/Shader/ShaderCompiler.h>)
if(SAILOR_WEB_SOURCE)
  file(GLOB_RECURSE workspace_sources CONFIGURE_DEPENDS "${SAILOR_WEB_SOURCE}/*.cpp")
  if(NOT workspace_sources)
    message(FATAL_ERROR "Workspace source contains no C++ files.")
  endif()
  target_sources(SailorWebObjects PRIVATE ${workspace_sources})
  target_compile_definitions(SailorWebObjects PRIVATE SAILOR_WORKSPACE_MODULE SAILOR_WORKSPACE_MODULE_EXPORTS)
  target_include_directories(SailorWebObjects PRIVATE "${SAILOR_WEB_SOURCE}")
endif()
target_link_libraries(SailorWebObjects PRIVATE SailorWebRuntime)
# The Node host uses the same engine objects as the player. Keep build tools
# and host filesystem access out of the published WebAssembly module.
add_executable(SailorAssetBuilder
  Runtime/Platform/Web/Build.cpp
  Runtime/AssetRegistry/AssetMountDiscovery.cpp
  Runtime/AssetRegistry/AssetSourceIndex.cpp
  Runtime/AssetRegistry/World/WorldDependencies.cpp
  Runtime/AssetRegistry/Packaging/AssetPackage.cpp
  Runtime/AssetRegistry/Packaging/ModelPackage.cpp
  Runtime/AssetRegistry/Packaging/TexturePackage.cpp
  Runtime/AssetRegistry/Packaging/ShaderPackage.cpp)
target_link_libraries(SailorAssetBuilder PRIVATE SailorWebObjects SailorWebRuntime)
target_link_options(SailorAssetBuilder PRIVATE --use-port=emdawnwebgpu --no-entry -fwasm-exceptions -sMODULARIZE -sEXPORT_ES6
  -sENVIRONMENT=node -sALLOW_MEMORY_GROWTH -sSTACK_SIZE=2097152 -sINITIAL_MEMORY=67108864
  -lnodefs.js "-sEXPORTED_FUNCTIONS=_malloc,_free" "-sEXPORTED_RUNTIME_METHODS=HEAPU8,FS,NODEFS")
set_target_properties(SailorAssetBuilder PROPERTIES SUFFIX ".mjs")

add_executable(SailorWeb $<TARGET_OBJECTS:SailorWebObjects>)
add_dependencies(SailorWeb SailorCloudVolumes SailorAssetBuilder)
target_link_libraries(SailorWeb PRIVATE SailorWebRuntime)
target_link_options(SailorWeb PRIVATE --use-port=emdawnwebgpu --no-entry -fwasm-exceptions -sMODULARIZE -sEXPORT_ES6
  -sENVIRONMENT=web,node -sALLOW_MEMORY_GROWTH -sSTACK_SIZE=2097152 -sINITIAL_MEMORY=67108864
  "-sEXPORTED_FUNCTIONS=_malloc,_free" "-sEXPORTED_RUNTIME_METHODS=HEAPU8,FS")
set_target_properties(SailorWeb PROPERTIES SUFFIX ".mjs" RUNTIME_OUTPUT_DIRECTORY "${SAILOR_WEB_OUTPUT}")
