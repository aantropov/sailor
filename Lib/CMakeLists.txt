include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

if(NOT DEFINED SAILOR_ALLOW_MISSING_DEPS)
	if(WIN32)
		set(SAILOR_ALLOW_MISSING_DEPS OFF CACHE BOOL "Allow CMake configure without installed dependencies")
	else()
		set(SAILOR_ALLOW_MISSING_DEPS ON CACHE BOOL "Allow CMake configure without installed dependencies")
	endif()
endif()

function(sailor_create_stub_target target_name)
	if(NOT TARGET ${target_name})
		add_library(${target_name} INTERFACE IMPORTED)
	endif()
endfunction()

set(SAILOR_MISSING_DEPS "")
set(SAILOR_CONFIGURED_WITH_DEPENDENCY_STUBS OFF)

# External dependencies
find_package(draco CONFIG QUIET)
if(NOT draco_FOUND)
	list(APPEND SAILOR_MISSING_DEPS "draco")
	sailor_create_stub_target(draco::draco)
endif()

find_package(yaml-cpp CONFIG QUIET)
if(NOT yaml-cpp_FOUND)
	list(APPEND SAILOR_MISSING_DEPS "yaml-cpp")
	sailor_create_stub_target(yaml-cpp::yaml-cpp)
endif()

find_package(Tracy CONFIG QUIET)
if(NOT Tracy_FOUND)
	list(APPEND SAILOR_MISSING_DEPS "tracy")
	sailor_create_stub_target(Tracy::TracyClient)
endif()

find_package(imgui CONFIG QUIET)
if(NOT imgui_FOUND)
	list(APPEND SAILOR_MISSING_DEPS "imgui")
	sailor_create_stub_target(imgui::imgui)
endif()

find_package(imguizmo CONFIG QUIET)
if(NOT imguizmo_FOUND)
	list(APPEND SAILOR_MISSING_DEPS "imguizmo")
	sailor_create_stub_target(imguizmo::imguizmo)
endif()

find_package(nlohmann_json CONFIG QUIET)
if(NOT nlohmann_json_FOUND)
	list(APPEND SAILOR_MISSING_DEPS "nlohmann_json")
	sailor_create_stub_target(nlohmann_json::nlohmann_json)
endif()

find_package(Protobuf CONFIG QUIET)
if(Protobuf_FOUND)
	if(NOT TARGET protobuf::libprotobuf OR NOT TARGET protobuf::protoc)
		message(FATAL_ERROR "The protobuf package must provide protobuf::libprotobuf and protobuf::protoc targets.")
	endif()
else()
	list(APPEND SAILOR_MISSING_DEPS "protobuf")
	sailor_create_stub_target(protobuf::libprotobuf)
endif()

find_package(ixwebsocket CONFIG QUIET)
if(NOT ixwebsocket_FOUND)
	list(APPEND SAILOR_MISSING_DEPS "ixwebsocket")
	sailor_create_stub_target(ixwebsocket::ixwebsocket)
endif()

find_package(Jolt CONFIG QUIET)
if(NOT Jolt_FOUND)
	list(APPEND SAILOR_MISSING_DEPS "Jolt")
	sailor_create_stub_target(Jolt::Jolt)
else()
	include("${PROJECT_SOURCE_DIR}/CMake/SailorJolt.cmake")
endif()

find_package(magic_enum CONFIG QUIET)
if(NOT magic_enum_FOUND)
	list(APPEND SAILOR_MISSING_DEPS "magic_enum")
	sailor_create_stub_target(magic_enum::magic_enum)
endif()

find_package(meshoptimizer CONFIG QUIET)
if(NOT meshoptimizer_FOUND)
	list(APPEND SAILOR_MISSING_DEPS "meshoptimizer")
	sailor_create_stub_target(meshoptimizer::meshoptimizer)
endif()

find_package(glm CONFIG QUIET)
if(NOT glm_FOUND)
	list(APPEND SAILOR_MISSING_DEPS "glm")
	sailor_create_stub_target(glm::glm)
endif()

find_package(TBB CONFIG QUIET)
if(NOT TBB_FOUND)
	list(APPEND SAILOR_MISSING_DEPS "TBB")
	sailor_create_stub_target(TBB::tbb)
