# The player, workspace and reflected types live in one signed Mach-O.
cmake_minimum_required(VERSION 3.24) # LINK_LIBRARY:WHOLE_ARCHIVE
enable_language(OBJCXX)
set(SAILOR_IOS_MOLTENVK "" CACHE PATH "MoltenVK static XCFramework")
set(SAILOR_IOS_SOURCE "" CACHE PATH "Workspace C++ sources")
set(SAILOR_IOS_RESOURCES "" CACHE PATH "Prepared game resources")
set(SAILOR_IOS_PLATFORM_DIR "" CACHE PATH "Workspace iOS resources")
set(SAILOR_IOS_PRIVACY "" CACHE FILEPATH "Combined privacy manifest for the static iOS player")
set(SAILOR_IOS_CONTENT "" CACHE PATH "Workspace assets")
set(SAILOR_IOS_ENGINE_CONTENT "" CACHE PATH "Engine assets")
set(SAILOR_IOS_ASSET_TOOL "" CACHE FILEPATH "Native host executable for packing content archives")
set(SAILOR_IOS_PACKAGE_CACHE "${PROJECT_BINARY_DIR}/Packages" CACHE PATH "Content archive cache")
set(SAILOR_IOS_BUNDLE_ID "org.sailorengine.player" CACHE STRING "iOS bundle identifier")
set(SAILOR_IOS_NAME "Sailor" CACHE STRING "iOS application display name")
set(SAILOR_IOS_MARKETING_VERSION "${PROJECT_VERSION}" CACHE STRING "iOS app version")
set(SAILOR_IOS_BUILD_NUMBER "1" CACHE STRING "iOS build number")
set(SAILOR_IOS_TEAM "" CACHE STRING "Development team for local Xcode signing")
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()
if(NOT CMAKE_OSX_ARCHITECTURES STREQUAL "arm64")
    message(FATAL_ERROR "The iOS player requires -DCMAKE_OSX_ARCHITECTURES=arm64")
endif()

string(TOLOWER "${CMAKE_OSX_SYSROOT}" sdk)
if(sdk MATCHES "iphonesimulator")
    set(mvk_slice "ios-arm64_x86_64-simulator")
    set(supported_os iphonesimulator)
else()
    set(mvk_slice "ios-arm64")
    set(supported_os iphoneos)
endif()
set(mvk_archive "${SAILOR_IOS_MOLTENVK}/${mvk_slice}/libMoltenVK.a")
if(NOT EXISTS "${mvk_archive}")
    message(FATAL_ERROR "Missing ${mvk_archive}. Run build_ios.py to prepare iOS dependencies.")
endif()

foreach(package draco glm imgui imguizmo Jolt magic_enum meshoptimizer miniz nlohmann_json
        TBB unofficial-spirv-reflect unofficial-shaderc VulkanHeaders yaml-cpp)
    find_package(${package} CONFIG REQUIRED)
endforeach()
include("${PROJECT_SOURCE_DIR}/CMake/SailorJolt.cmake")
find_path(REFL_CPP_INCLUDE_DIRS refl.hpp REQUIRED)
find_path(TINYGLTF_INCLUDE_DIRS tiny_gltf.h REQUIRED)
find_path(MINIAUDIO_INCLUDE_DIRS miniaudio.h REQUIRED)
find_path(STB_INCLUDE_DIRS stb_image.h PATH_SUFFIXES stb REQUIRED)

file(GLOB_RECURSE runtime_sources CONFIGURE_DEPENDS "${SAILOR_RUNTIME_DIR}*.cpp")
list(FILTER runtime_sources EXCLUDE REGEX "/(Platform/(Mac|Linux|Web)|Editor|Submodules/EditorRemote|Components/Tests|GraphicsDriver/WebGPU|AssetRegistry/Packaging)/")
list(FILTER runtime_sources EXCLUDE REGEX "/(Platform/Win32/(ConsoleWindow|Window)|Submodules/Editor)\\.cpp$")
# Workspace components can inherit the capture/readback base class.
list(APPEND runtime_sources "${SAILOR_RUNTIME_DIR}Components/Tests/TestCaseComponent.cpp")
set_source_files_properties(Runtime/Physics/JoltJobSystem.cpp PROPERTIES COMPILE_OPTIONS "-fno-rtti")
# miniaudio's iOS backend configures an AVAudioSession.
set_source_files_properties(Runtime/Audio/AudioSystem.cpp PROPERTIES LANGUAGE OBJCXX)

