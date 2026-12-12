# Build the engine and the workspace together. Browsers cannot load desktop modules.
find_package(glm CONFIG REQUIRED)
find_package(imgui CONFIG REQUIRED)
find_package(magic_enum CONFIG REQUIRED)
find_package(yaml-cpp CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(Jolt CONFIG REQUIRED)
include(CMake/SailorJolt.cmake)
include(CMake/WorkspaceInterface.cmake)

set(SAILOR_WEB_SOURCE "" CACHE PATH "Workspace source directory")
set(SAILOR_WEB_OUTPUT "${CMAKE_BINARY_DIR}/web" CACHE PATH "Browser runtime output")
add_library(SailorWebRuntime STATIC
  Runtime/AssetRegistry/FileId.cpp
  Runtime/AssetRegistry/Prefab/PrefabImporter.cpp
  Runtime/AssetRegistry/Prefab/PrefabInstance.cpp
  Runtime/Components/Component.cpp
  Runtime/Components/CameraComponent.cpp
  Runtime/Components/LightComponent.cpp
  Runtime/Components/SkyComponent.cpp
  Runtime/Components/CollisionShapeComponent.cpp
  Runtime/Components/RigidBodyComponent.cpp
  Runtime/Components/BuoyancyComponent.cpp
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
  Runtime/ECS/TransformECS.cpp
  Runtime/ECS/CameraECS.cpp
  Runtime/ECS/LightingECS.cpp
  Runtime/ECS/PhysicsECS.cpp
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
  Runtime/Platform/Win32/Input.cpp
  Runtime/Settings/GraphicsSettings.cpp
  Runtime/Workspace/WorkspacePathEncoding.cpp
)
target_compile_features(SailorWebRuntime PUBLIC cxx_std_20)
target_compile_definitions(SailorWebRuntime PUBLIC SAILOR_WEBGPU SAILOR_ENGINE_VERSION="${PROJECT_VERSION}")
target_include_directories(SailorWebRuntime PUBLIC Runtime External "${CMAKE_BINARY_DIR}/include")
target_compile_options(SailorWebRuntime PUBLIC -fwasm-exceptions -include type_traits)
target_link_libraries(SailorWebRuntime PUBLIC glm::glm imgui::imgui magic_enum::magic_enum yaml-cpp::yaml-cpp
  nlohmann_json::nlohmann_json Jolt::Jolt)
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

add_executable(SailorWeb Runtime/Platform/Web/App.cpp)
add_dependencies(SailorWeb SailorCloudVolumes)
if(SAILOR_WEB_SOURCE)
  file(GLOB_RECURSE workspace_sources CONFIGURE_DEPENDS "${SAILOR_WEB_SOURCE}/*.cpp")
  if(NOT workspace_sources)
    message(FATAL_ERROR "Workspace source contains no C++ files.")
  endif()
  target_sources(SailorWeb PRIVATE ${workspace_sources})
  target_compile_definitions(SailorWeb PRIVATE SAILOR_WORKSPACE_MODULE SAILOR_WORKSPACE_MODULE_EXPORTS)
  target_include_directories(SailorWeb PRIVATE "${SAILOR_WEB_SOURCE}")
endif()
target_link_libraries(SailorWeb PRIVATE SailorWebRuntime)
target_link_options(SailorWeb PRIVATE --no-entry -fwasm-exceptions -sMODULARIZE -sEXPORT_ES6
  -sENVIRONMENT=web,node -sALLOW_MEMORY_GROWTH -sSTACK_SIZE=2097152 -sINITIAL_MEMORY=67108864
  "-sEXPORTED_FUNCTIONS=_malloc,_free" "-sEXPORTED_RUNTIME_METHODS=HEAPU8")
set_target_properties(SailorWeb PROPERTIES SUFFIX ".mjs" RUNTIME_OUTPUT_DIRECTORY "${SAILOR_WEB_OUTPUT}")