endif()

find_package(unofficial-spirv-reflect CONFIG QUIET)
if(NOT unofficial-spirv-reflect_FOUND)
	list(APPEND SAILOR_MISSING_DEPS "unofficial-spirv-reflect")
	sailor_create_stub_target(unofficial::spirv-reflect)
endif()

find_package(Stb QUIET)
if(NOT Stb_FOUND)
	list(APPEND SAILOR_MISSING_DEPS "Stb")
	set(Stb_INCLUDE_DIR "")
endif()

find_path(MINIAUDIO_INCLUDE_DIRS "miniaudio.h")
if(MINIAUDIO_INCLUDE_DIRS MATCHES "NOTFOUND")
	list(APPEND SAILOR_MISSING_DEPS "miniaudio")
	set(MINIAUDIO_INCLUDE_DIRS "")
endif()

find_package(miniz CONFIG QUIET)
if(NOT TARGET miniz::miniz)
	list(APPEND SAILOR_MISSING_DEPS "miniz")
	sailor_create_stub_target(miniz::miniz)
endif()

if(SAILOR_MISSING_DEPS)
	set(SAILOR_CONFIGURED_WITH_DEPENDENCY_STUBS ON)
	list(JOIN SAILOR_MISSING_DEPS ", " SAILOR_MISSING_DEPS_MSG)
	if(SAILOR_ALLOW_MISSING_DEPS)
		message(WARNING "Missing dependencies: ${SAILOR_MISSING_DEPS_MSG}. CMake configure will continue with stub targets, but build may fail until dependencies are installed.")
	else()
		message(FATAL_ERROR "Missing dependencies: ${SAILOR_MISSING_DEPS_MSG}. Run 'python update_deps.py' after initializing submodules, or configure with -DSAILOR_ALLOW_MISSING_DEPS=ON.")
	endif()
endif()

# Header only dependencies
#find_package(tinygltf CONFIG REQUIRED)  
#find_package(refl-cpp CONFIG REQUIRED)

# Project files and Engine library
file(GLOB_RECURSE SAILOR_RUNTIME_SOURCES
  "${SAILOR_RUNTIME_DIR}/*.h"
  "${SAILOR_RUNTIME_DIR}/*.cpp"
  "${SAILOR_RUNTIME_DIR}/*.mm"
  "${SAILOR_RUNTIME_DIR}/*.hpp"
  "${SAILOR_RUNTIME_DIR}/*.natvis")
list(FILTER SAILOR_RUNTIME_SOURCES EXCLUDE REGEX "/(Platform/Web|GraphicsDriver/WebGPU|AssetRegistry/Packaging)/")

# vcpkg builds Jolt without compiler RTTI. Keep the Sailor adapter that derives
# from Jolt's JobSystemWithBarrier on the same ABI while the rest of Sailor
# retains RTTI for reflected engine types.
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" OR
	CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
	set_source_files_properties(
		"${SAILOR_RUNTIME_DIR}/Physics/JoltJobSystem.cpp"
		PROPERTIES COMPILE_OPTIONS "/GR-")
else()
	set_source_files_properties(
		"${SAILOR_RUNTIME_DIR}/Physics/JoltJobSystem.cpp"
		PROPERTIES COMPILE_OPTIONS "-fno-rtti")
endif()

if(MSVC)
	set_source_files_properties(
		"${SAILOR_RUNTIME_DIR}/AssetRegistry/Model/ModelImporter.cpp"
		PROPERTIES COMPILE_OPTIONS "/bigobj")
endif()

file(GLOB_RECURSE SAILOR_LIB_SOURCES
  "*.h"
  "*.cpp")

set(SAILOR_PROTOCOL_DIR "${PROJECT_SOURCE_DIR}/Protocol")
set(SAILOR_PROTOCOL_GENERATED_CPP_DIR "${SAILOR_RUNTIME_DIR}Protocol/Generated")
set(SAILOR_PROTOCOL_VERIFICATION_CPP_DIR
	"${CMAKE_CURRENT_BINARY_DIR}/ProtocolGenerated/$<CONFIG>/Cxx")
file(GLOB SAILOR_PROTOCOL_FILES CONFIGURE_DEPENDS
	"${SAILOR_PROTOCOL_DIR}/*.proto")