if(XCODE AND supported_os STREQUAL "iphoneos")
    # The player dSYM needs debug information from both static libraries too.
    add_compile_options("$<$<CONFIG:Release>:-g>")
    # Retain CMake's product layout for Run. Xcode overrides BUILD_DIR for Archive.
    set(CMAKE_XCODE_ATTRIBUTE_SYMROOT "${PROJECT_BINARY_DIR}")
endif()

# Xcode disambiguates duplicate source basenames in its archive file lists.
# Direct object expansion would request a non-existent Material.o.
add_library(SailorLib STATIC ${runtime_sources})
set_property(TARGET SailorLib PROPERTY OBJCXX_STANDARD 20)
add_library(Sailor::Runtime ALIAS SailorLib)
target_compile_features(SailorLib PUBLIC cxx_std_20)
target_include_directories(SailorLib PUBLIC Runtime External "${REFL_CPP_INCLUDE_DIRS}" "${STB_INCLUDE_DIRS}")
target_include_directories(SailorLib SYSTEM PRIVATE "${MINIAUDIO_INCLUDE_DIRS}" "${TINYGLTF_INCLUDE_DIRS}")
target_compile_definitions(SailorLib PUBLIC
    SAILOR_IOS SAILOR_BUILD_WITH_VULKAN NOMINMAX GLM_FORCE_CXX11
    # Both iOS triplets ship a release Jolt library. Match its ABI in a debug player.
    $<$<CONFIG:Debug>:JPH_NO_DEBUG>
    $<$<CONFIG:Release>:_SHIPPING> $<$<CONFIG:Debug>:_DEBUG>
    $<$<BOOL:${SAILOR_MEMORY_USE_LOCK_FREE_HEAP_ALLOCATOR_AS_DEFAULT}>:SAILOR_MEMORY_USE_LOCK_FREE_HEAP_ALLOCATOR_AS_DEFAULT>
    $<$<BOOL:${SAILOR_VULKAN_STAGING_BUFFERS_COMBINE}>:SAILOR_VULKAN_COMBINE_STAGING_BUFFERS>
    $<$<BOOL:${SAILOR_VULKAN_STORE_VERTICES_INDICES_IN_SSBO}>:SAILOR_VULKAN_STORE_VERTICES_INDICES_IN_SSBO>)
target_compile_definitions(SailorLib PRIVATE
    SAILOR_HAS_DRACO SAILOR_HAS_MESHOPT SAILOR_BUILD_CONFIG="$<CONFIG>"
    SAILOR_ENGINE_VERSION="${PROJECT_VERSION}" SAILOR_ENGINE_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    SAILOR_ENGINE_VERSION_MINOR=${PROJECT_VERSION_MINOR} SAILOR_ENGINE_VERSION_PATCH=${PROJECT_VERSION_PATCH})
target_link_libraries(SailorLib PUBLIC
    yaml-cpp::yaml-cpp nlohmann_json::nlohmann_json magic_enum::magic_enum imgui::imgui glm::glm
    TBB::tbb unofficial::spirv-reflect Vulkan::Headers Jolt::Jolt
    miniz::miniz draco::draco imguizmo::imguizmo meshoptimizer::meshoptimizer
    unofficial::shaderc::shaderc "${mvk_archive}")
foreach(framework UIKit Foundation CoreFoundation QuartzCore Metal CoreGraphics IOSurface CoreVideo
        AudioToolbox CoreAudio AVFoundation GameController CoreMotion)
    find_library(SAILOR_IOS_${framework} ${framework} REQUIRED)
    target_link_libraries(SailorLib PUBLIC "${SAILOR_IOS_${framework}}")
endforeach()
include("${PROJECT_SOURCE_DIR}/CMake/WorkspaceInterface.cmake")
get_target_property(definitions SailorLib INTERFACE_COMPILE_DEFINITIONS)
sailor_generate_workspace_interface(SailorLib "${PROJECT_SOURCE_DIR}" "${PROJECT_BINARY_DIR}/Generated"
    "${definitions}|${CMAKE_OSX_SYSROOT}|${CMAKE_OSX_DEPLOYMENT_TARGET}")

