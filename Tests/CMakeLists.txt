find_package(ixwebsocket CONFIG QUIET)
find_package(imgui CONFIG REQUIRED)
find_package(magic_enum CONFIG REQUIRED)
find_package(Jolt CONFIG REQUIRED)
include("${PROJECT_SOURCE_DIR}/CMake/SailorJolt.cmake")
find_package(Threads REQUIRED)
find_package(miniz CONFIG REQUIRED)

add_executable(FileSystemTests FileSystemTests.cpp)
target_compile_features(FileSystemTests PRIVATE cxx_std_20)
target_include_directories(FileSystemTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(FileSystemTests PRIVATE Sailor::Runtime Threads::Threads)
add_test(NAME FileSystemTests COMMAND FileSystemTests)
set_tests_properties(FileSystemTests PROPERTIES TIMEOUT 30)

add_executable(ArchiveFileSystemTests ArchiveFileSystemTests.cpp)
target_compile_features(ArchiveFileSystemTests PRIVATE cxx_std_20)
target_include_directories(ArchiveFileSystemTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(ArchiveFileSystemTests PRIVATE Sailor::Runtime miniz::miniz Threads::Threads)
add_test(NAME ArchiveFileSystemTests COMMAND ArchiveFileSystemTests)
set_tests_properties(ArchiveFileSystemTests PROPERTIES TIMEOUT 30)

if(TARGET SailorExec)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME ArchiveCommandLineTests
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/ArchiveCommandLineTests.py $<TARGET_FILE:SailorExec>)
    set_tests_properties(ArchiveCommandLineTests PROPERTIES TIMEOUT 90)
    if(APPLE)
        add_test(NAME IOSBuildTests
            COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/IOSBuildTests.py $<TARGET_FILE:SailorExec>)
        set_tests_properties(IOSBuildTests PROPERTIES TIMEOUT 90)
    endif()
endif()

add_executable(SpinLockTests SpinLockTests.cpp)
target_compile_features(SpinLockTests PRIVATE cxx_std_20)
target_include_directories(SpinLockTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(SpinLockTests PRIVATE Threads::Threads magic_enum::magic_enum)
add_test(NAME SpinLockTests COMMAND SpinLockTests)
set_tests_properties(SpinLockTests PROPERTIES TIMEOUT 20)

add_executable(ImGuiDrawDataSnapshotTests ImGuiDrawDataSnapshotTests.cpp)
target_compile_features(ImGuiDrawDataSnapshotTests PRIVATE cxx_std_20)
target_include_directories(ImGuiDrawDataSnapshotTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(ImGuiDrawDataSnapshotTests PRIVATE Sailor::Runtime imgui::imgui)
add_test(NAME ImGuiDrawDataSnapshotTests COMMAND ImGuiDrawDataSnapshotTests)

add_executable(InputContractTests InputContractTests.cpp)
if(APPLE)
    target_sources(InputContractTests PRIVATE "${SAILOR_RUNTIME_DIR}/Platform/iOS/Window.cpp")
endif()
target_compile_features(InputContractTests PRIVATE cxx_std_20)
target_include_directories(InputContractTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(InputContractTests PRIVATE Sailor::Runtime)
add_test(NAME InputContractTests COMMAND InputContractTests)
set_tests_properties(InputContractTests PROPERTIES TIMEOUT 20)

add_executable(ConsoleInputTests ConsoleInputTests.cpp)
target_compile_features(ConsoleInputTests PRIVATE cxx_std_20)
target_include_directories(ConsoleInputTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(ConsoleInputTests PRIVATE Sailor::Runtime Threads::Threads)
add_test(NAME ConsoleInputTests COMMAND ConsoleInputTests)
set_tests_properties(ConsoleInputTests PROPERTIES TIMEOUT 20)

if(NOT TARGET ixwebsocket::ixwebsocket)
    add_library(ixwebsocket::ixwebsocket INTERFACE IMPORTED)
endif()

if(WIN32)
    find_package(VulkanLoader CONFIG REQUIRED)

    function(sailor_stage_workspace_test_runtime target)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_RUNTIME_DLLS:${target}>
                $<TARGET_FILE:Vulkan::Loader>
                $<TARGET_FILE_DIR:${target}>
            COMMAND_EXPAND_LISTS
            VERBATIM
        )
    endfunction()

    sailor_stage_workspace_test_runtime(FileSystemTests)
    sailor_stage_workspace_test_runtime(ArchiveFileSystemTests)

    add_executable(WindowsWindowSizingTests
        WindowsWindowSizingTests.cpp
        "${PROJECT_SOURCE_DIR}/Exec/SailorEngine.manifest"
    )
    target_compile_features(WindowsWindowSizingTests PRIVATE cxx_std_20)
    target_include_directories(WindowsWindowSizingTests PRIVATE ${SAILOR_RUNTIME_DIR})
    target_link_libraries(WindowsWindowSizingTests PRIVATE Sailor::Runtime)
    sailor_stage_workspace_test_runtime(WindowsWindowSizingTests)
    add_test(NAME WindowsWindowSizingTests COMMAND WindowsWindowSizingTests)
endif()

add_executable(RemoteViewportFoundationTests
    RemoteViewportFoundationTests.cpp
)

add_executable(RemoteViewportContractTests
    RemoteViewportContractTests.cpp
)

add_executable(RemoteViewportRuntimeTests
    RemoteViewportRuntimeTests.cpp
)

add_executable(EditorEngineProtocolTests
    EditorEngineProtocolTestMain.cpp
)
# Generated messages belong to SailorLib. Run typed assertions there without
# exporting protobuf classes or registering their descriptors in another module.
target_sources(SailorLib PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/EditorEngineProtocolTests.cpp")
# Viewport interactions must use the engine's ImGuizmo state and internal editor
# mutations. Export only the test entry point across the Windows DLL boundary.
target_sources(SailorLib PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/EditorViewportCommandTests.cpp")

# Keep this executable wire-only. Compiling editor_engine.pb.cc here as well
# as inside SailorLib registers the same descriptors twice when both modules
# share the dynamic protobuf runtime on Windows.
add_executable(EditorEngineWebSocketServerTests
    EditorEngineWebSocketServerTests.cpp
)

add_executable(SmartPointerTests
    SmartPointerTests.cpp
)

add_executable(InstanceIdContractTests
    InstanceIdContractTests.cpp
)

add_executable(YamlUtilsContractTests
    YamlUtilsContractTests.cpp
)

# Drive the same C++ package writer from the editor contract tests, without a browser or SDK.
add_executable(AssetPackageFixture AssetPackageFixture.cpp
    ${SAILOR_RUNTIME_DIR}/AssetRegistry/Packaging/AssetPackage.cpp
    ${SAILOR_RUNTIME_DIR}/AssetRegistry/Packaging/ModelPackage.cpp
    ${SAILOR_RUNTIME_DIR}/AssetRegistry/Packaging/TexturePackage.cpp
    ${SAILOR_RUNTIME_DIR}/AssetRegistry/Packaging/ShaderPackage.cpp)
target_link_libraries(AssetPackageFixture PRIVATE Sailor::Runtime)
target_compile_definitions(AssetPackageFixture PRIVATE STB_IMAGE_STATIC STB_IMAGE_IMPLEMENTATION)
if(WIN32)
    sailor_stage_workspace_test_runtime(AssetPackageFixture)
endif()

foreach(suite IN ITEMS EcsLifecycleContractTests ScenePublicationContractTests PrefabDocumentContractTests ReflectionProbeContractTests)
    add_executable(${suite} ${suite}.cpp)
    target_compile_features(${suite} PRIVATE cxx_std_20)
    target_include_directories(${suite} PRIVATE ${SAILOR_RUNTIME_DIR})
    target_link_libraries(${suite} PRIVATE Sailor::Runtime)
    add_test(NAME ${suite} COMMAND ${suite})
    set_tests_properties(${suite} PROPERTIES TIMEOUT 30)
    if(WIN32)
        sailor_stage_workspace_test_runtime(${suite})
    endif()
endforeach()

add_executable(AnimationEcsContractTests AnimationEcsContractTests.cpp)
target_compile_features(AnimationEcsContractTests PRIVATE cxx_std_20)
target_include_directories(AnimationEcsContractTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(AnimationEcsContractTests PRIVATE Sailor::Runtime)
add_test(NAME AnimationEcsContractTests COMMAND AnimationEcsContractTests)
set_tests_properties(AnimationEcsContractTests PROPERTIES TIMEOUT 30)
if(WIN32)
    sailor_stage_workspace_test_runtime(AnimationEcsContractTests)
endif()

add_executable(BoundsContractTests
    BoundsContractTests.cpp
)

add_executable(MathContractTests MathContractTests.cpp)
target_compile_features(MathContractTests PRIVATE cxx_std_20)
target_include_directories(MathContractTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(MathContractTests PRIVATE Sailor::Runtime)
add_test(NAME MathContractTests COMMAND MathContractTests)
if(WIN32)
    sailor_stage_workspace_test_runtime(MathContractTests)
endif()

add_executable(TimerContractTests TimerContractTests.cpp)
target_compile_features(TimerContractTests PRIVATE cxx_std_20)
target_include_directories(TimerContractTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(TimerContractTests PRIVATE Sailor::Runtime Threads::Threads)
add_test(NAME TimerContractTests COMMAND TimerContractTests)
if(WIN32)
    sailor_stage_workspace_test_runtime(TimerContractTests)
endif()

add_executable(StringUtilsTests StringUtilsTests.cpp)
target_compile_features(StringUtilsTests PRIVATE cxx_std_20)
target_include_directories(StringUtilsTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(StringUtilsTests PRIVATE Sailor::Runtime)
add_test(NAME StringUtilsTests COMMAND StringUtilsTests)
set_tests_properties(StringUtilsTests PROPERTIES TIMEOUT 10)
if(WIN32)
    sailor_stage_workspace_test_runtime(StringUtilsTests)
endif()

add_executable(ReflectionRecordTests ReflectionRecordTests.cpp)
target_compile_features(ReflectionRecordTests PRIVATE cxx_std_20)
target_include_directories(ReflectionRecordTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(ReflectionRecordTests PRIVATE Sailor::Runtime)
add_test(NAME ReflectionRecordTests COMMAND ReflectionRecordTests)
set_tests_properties(ReflectionRecordTests PROPERTIES TIMEOUT 10)
if(WIN32)
    sailor_stage_workspace_test_runtime(ReflectionRecordTests)
endif()

add_executable(ProfilingTextTests ProfilingTextTests.cpp)
target_compile_features(ProfilingTextTests PRIVATE cxx_std_20)
target_compile_definitions(ProfilingTextTests PRIVATE SAILOR_PROFILING_ENABLE BUILD_WITH_TRACY_PROFILER)
target_include_directories(ProfilingTextTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/Fixtures/Profiling" ${SAILOR_RUNTIME_DIR})
target_link_libraries(ProfilingTextTests PRIVATE Threads::Threads magic_enum::magic_enum)
add_test(NAME ProfilingTextTests COMMAND ProfilingTextTests)

add_executable(AssetTypeContractTests AssetTypeContractTests.cpp)
target_compile_features(AssetTypeContractTests PRIVATE cxx_std_20)
target_include_directories(AssetTypeContractTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(AssetTypeContractTests PRIVATE Sailor::Runtime)
add_test(NAME AssetTypeContractTests COMMAND AssetTypeContractTests)
set_tests_properties(AssetTypeContractTests PROPERTIES TIMEOUT 20)
if(WIN32)
    sailor_stage_workspace_test_runtime(AssetTypeContractTests)
endif()

add_executable(ContainerContractTests ContainerContractTests.cpp)
target_compile_features(ContainerContractTests PRIVATE cxx_std_20)
target_include_directories(ContainerContractTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(ContainerContractTests PRIVATE Sailor::Runtime)
add_test(NAME ContainerContractTests COMMAND ContainerContractTests)
if(WIN32)
    sailor_stage_workspace_test_runtime(ContainerContractTests)
endif()

add_executable(BlockAllocatorTests BlockAllocatorTests.cpp)
target_compile_features(BlockAllocatorTests PRIVATE cxx_std_20)
target_include_directories(BlockAllocatorTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(BlockAllocatorTests PRIVATE Sailor::Runtime)
add_test(NAME BlockAllocatorTests COMMAND BlockAllocatorTests)
if(WIN32)
    sailor_stage_workspace_test_runtime(BlockAllocatorTests)
endif()

add_executable(RendererTimingTests RendererTimingTests.cpp)
target_compile_features(RendererTimingTests PRIVATE cxx_std_20)
target_include_directories(RendererTimingTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(RendererTimingTests PRIVATE Sailor::Runtime)
add_test(NAME RendererTimingTests COMMAND RendererTimingTests)
if(WIN32)
    sailor_stage_workspace_test_runtime(RendererTimingTests)
endif()

add_executable(EnvironmentCacheTests EnvironmentCacheTests.cpp)
target_compile_features(EnvironmentCacheTests PRIVATE cxx_std_20)
target_include_directories(EnvironmentCacheTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(EnvironmentCacheTests PRIVATE Sailor::Runtime)
add_test(NAME EnvironmentCacheTests COMMAND EnvironmentCacheTests)
if(WIN32)
    sailor_stage_workspace_test_runtime(EnvironmentCacheTests)
endif()

add_executable(GraphicsSettingsTests GraphicsSettingsTests.cpp)
target_compile_features(GraphicsSettingsTests PRIVATE cxx_std_20)
target_include_directories(GraphicsSettingsTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(GraphicsSettingsTests PRIVATE Sailor::Runtime)
add_test(NAME GraphicsSettingsTests COMMAND GraphicsSettingsTests)
if(WIN32)
    sailor_stage_workspace_test_runtime(GraphicsSettingsTests)
endif()

add_executable(RHISubmissionTests RHISubmissionTests.cpp)
target_compile_features(RHISubmissionTests PRIVATE cxx_std_20)
target_include_directories(RHISubmissionTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(RHISubmissionTests PRIVATE Sailor::Runtime)
add_test(NAME RHISubmissionTests COMMAND RHISubmissionTests)
set_tests_properties(RHISubmissionTests PROPERTIES TIMEOUT 30)
if(WIN32)
    sailor_stage_workspace_test_runtime(RHISubmissionTests)
endif()

add_executable(FrameGraphAssetTests FrameGraphAssetTests.cpp)
target_compile_features(FrameGraphAssetTests PRIVATE cxx_std_20)
target_compile_definitions(FrameGraphAssetTests PRIVATE SAILOR_TEST_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
target_include_directories(FrameGraphAssetTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(FrameGraphAssetTests PRIVATE Sailor::Runtime)
add_test(NAME FrameGraphAssetTests COMMAND FrameGraphAssetTests)
if(WIN32)
    sailor_stage_workspace_test_runtime(FrameGraphAssetTests)
endif()

add_executable(ConcurrentContainerTests ConcurrentContainerTests.cpp)
target_compile_features(ConcurrentContainerTests PRIVATE cxx_std_20)
target_include_directories(ConcurrentContainerTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(ConcurrentContainerTests PRIVATE Sailor::Runtime Threads::Threads)
add_test(NAME ConcurrentContainerTests COMMAND ConcurrentContainerTests)
set_tests_properties(ConcurrentContainerTests PROPERTIES TIMEOUT 30)
if(WIN32)
    sailor_stage_workspace_test_runtime(ConcurrentContainerTests)
endif()

add_executable(LandscapeStreamingTests
    LandscapeStreamingTests.cpp
)

add_executable(TaskContractTests TaskContractTests.cpp)
target_compile_features(TaskContractTests PRIVATE cxx_std_20)
target_include_directories(TaskContractTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(TaskContractTests PRIVATE Sailor::Runtime Threads::Threads)
add_test(NAME TaskContractTests COMMAND TaskContractTests)
set_tests_properties(TaskContractTests PROPERTIES TIMEOUT 60)
if(WIN32)
    sailor_stage_workspace_test_runtime(TaskContractTests)
endif()

add_executable(JoltJobSystemTests
    JoltJobSystemTests.cpp
    ${SAILOR_RUNTIME_DIR}/Physics/JoltJobSystem.cpp
    ${SAILOR_RUNTIME_DIR}/Physics/JoltJobDispatch.cpp
)
target_compile_features(JoltJobSystemTests PRIVATE cxx_std_20)
target_include_directories(JoltJobSystemTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(JoltJobSystemTests PRIVATE Sailor::Runtime Jolt::Jolt)
# Only the Jolt vtable implementation needs the library's no-RTTI ABI.
if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC" OR
    CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    set_source_files_properties(${SAILOR_RUNTIME_DIR}/Physics/JoltJobSystem.cpp
        PROPERTIES COMPILE_OPTIONS "/GR-")
else()
    set_source_files_properties(${SAILOR_RUNTIME_DIR}/Physics/JoltJobSystem.cpp
        PROPERTIES COMPILE_OPTIONS "-fno-rtti")
endif()
add_test(NAME JoltJobSystemTests COMMAND JoltJobSystemTests)
set_tests_properties(JoltJobSystemTests PROPERTIES TIMEOUT 30)
if(WIN32)
    sailor_stage_workspace_test_runtime(JoltJobSystemTests)
endif()

add_executable(GpuCullingContractTests
    GpuCullingContractTests.cpp
)

add_executable(RHISceneVirtualizationTests
    RHISceneVirtualizationTests.cpp
)

add_executable(ModelImporterContractTests
    ModelImporterContractTests.cpp
    ${SAILOR_RUNTIME_DIR}/AssetRegistry/Model/ModelLodCache.cpp
)

# Compile the production generator without the runtime's private meshoptimizer definition.
add_executable(ModelLodWithoutMeshoptTests
    ModelLodWithoutMeshoptTests.cpp
    ${SAILOR_RUNTIME_DIR}/AssetRegistry/Model/ModelLodGeneration.cpp
    ${SAILOR_RUNTIME_DIR}/AssetRegistry/Model/ModelLodCache.cpp
)
target_compile_features(ModelLodWithoutMeshoptTests PRIVATE cxx_std_20)
target_include_directories(ModelLodWithoutMeshoptTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(ModelLodWithoutMeshoptTests PRIVATE Sailor::Runtime)
add_test(NAME ModelLodWithoutMeshoptTests COMMAND ModelLodWithoutMeshoptTests)
set_tests_properties(ModelLodWithoutMeshoptTests PROPERTIES TIMEOUT 30)
if(WIN32)
    sailor_stage_workspace_test_runtime(ModelLodWithoutMeshoptTests)
endif()

add_executable(AnimationSamplingContractTests
    AnimationSamplingContractTests.cpp
)

add_executable(VulkanDescriptorCacheTests
    VulkanDescriptorCacheTests.cpp
)

add_executable(VulkanRenderPassTests VulkanRenderPassTests.cpp)
target_compile_features(VulkanRenderPassTests PRIVATE cxx_std_20)
target_include_directories(VulkanRenderPassTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(VulkanRenderPassTests PRIVATE Sailor::Runtime)
add_test(NAME VulkanRenderPassTests COMMAND VulkanRenderPassTests)
if(WIN32)
    sailor_stage_workspace_test_runtime(VulkanRenderPassTests)
endif()

add_executable(PathTracerImageTests PathTracerImageTests.cpp)
target_compile_features(PathTracerImageTests PRIVATE cxx_std_20)
target_include_directories(PathTracerImageTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(PathTracerImageTests PRIVATE Sailor::Runtime)
add_test(NAME PathTracerImageTests COMMAND PathTracerImageTests)
set_tests_properties(PathTracerImageTests PROPERTIES TIMEOUT 30)
if(WIN32)
    sailor_stage_workspace_test_runtime(PathTracerImageTests)
endif()

add_executable(ModelBlasInstancingTests ModelBlasInstancingTests.cpp)
target_compile_features(ModelBlasInstancingTests PRIVATE cxx_std_20)
target_include_directories(ModelBlasInstancingTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(ModelBlasInstancingTests PRIVATE Sailor::Runtime)
add_test(NAME ModelBlasInstancingTests COMMAND ModelBlasInstancingTests)
set_tests_properties(ModelBlasInstancingTests PROPERTIES TIMEOUT 30)
if(WIN32)
    sailor_stage_workspace_test_runtime(ModelBlasInstancingTests)
endif()

add_executable(VulkanSubmissionTests
    VulkanSubmissionTests.cpp
    AnimationShadowCommandTests.cpp
    WorldLifecycleCommandTests.cpp
    WorldStreamingCommandTests.cpp
    PathTracerCommandTests.cpp
    GIProbesCommandTests.cpp
    RuntimeGIProbesTaskTests.cpp
    TextureImporterCommandTests.cpp
    MaterialImporterCommandTests.cpp
    MaterialPreviewCommandTests.cpp
    AudioCommandTests.cpp
    LogCommandTests.cpp
    EditorSimulationTests.cpp
    ModelLodCommandTests.cpp
    LandscapeCommandTests.cpp
    PrefabImporterCommandTests.cpp
    FrameGraphNodeCommandTests.cpp
    PostProcessingCommandTests.cpp
    GIResolveCommandTests.cpp
    EditorReadbackCommandTests.cpp
    ShaderInterfaceCommandTests.cpp
    ${SAILOR_RUNTIME_DIR}/AssetRegistry/Model/ModelLodCache.cpp
)
target_compile_features(VulkanSubmissionTests PRIVATE cxx_std_20)
target_include_directories(VulkanSubmissionTests PRIVATE ${SAILOR_RUNTIME_DIR} ${PROJECT_SOURCE_DIR}/Lib)
target_link_libraries(VulkanSubmissionTests PRIVATE Sailor::Runtime ixwebsocket::ixwebsocket)
add_library(ImGuiWorkspaceFixture SHARED ImGuiWorkspaceFixture.cpp)
target_compile_features(ImGuiWorkspaceFixture PRIVATE cxx_std_20)
target_include_directories(ImGuiWorkspaceFixture PRIVATE ${SAILOR_RUNTIME_DIR})
target_compile_definitions(ImGuiWorkspaceFixture PRIVATE SAILOR_WORKSPACE_MODULE SAILOR_WORKSPACE_MODULE_EXPORTS)
# Link the module's ImGui before the runtime, matching a separately linked workspace.
target_link_libraries(ImGuiWorkspaceFixture PRIVATE imgui::imgui Sailor::Runtime)
add_dependencies(VulkanSubmissionTests ImGuiWorkspaceFixture)
target_compile_definitions(VulkanSubmissionTests PRIVATE
    SAILOR_IMGUI_FIXTURE_PATH="$<TARGET_FILE:ImGuiWorkspaceFixture>"
)
if(APPLE)
    find_package(Protobuf CONFIG REQUIRED)
    target_sources(VulkanSubmissionTests PRIVATE Support/MacViewportPresentation.mm)
    add_library(VulkanCapabilityOverrides SHARED Support/VulkanCapabilityOverrides.cpp)
    target_link_libraries(VulkanCapabilityOverrides PRIVATE Sailor::Runtime)
    get_target_property(sailor_runtime_definitions Sailor::Runtime INTERFACE_COMPILE_DEFINITIONS)
    if("SAILOR_VULKAN_DIRECT_MOLTENVK_FALLBACK" IN_LIST sailor_runtime_definitions)
        target_link_libraries(VulkanCapabilityOverrides PRIVATE Sailor::Vulkan)
        target_link_libraries(VulkanSubmissionTests PRIVATE Sailor::Vulkan)
    endif()
    target_link_libraries(VulkanSubmissionTests PRIVATE VulkanCapabilityOverrides protobuf::libprotobuf "-framework IOSurface" "-framework CoreFoundation"
        "-framework QuartzCore" "-framework Metal" "-framework Foundation")
endif()
# GPU scenarios are explicit command-line modes; default CTest needs no device.
add_test(NAME VulkanSubmissionTests COMMAND VulkanSubmissionTests)
set_tests_properties(VulkanSubmissionTests PROPERTIES TIMEOUT 30)
if(WIN32)
    target_sources(VulkanSubmissionTests PRIVATE
        ${SAILOR_RUNTIME_DIR}/Submodules/EditorRemote/RemoteViewportWindowsNative.cpp)
    target_link_libraries(VulkanSubmissionTests PRIVATE d3d11 dxgi)
    sailor_stage_workspace_test_runtime(VulkanSubmissionTests)
endif()

add_executable(EditorViewportControllerContractTests
    EditorViewportControllerContractTests.cpp
)

add_executable(SkyComponentContractTests
    SkyComponentContractTests.cpp
)

add_executable(PhysicsRuntimeTests
    PhysicsRuntimeTests.cpp
)

add_executable(SoftBodyTests
    SoftBodyTests.cpp
)

add_executable(SchedulerShutdownTests
    SchedulerShutdownTests.cpp
)

add_executable(AudioContractTests
    AudioContractTests.cpp
)

add_executable(GpuFrameTimeQueryTests
    GpuFrameTimeQueryTests.cpp
)

add_executable(GlobalIlluminationContractTests
    GlobalIlluminationContractTests.cpp
)

add_executable(RuntimeGIProbesPublicationTests RuntimeGIProbesPublicationTests.cpp)
target_compile_features(RuntimeGIProbesPublicationTests PRIVATE cxx_std_20)
target_include_directories(RuntimeGIProbesPublicationTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(RuntimeGIProbesPublicationTests PRIVATE Sailor::Runtime Threads::Threads)
add_test(NAME RuntimeGIProbesPublicationTests COMMAND RuntimeGIProbesPublicationTests)
set_tests_properties(RuntimeGIProbesPublicationTests PROPERTIES TIMEOUT 30)
if(WIN32)
    sailor_stage_workspace_test_runtime(RuntimeGIProbesPublicationTests)
endif()

add_executable(GlobalIlluminationLayoutTests GlobalIlluminationLayoutTests.cpp)
target_compile_features(GlobalIlluminationLayoutTests PRIVATE cxx_std_20)
target_include_directories(GlobalIlluminationLayoutTests PRIVATE ${SAILOR_RUNTIME_DIR})
target_link_libraries(GlobalIlluminationLayoutTests PRIVATE Sailor::Runtime)
add_test(NAME GlobalIlluminationLayoutTests COMMAND GlobalIlluminationLayoutTests)
set_tests_properties(GlobalIlluminationLayoutTests PROPERTIES TIMEOUT 30)
if(WIN32)
    sailor_stage_workspace_test_runtime(GlobalIlluminationLayoutTests)
endif()

add_library(WorkspaceModuleFixture SHARED
    WorkspaceModuleFixture.cpp
)

add_library(WorkspaceModuleIncompatibleFixture SHARED
    WorkspaceModuleIncompatibleFixture.cpp
)

add_library(WorkspaceModuleMissingEntryFixture SHARED
    WorkspaceModuleMissingEntryFixture.cpp
)
target_include_directories(WorkspaceModuleMissingEntryFixture PRIVATE ${SAILOR_GENERATED_INCLUDE_DIR})
add_dependencies(WorkspaceModuleMissingEntryFixture SailorLibWorkspaceInterface)

set(SAILOR_WORKSPACE_INTERFACE_ID "stale-test-interface")
configure_file("${PROJECT_SOURCE_DIR}/CMake/WorkspaceInterface.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/StaleSdk/Workspace/WorkspaceInterface.h" @ONLY)
add_library(WorkspaceModuleInterfaceMismatchFixture SHARED WorkspaceModuleInterfaceMismatchFixture.cpp)
target_link_libraries(WorkspaceModuleInterfaceMismatchFixture PRIVATE Sailor::Runtime)
target_include_directories(WorkspaceModuleInterfaceMismatchFixture BEFORE PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/StaleSdk")
target_compile_definitions(WorkspaceModuleInterfaceMismatchFixture PRIVATE SAILOR_WORKSPACE_MODULE_EXPORTS)
set_target_properties(WorkspaceModuleInterfaceMismatchFixture PROPERTIES OUTPUT_NAME InterfaceMismatchFixture)

add_library(WorkspaceModuleReloadFixture SHARED WorkspaceModuleFixture.cpp)
target_link_libraries(WorkspaceModuleReloadFixture PRIVATE Sailor::Runtime)
target_compile_definitions(WorkspaceModuleReloadFixture PRIVATE
    SAILOR_WORKSPACE_MODULE SAILOR_WORKSPACE_MODULE_EXPORTS SAILOR_TEST_RELOADED_WORKSPACE)
set_target_properties(WorkspaceModuleReloadFixture PROPERTIES OUTPUT_NAME ReloadedWorkspaceFixture)

function(add_workspace_invalid_fixture target mode)
    add_library(${target} SHARED WorkspaceModuleInvalidFixture.cpp)
    target_compile_definitions(${target} PRIVATE
        SAILOR_WORKSPACE_MODULE SAILOR_WORKSPACE_MODULE_EXPORTS
        SAILOR_TEST_WORKSPACE_INVALID_CASE=${mode})
    target_link_libraries(${target} PRIVATE Sailor::Runtime)
endfunction()

add_workspace_invalid_fixture(WorkspaceModuleInvalidEnumDefaultFixture 1)
add_workspace_invalid_fixture(WorkspaceModuleInvalidNestedEnumDefaultFixture 2)
add_workspace_invalid_fixture(WorkspaceModuleInvalidListEnumDefaultFixture 3)
add_workspace_invalid_fixture(WorkspaceModuleInvalidShadowedPropertyFixture 4)
add_workspace_invalid_fixture(WorkspaceModuleInvalidTypeSizeFixture 5)
add_workspace_invalid_fixture(WorkspaceModuleInvalidTypeAlignmentFixture 6)
add_workspace_invalid_fixture(WorkspaceModuleInvalidMissingTypeInfoFixture 7)
add_workspace_invalid_fixture(WorkspaceModuleInvalidMissingFactoryFixture 8)
add_workspace_invalid_fixture(WorkspaceModuleInvalidDescriptorSizeFixture 9)
add_workspace_invalid_fixture(WorkspaceModuleInvalidHierarchyFixture 10)
add_workspace_invalid_fixture(WorkspaceModuleInvalidDuplicateTypeFixture 11)
add_workspace_invalid_fixture(WorkspaceModuleInvalidApiVersionFixture 12)

add_executable(WorkspaceModuleContractTests
    WorkspaceModuleContractTests.cpp
    WorkspaceModuleFixture.cpp
)

add_executable(WorkspaceModuleRuntimeTests
    WorkspaceModuleRuntimeTests.cpp
)

add_executable(WorkspaceModuleCatalogHost WorkspaceModuleCatalogHost.cpp)
target_link_libraries(WorkspaceModuleCatalogHost PRIVATE Sailor::Runtime)
# Source-workspace builds reuse Binaries; keep this host beside its matching runtime.
set_target_properties(WorkspaceModuleCatalogHost PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
if(WIN32)
    sailor_stage_workspace_test_runtime(WorkspaceModuleCatalogHost)
endif()

add_executable(WorkspaceContextTests
    WorkspaceContextTests.cpp
)

add_executable(WorkspaceCacheContractTests
    WorkspaceCacheContractTests.cpp
)

add_executable(AssetCacheContractTests
    AssetCacheContractTests.cpp
)

add_executable(ShaderCacheArtifactTests
    ShaderCacheArtifactTests.cpp
)

add_executable(AssetMountDiscoveryTests
    AssetMountDiscoveryTests.cpp
    ${SAILOR_RUNTIME_DIR}/AssetRegistry/AssetMountDiscovery.cpp
)

add_executable(RemoteViewportWindowsTransportTests
    RemoteViewportWindowsTransportTests.cpp
)

if(APPLE)
    add_executable(MacWindowThreadingTests
        MacWindowThreadingTests.mm
    )

    add_executable(RemoteViewportMacTransportTests
        RemoteViewportMacTransportTests.cpp
        Support/MacViewportTestSource.mm
        ${SAILOR_RUNTIME_DIR}/Submodules/EditorRemote/RemoteViewportMacNativeBridge.mm
    )

    add_executable(RemoteViewportMacNativeBridgeTests
        RemoteViewportMacNativeBridgeTests.mm
        Support/MacViewportTestSource.mm
        ${SAILOR_RUNTIME_DIR}/Submodules/EditorRemote/RemoteViewportMacNativeBridge.mm
    )
endif()

target_compile_features(RemoteViewportFoundationTests PRIVATE cxx_std_20)
target_compile_features(RemoteViewportContractTests PRIVATE cxx_std_20)
target_compile_features(RemoteViewportRuntimeTests PRIVATE cxx_std_20)
target_compile_features(EditorEngineProtocolTests PRIVATE cxx_std_20)
target_compile_features(EditorEngineWebSocketServerTests PRIVATE cxx_std_20)
target_compile_features(SmartPointerTests PRIVATE cxx_std_20)
target_compile_features(InstanceIdContractTests PRIVATE cxx_std_20)
target_compile_features(YamlUtilsContractTests PRIVATE cxx_std_20)
target_compile_features(BoundsContractTests PRIVATE cxx_std_20)
target_compile_features(LandscapeStreamingTests PRIVATE cxx_std_20)
target_compile_features(GpuCullingContractTests PRIVATE cxx_std_20)
target_compile_definitions(GpuCullingContractTests PRIVATE
    SAILOR_TEST_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
)
target_compile_features(RHISceneVirtualizationTests PRIVATE cxx_std_20)
target_compile_features(ModelImporterContractTests PRIVATE cxx_std_20)
target_compile_features(AnimationSamplingContractTests PRIVATE cxx_std_20)
target_compile_features(VulkanDescriptorCacheTests PRIVATE cxx_std_20)
target_compile_features(EditorViewportControllerContractTests PRIVATE cxx_std_20)
target_compile_features(SkyComponentContractTests PRIVATE cxx_std_20)
target_compile_features(PhysicsRuntimeTests PRIVATE cxx_std_20)
target_compile_features(SoftBodyTests PRIVATE cxx_std_20)
target_compile_features(SchedulerShutdownTests PRIVATE cxx_std_20)
target_compile_features(AudioContractTests PRIVATE cxx_std_20)
target_compile_features(GpuFrameTimeQueryTests PRIVATE cxx_std_20)
target_compile_features(GlobalIlluminationContractTests PRIVATE cxx_std_20)
target_compile_definitions(GlobalIlluminationContractTests PRIVATE
    SAILOR_TEST_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
)
target_compile_features(WorkspaceModuleFixture PRIVATE cxx_std_20)
target_compile_features(WorkspaceModuleIncompatibleFixture PRIVATE cxx_std_20)
target_compile_features(WorkspaceModuleMissingEntryFixture PRIVATE cxx_std_20)
target_compile_features(WorkspaceModuleContractTests PRIVATE cxx_std_20)
target_compile_features(WorkspaceModuleRuntimeTests PRIVATE cxx_std_20)
target_compile_features(WorkspaceContextTests PRIVATE cxx_std_20)
target_compile_features(WorkspaceCacheContractTests PRIVATE cxx_std_20)
target_compile_features(AssetCacheContractTests PRIVATE cxx_std_20)
target_compile_features(ShaderCacheArtifactTests PRIVATE cxx_std_20)
target_compile_definitions(ShaderCacheArtifactTests PRIVATE
    SAILOR_TEST_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
)
target_compile_features(AssetMountDiscoveryTests PRIVATE cxx_std_20)
target_compile_definitions(WorkspaceModuleFixture PRIVATE
    SAILOR_WORKSPACE_MODULE
    SAILOR_WORKSPACE_MODULE_EXPORTS
)
target_compile_definitions(WorkspaceModuleContractTests PRIVATE
    SAILOR_WORKSPACE_MODULE
)
target_compile_definitions(WorkspaceModuleRuntimeTests PRIVATE
    SAILOR_WORKSPACE_MODULE
)
target_compile_definitions(WorkspaceModuleIncompatibleFixture PRIVATE
    SAILOR_WORKSPACE_NO_ENTRY_POINT_DECLARATIONS
    SAILOR_WORKSPACE_MODULE_EXPORTS
)
target_compile_definitions(WorkspaceModuleMissingEntryFixture PRIVATE
    SAILOR_WORKSPACE_NO_ENTRY_POINT_DECLARATIONS
    SAILOR_WORKSPACE_MODULE_EXPORTS
)
target_link_libraries(WorkspaceModuleFixture PRIVATE Sailor::Runtime)
target_link_libraries(WorkspaceModuleIncompatibleFixture PRIVATE Sailor::Runtime)
target_link_libraries(RemoteViewportFoundationTests PRIVATE Sailor::Runtime)
target_link_libraries(RemoteViewportContractTests PRIVATE Sailor::Runtime)
target_link_libraries(RemoteViewportRuntimeTests PRIVATE Sailor::Runtime)
target_link_libraries(EditorEngineProtocolTests PRIVATE Sailor::Runtime)
target_link_libraries(EditorEngineWebSocketServerTests PRIVATE
    Sailor::Runtime
    ixwebsocket::ixwebsocket
)
target_link_libraries(SmartPointerTests PRIVATE Sailor::Runtime)
target_link_libraries(InstanceIdContractTests PRIVATE Sailor::Runtime)
target_link_libraries(YamlUtilsContractTests PRIVATE Sailor::Runtime)
target_link_libraries(BoundsContractTests PRIVATE Sailor::Runtime)
target_link_libraries(LandscapeStreamingTests PRIVATE Sailor::Runtime)
target_link_libraries(GpuCullingContractTests PRIVATE Sailor::Runtime)
target_link_libraries(RHISceneVirtualizationTests PRIVATE Sailor::Runtime)
target_link_libraries(ModelImporterContractTests PRIVATE Sailor::Runtime)
target_link_libraries(AnimationSamplingContractTests PRIVATE Sailor::Runtime)
target_link_libraries(VulkanDescriptorCacheTests PRIVATE Sailor::Runtime)
target_link_libraries(EditorViewportControllerContractTests PRIVATE Sailor::Runtime)
target_link_libraries(SkyComponentContractTests PRIVATE Sailor::Runtime)
target_link_libraries(PhysicsRuntimeTests PRIVATE Sailor::Runtime)
target_link_libraries(SoftBodyTests PRIVATE Sailor::Runtime)
target_link_libraries(SchedulerShutdownTests PRIVATE Sailor::Runtime)
target_link_libraries(AudioContractTests PRIVATE Sailor::Runtime)
target_link_libraries(GpuFrameTimeQueryTests PRIVATE Sailor::Runtime)
target_link_libraries(GlobalIlluminationContractTests PRIVATE Sailor::Runtime)
target_link_libraries(AssetMountDiscoveryTests PRIVATE Sailor::Runtime)
target_link_libraries(WorkspaceModuleContractTests PRIVATE
    Sailor::Runtime
)
target_link_libraries(WorkspaceModuleRuntimeTests PRIVATE Sailor::Runtime)
target_link_libraries(WorkspaceContextTests PRIVATE Sailor::Runtime)
target_link_libraries(WorkspaceCacheContractTests PRIVATE Sailor::Runtime)
target_link_libraries(AssetCacheContractTests PRIVATE Sailor::Runtime)
target_link_libraries(ShaderCacheArtifactTests PRIVATE Sailor::Runtime)
add_dependencies(WorkspaceModuleRuntimeTests
    WorkspaceModuleFixture
    WorkspaceModuleIncompatibleFixture
    WorkspaceModuleMissingEntryFixture
    WorkspaceModuleInterfaceMismatchFixture
    WorkspaceModuleReloadFixture
    WorkspaceModuleInvalidEnumDefaultFixture
    WorkspaceModuleInvalidNestedEnumDefaultFixture
    WorkspaceModuleInvalidListEnumDefaultFixture
    WorkspaceModuleInvalidShadowedPropertyFixture
    WorkspaceModuleInvalidTypeSizeFixture
    WorkspaceModuleInvalidTypeAlignmentFixture
    WorkspaceModuleInvalidMissingTypeInfoFixture
    WorkspaceModuleInvalidMissingFactoryFixture
    WorkspaceModuleInvalidDescriptorSizeFixture
    WorkspaceModuleInvalidHierarchyFixture
    WorkspaceModuleInvalidDuplicateTypeFixture
    WorkspaceModuleInvalidApiVersionFixture
)
set_target_properties(WorkspaceModuleFixture PROPERTIES OUTPUT_NAME WorkspaceFixture)
set_target_properties(WorkspaceModuleIncompatibleFixture PROPERTIES OUTPUT_NAME IncompatibleFixture)
set_target_properties(WorkspaceModuleMissingEntryFixture PROPERTIES OUTPUT_NAME MissingEntryFixture)
if(WIN32)
    sailor_stage_workspace_test_runtime(ImGuiDrawDataSnapshotTests)
    sailor_stage_workspace_test_runtime(InputContractTests)
    sailor_stage_workspace_test_runtime(ConsoleInputTests)
    sailor_stage_workspace_test_runtime(WorkspaceModuleContractTests)
    sailor_stage_workspace_test_runtime(WorkspaceModuleRuntimeTests)
    sailor_stage_workspace_test_runtime(WorkspaceContextTests)
    sailor_stage_workspace_test_runtime(WorkspaceCacheContractTests)
    sailor_stage_workspace_test_runtime(AssetCacheContractTests)
    sailor_stage_workspace_test_runtime(ShaderCacheArtifactTests)
    sailor_stage_workspace_test_runtime(BoundsContractTests)
    sailor_stage_workspace_test_runtime(LandscapeStreamingTests)
    sailor_stage_workspace_test_runtime(GpuCullingContractTests)
    sailor_stage_workspace_test_runtime(ModelImporterContractTests)
    sailor_stage_workspace_test_runtime(VulkanDescriptorCacheTests)
    sailor_stage_workspace_test_runtime(EditorViewportControllerContractTests)
    sailor_stage_workspace_test_runtime(SkyComponentContractTests)
    sailor_stage_workspace_test_runtime(PhysicsRuntimeTests)
    sailor_stage_workspace_test_runtime(SoftBodyTests)
    sailor_stage_workspace_test_runtime(SchedulerShutdownTests)
    sailor_stage_workspace_test_runtime(AudioContractTests)
    sailor_stage_workspace_test_runtime(GpuFrameTimeQueryTests)
    sailor_stage_workspace_test_runtime(GlobalIlluminationContractTests)
    sailor_stage_workspace_test_runtime(RemoteViewportRuntimeTests)
    sailor_stage_workspace_test_runtime(EditorEngineProtocolTests)
    sailor_stage_workspace_test_runtime(EditorEngineWebSocketServerTests)
endif()
target_compile_features(RemoteViewportWindowsTransportTests PRIVATE cxx_std_20)
target_link_libraries(RemoteViewportWindowsTransportTests PRIVATE Sailor::Runtime)
if(APPLE)
    target_compile_features(MacWindowThreadingTests PRIVATE cxx_std_20)
    target_compile_features(RemoteViewportMacTransportTests PRIVATE cxx_std_20)
    target_compile_features(RemoteViewportMacNativeBridgeTests PRIVATE cxx_std_20)
    target_link_libraries(MacWindowThreadingTests PRIVATE Sailor::Runtime)
    target_link_libraries(RemoteViewportMacTransportTests PRIVATE Sailor::Runtime)
endif()
target_include_directories(RemoteViewportFoundationTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(RemoteViewportContractTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(RemoteViewportRuntimeTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(EditorEngineProtocolTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
    ${PROJECT_SOURCE_DIR}/Lib
)
target_include_directories(EditorEngineWebSocketServerTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
    ${PROJECT_SOURCE_DIR}/Lib
)
target_include_directories(SmartPointerTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(InstanceIdContractTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(YamlUtilsContractTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(BoundsContractTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(LandscapeStreamingTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(GpuCullingContractTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(RHISceneVirtualizationTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(ModelImporterContractTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(AnimationSamplingContractTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(VulkanDescriptorCacheTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(EditorViewportControllerContractTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(SkyComponentContractTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(PhysicsRuntimeTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(SoftBodyTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(SchedulerShutdownTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(AudioContractTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(GpuFrameTimeQueryTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(GlobalIlluminationContractTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(WorkspaceModuleFixture PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(WorkspaceModuleIncompatibleFixture PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(WorkspaceModuleMissingEntryFixture PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(WorkspaceModuleContractTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(WorkspaceModuleRuntimeTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(WorkspaceContextTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(WorkspaceCacheContractTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(AssetCacheContractTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(ShaderCacheArtifactTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(AssetMountDiscoveryTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)
target_include_directories(RemoteViewportWindowsTransportTests PRIVATE
    ${SAILOR_RUNTIME_DIR}
)

if(APPLE)
    target_include_directories(MacWindowThreadingTests PRIVATE
        ${SAILOR_RUNTIME_DIR}
    )
    target_include_directories(RemoteViewportMacTransportTests PRIVATE
        ${SAILOR_RUNTIME_DIR}
    )
    target_include_directories(RemoteViewportMacNativeBridgeTests PRIVATE
        ${SAILOR_RUNTIME_DIR}
    )
    target_link_libraries(MacWindowThreadingTests PRIVATE
        "-framework Cocoa"
        "-framework CoreGraphics"
        "-framework QuartzCore")
    target_link_libraries(RemoteViewportMacTransportTests PRIVATE
        "-framework Cocoa"
        "-framework QuartzCore"
        "-framework Metal"
        "-framework IOSurface")
    target_link_libraries(RemoteViewportMacNativeBridgeTests PRIVATE
        Sailor::Runtime
        "-framework Cocoa"
        "-framework QuartzCore"
        "-framework Metal"
        "-framework IOSurface")
endif()

add_test(
    NAME RemoteViewportFoundationTests
    COMMAND RemoteViewportFoundationTests
)

add_test(
    NAME RemoteViewportContractTests
    COMMAND RemoteViewportContractTests
)

add_test(
    NAME RemoteViewportRuntimeTests
    COMMAND RemoteViewportRuntimeTests
)

add_test(
    NAME EditorEngineProtocolTests
    COMMAND EditorEngineProtocolTests
)

add_test(
    NAME EditorEngineWebSocketServerTests
    COMMAND EditorEngineWebSocketServerTests
)

add_test(
    NAME EditorEngineWebSocketLateStopTests
    COMMAND EditorEngineWebSocketServerTests
        --late-stop-after-static-teardown
)

add_test(
    NAME SmartPointerTests
    COMMAND SmartPointerTests
)

add_test(
    NAME InstanceIdContractTests
    COMMAND InstanceIdContractTests
)

add_test(
    NAME YamlUtilsContractTests
    COMMAND YamlUtilsContractTests
)

add_test(
    NAME BoundsContractTests
    COMMAND BoundsContractTests
)

add_test(
    NAME LandscapeStreamingTests
    COMMAND LandscapeStreamingTests
)

add_test(
    NAME GpuCullingContractTests
    COMMAND GpuCullingContractTests
)

add_test(
    NAME RHISceneVirtualizationTests
    COMMAND RHISceneVirtualizationTests
)

add_test(
    NAME ModelImporterContractTests
    COMMAND ModelImporterContractTests
)

add_test(
    NAME AnimationSamplingContractTests
    COMMAND AnimationSamplingContractTests
)

add_test(
    NAME VulkanDescriptorCacheTests
    COMMAND VulkanDescriptorCacheTests
)

add_test(
    NAME EditorViewportControllerContractTests
    COMMAND EditorViewportControllerContractTests
)

add_test(
    NAME SkyComponentContractTests
    COMMAND SkyComponentContractTests
)

add_test(
    NAME PhysicsRuntimeTests
    COMMAND PhysicsRuntimeTests
)

add_test(
    NAME SoftBodyTests
    COMMAND SoftBodyTests
)

add_test(
    NAME SchedulerShutdownTests
    COMMAND SchedulerShutdownTests
)

add_test(
    NAME AudioContractTests
    COMMAND AudioContractTests
)

add_test(
    NAME GpuFrameTimeQueryTests
    COMMAND GpuFrameTimeQueryTests
)

add_test(
    NAME GlobalIlluminationContractTests
    COMMAND GlobalIlluminationContractTests
)

add_test(
    NAME WorkspaceModuleContractTests
    COMMAND WorkspaceModuleContractTests
)

add_test(
    NAME WorkspaceContextTests
    COMMAND WorkspaceContextTests
)

add_test(
    NAME WorkspaceCacheContractTests
    COMMAND WorkspaceCacheContractTests
)

add_test(
    NAME AssetCacheContractTests
    COMMAND AssetCacheContractTests
)

add_test(
    NAME ShaderCacheArtifactTests
    COMMAND ShaderCacheArtifactTests
)

add_test(
    NAME AssetMountDiscoveryTests
    COMMAND AssetMountDiscoveryTests "${PROJECT_SOURCE_DIR}/Content"
)

add_test(
    NAME WorkspaceModuleRuntimeTests
    COMMAND WorkspaceModuleRuntimeTests
        $<TARGET_FILE:WorkspaceModuleFixture>
        $<TARGET_FILE:WorkspaceModuleIncompatibleFixture>
        $<TARGET_FILE:WorkspaceModuleMissingEntryFixture>
        $<TARGET_FILE:WorkspaceModuleInterfaceMismatchFixture>
        $<TARGET_FILE:WorkspaceModuleReloadFixture>
        $<TARGET_FILE:WorkspaceModuleInvalidEnumDefaultFixture>
        $<TARGET_FILE:WorkspaceModuleInvalidNestedEnumDefaultFixture>
        $<TARGET_FILE:WorkspaceModuleInvalidListEnumDefaultFixture>
        $<TARGET_FILE:WorkspaceModuleInvalidShadowedPropertyFixture>
        $<TARGET_FILE:WorkspaceModuleInvalidTypeSizeFixture>
        $<TARGET_FILE:WorkspaceModuleInvalidTypeAlignmentFixture>
        $<TARGET_FILE:WorkspaceModuleInvalidMissingTypeInfoFixture>
        $<TARGET_FILE:WorkspaceModuleInvalidMissingFactoryFixture>
        $<TARGET_FILE:WorkspaceModuleInvalidDescriptorSizeFixture>
        $<TARGET_FILE:WorkspaceModuleInvalidHierarchyFixture>
        $<TARGET_FILE:WorkspaceModuleInvalidDuplicateTypeFixture>
        $<TARGET_FILE:WorkspaceModuleInvalidApiVersionFixture>
        $<CONFIG>
)
add_test(NAME WorkspaceInterfaceTests
    COMMAND ${CMAKE_COMMAND}
        -DSAILOR_SOURCE_DIR=${PROJECT_SOURCE_DIR}
        -DTEST_BINARY_DIR=${CMAKE_CURRENT_BINARY_DIR}/WorkspaceInterfaceTests
        -DTEST_GENERATOR=${CMAKE_GENERATOR}
        -DTEST_PLATFORM=${CMAKE_GENERATOR_PLATFORM}
        -P "${CMAKE_CURRENT_SOURCE_DIR}/WorkspaceInterfaceTests.cmake")
set_tests_properties(
    WorkspaceContextTests
    WorkspaceCacheContractTests
    AssetCacheContractTests
    ShaderCacheArtifactTests
    AssetMountDiscoveryTests
    WorkspaceModuleContractTests
    WorkspaceModuleRuntimeTests
    SmartPointerTests
    InstanceIdContractTests
    BoundsContractTests
    LandscapeStreamingTests
    GpuCullingContractTests
    RHISceneVirtualizationTests
    ModelImporterContractTests
    AnimationSamplingContractTests
    VulkanDescriptorCacheTests
    VulkanRenderPassTests
    EditorViewportControllerContractTests
    SkyComponentContractTests
    PhysicsRuntimeTests
    SoftBodyTests
    SchedulerShutdownTests
    AudioContractTests
    GpuFrameTimeQueryTests
    EditorEngineProtocolTests
    EditorEngineWebSocketServerTests
    EditorEngineWebSocketLateStopTests
    PROPERTIES TIMEOUT 30
)
set_tests_properties(WorkspaceModuleRuntimeTests PROPERTIES TIMEOUT 90)
# This suite also compiles production shader permutations. Windows CI can exceed
# the short cache-contract timeout while those compilations are still progressing.
set_tests_properties(ShaderCacheArtifactTests PROPERTIES TIMEOUT 120)

if(WIN32 AND CMAKE_VERSION VERSION_GREATER_EQUAL "3.22" AND VCPKG_INSTALLED_DIR AND VCPKG_TARGET_TRIPLET)
    set_tests_properties(
        WorkspaceContextTests
        WorkspaceCacheContractTests
        AssetCacheContractTests
        ShaderCacheArtifactTests
        GpuFrameTimeQueryTests
        WorkspaceModuleContractTests
        WorkspaceModuleRuntimeTests
        PROPERTIES ENVIRONMENT_MODIFICATION
            "Path=path_list_prepend:${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/$<IF:$<CONFIG:Debug>,debug/bin,bin>"
    )
endif()

add_test(
    NAME RemoteViewportWindowsTransportTests
    COMMAND RemoteViewportWindowsTransportTests
)
set_tests_properties(
    RemoteViewportFoundationTests
    RemoteViewportContractTests
    RemoteViewportRuntimeTests
    RemoteViewportWindowsTransportTests
    PROPERTIES TIMEOUT 30
)

if(APPLE)
    add_test(
        NAME MacWindowThreadingTests
        COMMAND MacWindowThreadingTests
    )
    set_tests_properties(MacWindowThreadingTests PROPERTIES TIMEOUT 15)

    add_test(
        NAME RemoteViewportMacTransportTests
        COMMAND RemoteViewportMacTransportTests
    )

    add_test(
        NAME RemoteViewportMacNativeBridgeTests
        COMMAND RemoteViewportMacNativeBridgeTests
    )
    set_tests_properties(
        RemoteViewportMacTransportTests
        RemoteViewportMacNativeBridgeTests
        PROPERTIES TIMEOUT 45
    )
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(LinuxWindowTests LinuxWindowTests.cpp)
    find_package(X11 REQUIRED)
    target_link_libraries(LinuxWindowTests PRIVATE Sailor::Runtime X11::X11)
    find_program(SAILOR_XVFB_RUN xvfb-run)
    if(SAILOR_XVFB_RUN)
        add_test(NAME LinuxWindowTests COMMAND ${SAILOR_XVFB_RUN} -a $<TARGET_FILE:LinuxWindowTests>)
    else()
        add_test(NAME LinuxWindowTests COMMAND LinuxWindowTests)
    endif()
endif()