set(SAILOR_PROTOCOL_GENERATED_CPP_SOURCES "")
set(SAILOR_PROTOCOL_GENERATED_CPP_HEADERS "")
set(SAILOR_PROTOCOL_GENERATED_CPP_VERIFY_COMMANDS "")
foreach(SAILOR_PROTOCOL_FILE IN LISTS SAILOR_PROTOCOL_FILES)
	get_filename_component(SAILOR_PROTOCOL_NAME "${SAILOR_PROTOCOL_FILE}" NAME_WE)

	list(APPEND SAILOR_PROTOCOL_GENERATED_CPP_SOURCES
		"${SAILOR_PROTOCOL_GENERATED_CPP_DIR}/${SAILOR_PROTOCOL_NAME}.pb.cc")
	list(APPEND SAILOR_PROTOCOL_GENERATED_CPP_HEADERS
		"${SAILOR_PROTOCOL_GENERATED_CPP_DIR}/${SAILOR_PROTOCOL_NAME}.pb.h")
	list(APPEND SAILOR_PROTOCOL_GENERATED_CPP_VERIFY_COMMANDS
		COMMAND ${CMAKE_COMMAND} -E echo
			"Comparing checked-in C++ protocol sources for ${SAILOR_PROTOCOL_NAME}.proto"
		COMMAND ${CMAKE_COMMAND} -E compare_files
			"${SAILOR_PROTOCOL_VERIFICATION_CPP_DIR}/${SAILOR_PROTOCOL_NAME}.pb.cc"
			"${SAILOR_PROTOCOL_GENERATED_CPP_DIR}/${SAILOR_PROTOCOL_NAME}.pb.cc"
		COMMAND ${CMAKE_COMMAND} -E compare_files
			"${SAILOR_PROTOCOL_VERIFICATION_CPP_DIR}/${SAILOR_PROTOCOL_NAME}.pb.h"
			"${SAILOR_PROTOCOL_GENERATED_CPP_DIR}/${SAILOR_PROTOCOL_NAME}.pb.h")
endforeach()

if(Protobuf_FOUND AND SAILOR_PROTOCOL_FILES)
	add_custom_target(SailorProtocolGeneratedSourcesCheck
		COMMAND ${CMAKE_COMMAND} -E rm -rf
			"${SAILOR_PROTOCOL_VERIFICATION_CPP_DIR}"
		COMMAND ${CMAKE_COMMAND} -E make_directory
			"${SAILOR_PROTOCOL_VERIFICATION_CPP_DIR}"
		COMMAND $<TARGET_FILE:protobuf::protoc>
			"--proto_path=${SAILOR_PROTOCOL_DIR}"
			"--cpp_out=${SAILOR_PROTOCOL_VERIFICATION_CPP_DIR}"
			${SAILOR_PROTOCOL_FILES}
		${SAILOR_PROTOCOL_GENERATED_CPP_VERIFY_COMMANDS}
		DEPENDS
			${SAILOR_PROTOCOL_FILES}
			protobuf::protoc
		COMMENT "Verifying checked-in C++ protocol sources"
		VERBATIM)
	set_property(TARGET SailorProtocolGeneratedSourcesCheck
		PROPERTY FOLDER "Libraries")
endif()

list(APPEND SAILOR_RUNTIME_SOURCES
	${SAILOR_PROTOCOL_GENERATED_CPP_SOURCES}
	${SAILOR_PROTOCOL_GENERATED_CPP_HEADERS})
list(REMOVE_DUPLICATES SAILOR_RUNTIME_SOURCES)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND
	CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
	set_source_files_properties(
		${SAILOR_PROTOCOL_GENERATED_CPP_SOURCES}
		PROPERTIES
			COMPILE_OPTIONS "-Wno-invalid-offsetof")
endif()

if(NOT WIN32)
	list(REMOVE_ITEM SAILOR_RUNTIME_SOURCES
		"${SAILOR_RUNTIME_DIR}/Platform/Win32/Window.cpp")
endif()

if(NOT APPLE)
	list(FILTER SAILOR_RUNTIME_SOURCES EXCLUDE REGEX "\\.mm$")