if(SAILOR_IOS_SOURCE)
    file(GLOB_RECURSE logic CONFIGURE_DEPENDS "${SAILOR_IOS_SOURCE}/*.cpp" "${SAILOR_IOS_SOURCE}/*.mm")
    if(NOT logic)
        message(FATAL_ERROR "No workspace sources under ${SAILOR_IOS_SOURCE}")
    endif()
    target_compile_definitions(SailorLib PRIVATE SAILOR_STATIC_WORKSPACE)
    add_library(SailorIOSLogic STATIC ${logic})
    set_property(TARGET SailorIOSLogic PROPERTY OBJCXX_STANDARD 20)
    target_link_libraries(SailorIOSLogic PRIVATE Sailor::Runtime)
    target_include_directories(SailorIOSLogic PRIVATE "${SAILOR_IOS_SOURCE}")
    target_compile_definitions(SailorIOSLogic PRIVATE SAILOR_WORKSPACE_MODULE SAILOR_WORKSPACE_MODULE_EXPORTS)
endif()

if(SAILOR_BUILD_EXECUTABLE)
    if(XCODE)
        set(SAILOR_IOS_PLIST_IDENTIFIER "$(PRODUCT_BUNDLE_IDENTIFIER)")
        set(SAILOR_IOS_PLIST_VERSION "$(MARKETING_VERSION)")
        set(SAILOR_IOS_PLIST_BUILD "$(CURRENT_PROJECT_VERSION)")
        # Xcode writes UIDeviceFamily using TARGETED_DEVICE_FAMILY.
        set(SAILOR_IOS_PLIST_DEVICES "")
    else()
        set(SAILOR_IOS_PLIST_IDENTIFIER "${SAILOR_IOS_BUNDLE_ID}")
        set(SAILOR_IOS_PLIST_VERSION "${SAILOR_IOS_MARKETING_VERSION}")
        set(SAILOR_IOS_PLIST_BUILD "${SAILOR_IOS_BUILD_NUMBER}")
        set(SAILOR_IOS_PLIST_DEVICES "<key>UIDeviceFamily</key><array><integer>1</integer></array>")
    endif()
    string(REPLACE "&" "&amp;" SAILOR_IOS_NAME "${SAILOR_IOS_NAME}")
    string(REPLACE "<" "&lt;" SAILOR_IOS_NAME "${SAILOR_IOS_NAME}")
    string(REPLACE ">" "&gt;" SAILOR_IOS_NAME "${SAILOR_IOS_NAME}")
    add_executable(SailorPlayer MACOSX_BUNDLE Exec/iOS/Main.mm Exec/iOS/PlayerView.mm)
    if(SAILOR_IOS_PRIVACY)
        target_sources(SailorPlayer PRIVATE "${SAILOR_IOS_PRIVACY}")
        set_source_files_properties("${SAILOR_IOS_PRIVACY}" PROPERTIES MACOSX_PACKAGE_LOCATION "Resources")
    endif()
    if(SAILOR_IOS_PLATFORM_DIR)
        set(catalog "${SAILOR_IOS_PLATFORM_DIR}/Assets.xcassets")
        if(XCODE AND EXISTS "${catalog}/AppIcon.appiconset/Contents.json")
            target_sources(SailorPlayer PRIVATE "${catalog}")
            set_source_files_properties("${catalog}" PROPERTIES
                MACOSX_PACKAGE_LOCATION "Resources" XCODE_EXPLICIT_FILE_TYPE "folder.assetcatalog")
            set_target_properties(SailorPlayer PROPERTIES XCODE_ATTRIBUTE_ASSETCATALOG_COMPILER_APPICON_NAME AppIcon)
        endif()
        # System prompts need native strings even when all game content is in archives.
        file(GLOB localized_info CONFIGURE_DEPENDS
            "${SAILOR_IOS_PLATFORM_DIR}/*.lproj/InfoPlist.strings"
            "${SAILOR_IOS_PLATFORM_DIR}/*.lproj/Controls.strings")
        foreach(strings IN LISTS localized_info)
            # Xcode preserves the source .lproj component automatically.
            set(destination "Resources")
            if(NOT XCODE)
                get_filename_component(folder "${strings}" DIRECTORY)
                get_filename_component(locale "${folder}" NAME)
                string(APPEND destination "/${locale}")
            endif()
            target_sources(SailorPlayer PRIVATE "${strings}")
            set_source_files_properties("${strings}" PROPERTIES MACOSX_PACKAGE_LOCATION "${destination}")
        endforeach()
    endif()
    set_target_properties(SailorPlayer PROPERTIES
        OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES
        MACOSX_BUNDLE_INFO_PLIST "${PROJECT_SOURCE_DIR}/Exec/iOS/Info.plist.in"
        XCODE_ATTRIBUTE_TARGETED_DEVICE_FAMILY "1"
        XCODE_ATTRIBUTE_SUPPORTED_PLATFORMS "${supported_os}"
        XCODE_ATTRIBUTE_ENABLE_USER_SCRIPT_SANDBOXING NO
        XCODE_GENERATE_SCHEME YES
        XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${SAILOR_IOS_BUNDLE_ID}"
        XCODE_ATTRIBUTE_MARKETING_VERSION "${SAILOR_IOS_MARKETING_VERSION}"
        XCODE_ATTRIBUTE_CURRENT_PROJECT_VERSION "${SAILOR_IOS_BUILD_NUMBER}"
        XCODE_ATTRIBUTE_SUPPORTS_MACCATALYST NO)
    if(XCODE AND supported_os STREQUAL "iphoneos")
        # Archive otherwise strips the engine and game before dsymutil sees them.
        set_target_properties(SailorLib PROPERTIES XCODE_ATTRIBUTE_STRIP_INSTALLED_PRODUCT NO)
        if(TARGET SailorIOSLogic)
            set_target_properties(SailorIOSLogic PROPERTIES XCODE_ATTRIBUTE_STRIP_INSTALLED_PRODUCT NO)
        endif()
        # Xcode recognises an app archive when the player is the sole installed product.
        set_target_properties(SailorPlayer PROPERTIES
            XCODE_ATTRIBUTE_SKIP_INSTALL NO
            XCODE_ATTRIBUTE_INSTALL_PATH "$(LOCAL_APPS_DIR)"
            # Keep Archive symlinks out of the Run directory and collect the matching dSYM.
            XCODE_ATTRIBUTE_CONFIGURATION_BUILD_DIR "$(BUILD_DIR)/$(CONFIGURATION)$(EFFECTIVE_PLATFORM_NAME)")
    endif()
    if(SAILOR_IOS_TEAM)
        set_target_properties(SailorPlayer PROPERTIES XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "${SAILOR_IOS_TEAM}")
    endif()
    target_compile_options(SailorPlayer PRIVATE -fobjc-arc)
    # Keep component registrations that are reached only through reflection.
    target_link_libraries(SailorPlayer PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,SailorLib>")
    if(TARGET SailorIOSLogic)
        target_link_libraries(SailorPlayer PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,SailorIOSLogic>")
        set_property(TARGET SailorPlayer PROPERTY LINK_LIBRARY_OVERRIDE_SailorLib WHOLE_ARCHIVE)
    endif()
    if(SAILOR_IOS_RESOURCES)
        if(NOT IS_DIRECTORY "${SAILOR_IOS_CONTENT}" OR NOT IS_DIRECTORY "${SAILOR_IOS_ENGINE_CONTENT}")
            message(FATAL_ERROR "Both iOS content directories are required.")
        endif()
        find_program(SAILOR_IOS_PYTHON python3 REQUIRED NO_CMAKE_FIND_ROOT_PATH)
        set(copy_game "${SAILOR_IOS_PYTHON}" "${PROJECT_SOURCE_DIR}/Exec/iOS/Bundle.py"
            --metadata "${SAILOR_IOS_RESOURCES}" --content "${SAILOR_IOS_CONTENT}"
            --engine "${SAILOR_IOS_ENGINE_CONTENT}")
        if(SAILOR_IOS_ASSET_TOOL)
            list(APPEND copy_game --tool "${SAILOR_IOS_ASSET_TOOL}" --cache "${SAILOR_IOS_PACKAGE_CACHE}")
        endif()
        if(XCODE)
            # Xcode must re-sign after an asset-only rebuild even when the Mach-O is unchanged.
            add_custom_command(TARGET SailorPlayer POST_BUILD COMMAND ${copy_game}
                BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/$(CONFIGURATION)$(EFFECTIVE_PLATFORM_NAME)/$(WRAPPER_NAME)/Game"
                COMMENT "Copying iOS game assets before code signing" VERBATIM)
        else()
            add_custom_target(SailorIOSBundle ALL
                COMMAND ${copy_game} --app "$<TARGET_BUNDLE_DIR:SailorPlayer>"
                DEPENDS SailorPlayer COMMENT "Copying iOS game assets" VERBATIM)
        endif()
    endif()
endif()