endif()

if(NOT WIN32)
	list(REMOVE_ITEM SAILOR_LIB_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/DllMain.cpp")
endif()

source_group("" FILES ${SAILOR_LIB_SOURCES})
 
foreach(Source IN ITEMS ${SAILOR_RUNTIME_SOURCES})
  get_filename_component(SourcePath "${Source}" PATH)
  file(RELATIVE_PATH SourcePathRelative "${SAILOR_RUNTIME_DIR}" "${SourcePath}")
  string(REPLACE "/" "\\" GroupPath "${SourcePathRelative}")
  source_group("Runtime/${GroupPath}" FILES "${Source}")
endforeach()

add_library(SailorLib SHARED ${SAILOR_RUNTIME_SOURCES} ${SAILOR_LIB_SOURCES})
add_library(Sailor::Runtime ALIAS SailorLib)
set_property(TARGET SailorLib PROPERTY FOLDER "Libraries")
set_property(TARGET SailorLib PROPERTY EXPORT_NAME Runtime)
if(TARGET SailorProtocolGeneratedSourcesCheck)
	add_dependencies(SailorLib SailorProtocolGeneratedSourcesCheck)
endif()

# Dependencies
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
	find_package(glfw3 CONFIG REQUIRED)
	find_library(SAILOR_UUID_LIBRARY NAMES uuid REQUIRED)
	target_link_libraries(SailorLib PRIVATE glfw ${SAILOR_UUID_LIBRARY})
	set(SAILOR_PORTABLE_MAC_BRIDGE "${SAILOR_RUNTIME_DIR}/Submodules/EditorRemote/RemoteViewportMacNativeBridge.mm")
	set_source_files_properties("${SAILOR_PORTABLE_MAC_BRIDGE}" PROPERTIES LANGUAGE CXX)
	target_sources(SailorLib PRIVATE "${SAILOR_PORTABLE_MAC_BRIDGE}")
	set_target_properties(SailorLib PROPERTIES INSTALL_RPATH "$ORIGIN")
endif()
target_link_libraries(SailorLib PUBLIC
  yaml-cpp::yaml-cpp
  nlohmann_json::nlohmann_json
  magic_enum::magic_enum
  imgui::imgui
  glm::glm
  TBB::tbb
  unofficial::spirv-reflect
)
target_link_libraries(SailorLib PRIVATE
	miniz::miniz
	draco::draco
	imguizmo::imguizmo
	ixwebsocket::ixwebsocket
	Jolt::Jolt
	meshoptimizer::meshoptimizer
	protobuf::libprotobuf
	${CMAKE_DL_LIBS}
)

find_path(REFL_CPP_INCLUDE_DIRS "refl.hpp")
find_path(TINYGLTF_INCLUDE_DIRS "tiny_gltf.h")

if(REFL_CPP_INCLUDE_DIRS MATCHES "NOTFOUND")
  if(SAILOR_ALLOW_MISSING_DEPS)
    set(SAILOR_CONFIGURED_WITH_DEPENDENCY_STUBS ON)
    set(REFL_CPP_INCLUDE_DIRS "")
  else()
    message(FATAL_ERROR "Missing refl-cpp headers. Install dependencies (python update_deps.py) or use -DSAILOR_ALLOW_MISSING_DEPS=ON.")
  endif()
endif()

if(TINYGLTF_INCLUDE_DIRS MATCHES "NOTFOUND")
  if(SAILOR_ALLOW_MISSING_DEPS)
    set(SAILOR_CONFIGURED_WITH_DEPENDENCY_STUBS ON)
    set(TINYGLTF_INCLUDE_DIRS "")
  else()
    message(FATAL_ERROR "Missing tinygltf headers. Install dependencies (python update_deps.py) or use -DSAILOR_ALLOW_MISSING_DEPS=ON.")
  endif()
endif()

target_include_directories(SailorLib PUBLIC
	$<BUILD_INTERFACE:${SAILOR_RUNTIME_DIR}>
	$<BUILD_INTERFACE:${SAILOR_EXTERNAL_DIR}>
	$<BUILD_INTERFACE:${REFL_CPP_INCLUDE_DIRS}>
	$<BUILD_INTERFACE:${Stb_INCLUDE_DIR}>
	$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/Sailor/Runtime>
	$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/Sailor/External>
)
target_include_directories(SailorLib PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}
	${TINYGLTF_INCLUDE_DIRS})
target_include_directories(SailorLib SYSTEM PRIVATE
	${MINIAUDIO_INCLUDE_DIRS})

# Definitions
target_compile_features(SailorLib PUBLIC cxx_std_20)
target_compile_definitions(SailorLib PUBLIC GLM_FORCE_CXX11)
target_compile_definitions(SailorLib PUBLIC NOMINMAX)

target_compile_definitions(SailorLib PUBLIC $<$<CONFIG:Debug>:_DEBUG>)
target_compile_definitions(SailorLib PUBLIC $<$<CONFIG:Release>:_SHIPPING>)
target_compile_definitions(SailorLib PRIVATE SAILOR_BUILD_CONFIG="$<CONFIG>")
target_compile_definitions(SailorLib PRIVATE SAILOR_ENGINE_VERSION="${PROJECT_VERSION}")
target_compile_definitions(SailorLib PRIVATE
    SAILOR_ENGINE_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    SAILOR_ENGINE_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    SAILOR_ENGINE_VERSION_PATCH=${PROJECT_VERSION_PATCH})
if(draco_FOUND)
	target_compile_definitions(SailorLib PRIVATE SAILOR_HAS_DRACO)
endif()
if(meshoptimizer_FOUND)
	target_compile_definitions(SailorLib PRIVATE SAILOR_HAS_MESHOPT)
endif()

if(SAILOR_BUILD_TESTS)
  target_sources(SailorLib PRIVATE "${PROJECT_SOURCE_DIR}/Tests/Support/TaskTestApp.cpp")
  # Some public classes contain test-only fields; installed SDK clients need the same layout.
  target_compile_definitions(SailorLib PUBLIC
    SAILOR_SHADER_CACHE_TEST_HOOKS
    SAILOR_FILE_IO_TEST_HOOKS
    SAILOR_GI_BAKE_TEST_HOOKS
    SAILOR_ECS_TEST_HOOKS
    SAILOR_MODEL_IMPORT_TEST_HOOKS)
endif()

target_compile_definitions(SailorLib INTERFACE _SAILOR_IMPORT_)

if(MSVC)
  target_compile_options(SailorLib PUBLIC /permissive-)
  target_compile_options(SailorLib PUBLIC $<$<NOT:$<CONFIG:DEBUG>>:/Oi>)
  target_compile_options(SailorLib PUBLIC $<$<NOT:$<CONFIG:DEBUG>>:/Ot>)
  target_compile_options(SailorLib PUBLIC /GF)
  target_compile_options(SailorLib PUBLIC /arch:AVX2)
  target_compile_options(SailorLib PUBLIC /Zc:wchar_t)
  target_compile_options(SailorLib PUBLIC /Zc:preprocessor)
  target_compile_options(SailorLib PUBLIC /Zc:__cplusplus)
  target_compile_options(SailorLib PUBLIC /external:anglebrackets)
  target_compile_options(SailorLib PUBLIC /external:W0)
  target_compile_options(SailorLib PRIVATE /WX)
  target_compile_options(SailorLib PUBLIC $<$<NOT:$<CONFIG:DEBUG>>:/GT>)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang")
  target_compile_options(SailorLib PUBLIC $<$<NOT:$<CONFIG:DEBUG>>:-O2>)
endif()

if(WIN32)
  target_compile_definitions(SailorLib PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(SailorLib PRIVATE Winmm.lib d3d11.lib dxgi.lib)
endif()

if(APPLE)
	# Xcode enables this implicitly; SDK consumers using other generators must match.
	target_compile_definitions(SailorLib PUBLIC
		$<$<CONFIG:Debug>:_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_DEBUG>)
	find_library(SAILOR_COREAUDIO_FRAMEWORK CoreAudio REQUIRED)
	find_library(SAILOR_AUDIOTOOLBOX_FRAMEWORK AudioToolbox REQUIRED)
	find_library(SAILOR_COCOA_FRAMEWORK Cocoa REQUIRED)
	find_library(SAILOR_COREGRAPHICS_FRAMEWORK CoreGraphics REQUIRED)
	find_library(SAILOR_QUARTZCORE_FRAMEWORK QuartzCore REQUIRED)
	find_library(SAILOR_METAL_FRAMEWORK Metal REQUIRED)
	find_library(SAILOR_IOSURFACE_FRAMEWORK IOSurface REQUIRED)

	target_link_libraries(SailorLib PRIVATE
		${SAILOR_COREAUDIO_FRAMEWORK}
		${SAILOR_AUDIOTOOLBOX_FRAMEWORK}
		${SAILOR_COCOA_FRAMEWORK}
		${SAILOR_COREGRAPHICS_FRAMEWORK}
		${SAILOR_QUARTZCORE_FRAMEWORK}
		${SAILOR_METAL_FRAMEWORK}
		${SAILOR_IOSURFACE_FRAMEWORK})
endif()

if(SAILOR_MEMORY_USE_LOCK_FREE_HEAP_ALLOCATOR_AS_DEFAULT)
  target_compile_definitions(SailorLib PUBLIC SAILOR_MEMORY_USE_LOCK_FREE_HEAP_ALLOCATOR_AS_DEFAULT)
endif()

if(SAILOR_MEMORY_HEAP_DISABLE_FREE)
  target_compile_definitions(SailorLib PUBLIC SAILOR_MEMORY_HEAP_DISABLE_FREE)
endif()

if(SAILOR_BUILD_WITH_RENDER_DOC)
  target_compile_definitions(SailorLib PUBLIC SAILOR_BUILD_WITH_RENDER_DOC)
endif()

set(SAILOR_PACKAGE_NEEDS_TRACY OFF)
if(SAILOR_BUILD_WITH_TRACY_PROFILER)
  target_compile_definitions(SailorLib PUBLIC SAILOR_PROFILING_ENABLE BUILD_WITH_TRACY_PROFILER)
  target_link_libraries(SailorLib PUBLIC Tracy::TracyClient)
  set(SAILOR_PACKAGE_NEEDS_TRACY ON)
endif()

set(SAILOR_PACKAGE_USES_VULKAN OFF)
set(SAILOR_PACKAGE_NEEDS_VULKAN_TARGETS OFF)
if(SAILOR_BUILD_WITH_VULKAN)
  if(WIN32 AND DEFINED ENV{VULKAN_SDK})
    set(SAILOR_VULKAN_SDK_INCLUDE_DIR "$ENV{VULKAN_SDK}/Include")
    if(EXISTS "${SAILOR_VULKAN_SDK_INCLUDE_DIR}/vulkan/vulkan.h" AND
      EXISTS "${SAILOR_VULKAN_SDK_INCLUDE_DIR}/shaderc/shaderc.hpp")
      set(Vulkan_INCLUDE_DIR "${SAILOR_VULKAN_SDK_INCLUDE_DIR}")
    endif()
  endif()

  find_package(Vulkan 1.3 COMPONENTS shaderc_combined QUIET)
  unset(SAILOR_VULKAN_SDK_INCLUDE_DIR)

  set(SAILOR_SHADERC_FALLBACK "")
  set(SAILOR_MOLTENVK_FALLBACK "")
  if(APPLE)
    if(EXISTS "/opt/homebrew/lib/libshaderc_combined.a")
      set(SAILOR_SHADERC_FALLBACK "/opt/homebrew/lib/libshaderc_combined.a")
    endif()
    if(EXISTS "/opt/homebrew/lib/libMoltenVK.dylib")
      set(SAILOR_MOLTENVK_FALLBACK "/opt/homebrew/lib/libMoltenVK.dylib")
    endif()
  endif()
  if(NOT Vulkan_FOUND)
    find_package(Vulkan 1.3 QUIET)
    if(Vulkan_FOUND)
      find_library(SAILOR_SHADERC_FALLBACK NAMES shaderc_combined PATHS /opt/homebrew/lib /usr/local/lib)
    endif()
  endif()

  if(NOT Vulkan_FOUND AND APPLE)
    find_library(SAILOR_MOLTENVK_FALLBACK NAMES MoltenVK PATHS /opt/homebrew/lib /usr/local/lib)
    find_library(SAILOR_SHADERC_FALLBACK NAMES shaderc_combined PATHS /opt/homebrew/lib /usr/local/lib)
    if(SAILOR_MOLTENVK_FALLBACK AND SAILOR_SHADERC_FALLBACK)
      set(Vulkan_FOUND TRUE)
    endif()
  endif()

  if(Vulkan_FOUND AND (TARGET Vulkan::shaderc_combined OR SAILOR_SHADERC_FALLBACK))
    set(SAILOR_PACKAGE_USES_VULKAN ON)
    target_compile_definitions(SailorLib PUBLIC SAILOR_BUILD_WITH_VULKAN)
    if(TARGET Vulkan::Vulkan)
      target_link_libraries(SailorLib PUBLIC Vulkan::Vulkan)
      set(SAILOR_PACKAGE_NEEDS_VULKAN_TARGETS ON)
    elseif(APPLE AND SAILOR_MOLTENVK_FALLBACK)
      target_include_directories(SailorLib PUBLIC
		$<BUILD_INTERFACE:/opt/homebrew/include>
		$<BUILD_INTERFACE:/usr/local/include>)
      target_link_libraries(SailorLib PRIVATE ${SAILOR_MOLTENVK_FALLBACK})
      target_compile_definitions(SailorLib PUBLIC SAILOR_VULKAN_DIRECT_MOLTENVK_FALLBACK)
    endif()

    if(TARGET Vulkan::shaderc_combined)
      target_link_libraries(SailorLib PRIVATE Vulkan::shaderc_combined)
    else()
      target_link_libraries(SailorLib PRIVATE ${SAILOR_SHADERC_FALLBACK})
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      # Distribution shaderc_combined archives leave glslang/SPIRV-Tools external.
      find_package(glslang CONFIG REQUIRED)
      find_package(SPIRV-Tools CONFIG REQUIRED)
      find_package(SPIRV-Tools-opt CONFIG REQUIRED)
      target_link_libraries(SailorLib PRIVATE glslang::SPIRV glslang::glslang SPIRV-Tools-opt SPIRV-Tools-static)
      target_link_options(SailorLib PRIVATE -Wl,--no-undefined)
    endif()
  elseif(SAILOR_ALLOW_MISSING_DEPS)
    message(WARNING "Vulkan SDK 1.3+ with shaderc_combined not found. Vulkan integration is disabled for this configuration.")
  else()
    message(FATAL_ERROR "Vulkan SDK 1.3+ with shaderc_combined is required. Install dependencies (python update_deps.py) or use -DSAILOR_ALLOW_MISSING_DEPS=ON.")
  endif()
endif()

if(SAILOR_VULKAN_SHARE_DEVICE_MEMORY_FOR_STAGING_BUFFERS)
  target_compile_definitions(SailorLib PUBLIC SAILOR_VULKAN_SHARE_DEVICE_MEMORY_FOR_STAGING_BUFFERS)
endif()

if(SAILOR_VULKAN_STAGING_BUFFERS_COMBINE)
  target_compile_definitions(SailorLib PUBLIC SAILOR_VULKAN_COMBINE_STAGING_BUFFERS)
endif()

if(SAILOR_VULKAN_STORE_VERTICES_INDICES_IN_SSBO)
  target_compile_definitions(SailorLib PUBLIC SAILOR_VULKAN_STORE_VERTICES_INDICES_IN_SSBO)
endif()

if(SAILOR_VULKAN_MSAA_IMPACTS_TEXTURE_SAMPLING)
  target_compile_definitions(SailorLib PUBLIC SAILOR_VULKAN_MSAA_IMPACTS_TEXTURE_SAMPLING)
endif()

set_target_properties(SailorLib PROPERTIES PREFIX "")
set_target_properties(SailorLib PROPERTIES DEBUG_POSTFIX "")
set_target_properties(SailorLib PROPERTIES OUTPUT_NAME "Sailor")
set_target_properties(SailorLib PROPERTIES OUTPUT_NAME_DEBUG "Sailor-Debug")
set_target_properties(SailorLib PROPERTIES OUTPUT_NAME_RELEASE "Sailor-Release")
set_target_properties(SailorLib PROPERTIES OUTPUT_NAME_RELWITHDEBINFO "Sailor-RelWithDebInfo")
set_target_properties(SailorLib PROPERTIES OUTPUT_NAME_MINSIZEREL "Sailor-MinSizeRel")

include("${PROJECT_SOURCE_DIR}/CMake/WorkspaceInterface.cmake")
get_target_property(SAILOR_INTERFACE_DEFINITIONS SailorLib INTERFACE_COMPILE_DEFINITIONS)
get_target_property(SAILOR_INTERFACE_OPTIONS SailorLib INTERFACE_COMPILE_OPTIONS)
get_target_property(SAILOR_INTERFACE_FEATURES SailorLib INTERFACE_COMPILE_FEATURES)
get_directory_property(SAILOR_DIRECTORY_DEFINITIONS COMPILE_DEFINITIONS)
set(SAILOR_GENERATED_INCLUDE_DIR "${PROJECT_BINARY_DIR}/Generated")
set(SAILOR_GENERATED_INCLUDE_DIR "${SAILOR_GENERATED_INCLUDE_DIR}" PARENT_SCOPE)
sailor_generate_workspace_interface(SailorLib "${PROJECT_SOURCE_DIR}" "${SAILOR_GENERATED_INCLUDE_DIR}"
    "${SAILOR_INTERFACE_DEFINITIONS}\n${SAILOR_INTERFACE_OPTIONS}\n${SAILOR_INTERFACE_FEATURES}\n${SAILOR_DIRECTORY_DEFINITIONS}")

if(SAILOR_CONFIGURED_WITH_DEPENDENCY_STUBS)
	install(CODE [[
		message(FATAL_ERROR "Sailor cannot be installed from a configuration that uses dependency stubs. Install dependencies and configure again with SAILOR_ALLOW_MISSING_DEPS=OFF.")
	]])
endif()

install(TARGETS SailorLib
	EXPORT SailorTargets
	RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT Runtime
	LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR} COMPONENT Runtime
	ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})

install(FILES "${PROJECT_SOURCE_DIR}/ThirdPartyLicenses.txt" DESTINATION . COMPONENT Runtime)
if(MSVC)
	install(FILES $<TARGET_PDB_FILE:SailorLib> DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT Runtime CONFIGURATIONS Debug OPTIONAL)
endif()

install(DIRECTORY "${SAILOR_RUNTIME_DIR}/"
	DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/Sailor/Runtime"
	FILES_MATCHING
	PATTERN "Protocol/Generated" EXCLUDE
	PATTERN "*.h"
	PATTERN "*.hpp")

install(FILES "${SAILOR_GENERATED_INCLUDE_DIR}/Workspace/WorkspaceInterface.h"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/Sailor/Runtime/Workspace")

install(FILES
	"${SAILOR_EXTERNAL_DIR}/YamlExceptionBoundary.h"
	DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/Sailor/External")

install(FILES
	"${SAILOR_EXTERNAL_DIR}/renderdoc/renderdoc/api/app/renderdoc_app.h"
	DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/Sailor/External/renderdoc/renderdoc/api/app")

set(SAILOR_INSTALL_CMAKEDIR "${CMAKE_INSTALL_LIBDIR}/cmake/Sailor")
configure_package_config_file(
	"${PROJECT_SOURCE_DIR}/CMake/SailorConfig.cmake.in"
	"${CMAKE_CURRENT_BINARY_DIR}/SailorConfig.cmake"
	INSTALL_DESTINATION "${SAILOR_INSTALL_CMAKEDIR}")

write_basic_package_version_file(
	"${CMAKE_CURRENT_BINARY_DIR}/SailorConfigVersion.cmake"
	VERSION "${PROJECT_VERSION}"
	COMPATIBILITY SameMajorVersion)

install(EXPORT SailorTargets
	FILE SailorTargets.cmake
	NAMESPACE Sailor::
	DESTINATION "${SAILOR_INSTALL_CMAKEDIR}")

install(FILES
	"${CMAKE_CURRENT_BINARY_DIR}/SailorConfig.cmake"
	"${CMAKE_CURRENT_BINARY_DIR}/SailorConfigVersion.cmake"
	DESTINATION "${SAILOR_INSTALL_CMAKEDIR}")
