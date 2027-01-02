cmake_minimum_required(VERSION 3.21)
project(ORGModuleServices LANGUAGES CXX)
include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(${CMAKE_CURRENT_LIST_DIR}/cmake/ORGCompileShader.cmake)

option(ORG_MODULE_SERVICES_ENABLE_DXC "Build DXC shader compilation support" ON)
option(ORG_MODULE_SERVICES_ENABLE_VULKAN "Enable SPIR-V shader targets" OFF)
option(ORG_MODULE_SERVICES_BUILD_TESTS "Build ORGModuleServices tests" OFF)
option(ORG_MODULE_SERVICES_BUILD_TOOLS "Build ORGModuleServices command line tools" OFF)
option(ORG_MODULE_SERVICES_ENABLE_ASYNC_STATE_GRAPH "Build the shared CPU dependency engine" OFF)
# Dear ImGui's renderer backend (cmake/ImGuiBackend.cmake). ImGui comes from the host; off builds without it.
option(ORG_MODULE_SERVICES_ENABLE_IMGUI "Build the Dear ImGui renderer backend with the host's ImGui" OFF)

# Backend-independent coordination and immutable slot ownership. Kept separate
# from shader/RHI services so CPU-only consumers and tests need no device.
include(${CMAKE_CURRENT_LIST_DIR}/cmake/AsyncRuntime.cmake)
# The thread-pool scheduler and its lanes, which the OpenRenderGraph task service runs on.
include(${CMAKE_CURRENT_LIST_DIR}/cmake/AsyncScheduler.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/cmake/ShaderStore.cmake)
if(ORG_MODULE_SERVICES_ENABLE_ASYNC_STATE_GRAPH)
    include(${CMAKE_CURRENT_LIST_DIR}/cmake/AsyncStateGraph.cmake)
endif()

add_library(ORGModuleServices STATIC
    src/Async/SchedulerTaskService.cpp
    src/BackingPool.cpp
    src/BackingPoolBinding.cpp
    src/BufferImage.cpp
    src/BufferJournal.cpp
    src/Buffers/BufferView.cpp
    src/Buffers/DynamicBuffer.cpp
    src/BuildContext.cpp
    src/BufferChains.cpp
    src/ComposedVersions.cpp
    src/ContentOwners.cpp
    src/GraphJob.cpp
    src/GraphHostBackings.cpp
    src/GrowableBufferSet.cpp
    src/JournaledBufferSet.cpp
    src/Passes/GenerateMipsPass.cpp
    src/Passes/HzbPass.cpp
    src/Passes/LatchCopyPass.cpp
    src/Passes/PrefixSumPass.cpp
    src/Passes/ResolveMultisamplePass.cpp
    src/Passes/UavClearPass.cpp
    src/KeyList.cpp
    src/PipelineCensus.cpp
    src/PipelinePins.cpp
    src/Presenter.cpp
    src/PipelineRegistry.cpp
    src/Programs/ComputeProgram.cpp
    src/Programs/ProgramBuild.cpp
    src/Programs/ProgramService.cpp
    src/Programs/RasterProgram.cpp
    src/PublishedWords.cpp
    src/RecordingPools.cpp
    src/SecondaryListPool.cpp
    src/StagedBuilds.cpp
    src/TexelEncoding.cpp
    src/ShaderReflection.cpp
    src/VersionedBufferBuild.cpp
    src/VersionedBufferGrowth.cpp
    src/VersionedTextureGrowth.cpp
    src/FrameTransients.cpp
    src/Memory/BlockTrim.cpp
    src/Memory/BudgetTarget.cpp
    src/Memory/MemoryShares.cpp
    src/Memory/SlabDrain.cpp
    src/Memory/SlabPool.cpp
    src/Memory/SlabRanges.cpp
    src/Memory/DeviceHeaps.cpp
    src/PipelineCacheSaver.cpp
    src/ViolationPolicy.cpp)
add_library(ORGModuleServices::ORGModuleServices ALIAS ORGModuleServices)
# The module's shaders (the passes', ImGui/ImGuiBackend.h's, RasterProgram's default vertex stage). A host compiles them with its own
# programs and ships this folder's files under "ORGModuleServices/" in its shader folder.
set(ORG_MODULE_SERVICES_SHADER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders" CACHE INTERNAL "ORGModuleServices pass shaders")
# What the CMake projects of render graph modules share is OrgModule.cmake in this folder.
set(ORG_MODULE_SERVICES_CMAKE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/cmake" CACHE INTERNAL "ORGModuleServices CMake scripts")
target_compile_features(ORGModuleServices PUBLIC cxx_std_20)
target_include_directories(ORGModuleServices PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(ORGModuleServices PUBLIC BasicRHI::BasicRHI OpenRenderGraph::OpenRenderGraph ORGModuleServices::ShaderStore
    ORGModuleServices::AsyncScheduler)
target_compile_definitions(ORGModuleServices PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)

if(ORG_MODULE_SERVICES_ENABLE_DXC)
    find_path(ORG_MODULE_SERVICES_DXC_INCLUDE_DIR dxcapi.h
        HINTS
            "${CMAKE_CURRENT_LIST_DIR}/../FidelityFX-SDK/framework/cauldron/framework/libs/dxc/inc"
            "${CMAKE_CURRENT_LIST_DIR}/../../extern/FidelityFX-SDK/framework/cauldron/framework/libs/dxc/inc"
            "$ENV{VULKAN_SDK}/Include/dxc")
    if(ORG_MODULE_SERVICES_DXC_INCLUDE_DIR)
        target_sources(ORGModuleServices PRIVATE src/ShaderCompiler.cpp)
        target_include_directories(ORGModuleServices PRIVATE "${ORG_MODULE_SERVICES_DXC_INCLUDE_DIR}")
        target_compile_definitions(ORGModuleServices PUBLIC ORG_MODULE_SERVICES_HAS_DXC=1)
        # DXIL reflection (ShaderReflection.h) goes through DXC's ID3D12ShaderReflection, a Windows SDK interface.
        if(WIN32)
            target_sources(ORGModuleServices PRIVATE src/DxilReflection.cpp)
            target_compile_definitions(ORGModuleServices PRIVATE ORG_MODULE_SERVICES_DXIL_REFLECTION=1)
            # Reports the local arrays of every DXIL stage in a shader store.
            if(ORG_MODULE_SERVICES_BUILD_TOOLS)
                add_executable(ORGShaderLocalArrays tools/ShaderLocalArrays.cpp)
                target_compile_definitions(ORGShaderLocalArrays PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
                target_link_libraries(ORGShaderLocalArrays PRIVATE ORGModuleServices)
            endif()
        endif()
        if(ORG_MODULE_SERVICES_ENABLE_VULKAN)
            target_compile_definitions(ORGModuleServices PUBLIC ORG_MODULE_SERVICES_HAS_SPIRV=1)
        endif()
    else()
        message(WARNING "ORGModuleServices: dxcapi.h not found; shader compilation support is disabled")
    endif()
endif()

if(ORG_MODULE_SERVICES_ENABLE_IMGUI)
    include(${CMAKE_CURRENT_LIST_DIR}/cmake/ImGuiBackend.cmake)
endif()

if(ORG_MODULE_SERVICES_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests/Async)
    add_subdirectory(tests/Services)
    add_subdirectory(tests/Growth)
    add_subdirectory(tests/Buffers)
    add_subdirectory(tests/Builds)
    add_subdirectory(tests/ShaderStore)
    add_subdirectory(tests/Reflection)
    add_subdirectory(tests/Variables)
    add_subdirectory(tests/Cpu)
    add_subdirectory(tests/Uploads)
    add_subdirectory(tests/Memory)
    add_executable(ORGModuleServicesTests tests/ServicesTests.cpp)
    target_link_libraries(ORGModuleServicesTests PRIVATE ORGModuleServices::ORGModuleServices)
    add_test(NAME ORGModuleServicesTests COMMAND ORGModuleServicesTests)
    # The program service's slots and the programs' environment, without a device.
    add_executable(ORGProgramServiceTests tests/Programs/ProgramServiceTests.cpp)
    target_link_libraries(ORGProgramServiceTests PRIVATE ORGModuleServices::ORGModuleServices)
    target_compile_options(ORGProgramServiceTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME ORGProgramServiceTests COMMAND ORGProgramServiceTests)
    set_tests_properties(ORGProgramServiceTests PROPERTIES TIMEOUT 60)
    add_executable(ORGViolationPolicyTests tests/Policy/ViolationPolicyTests.cpp)
    target_link_libraries(ORGViolationPolicyTests PRIVATE ORGModuleServices::ORGModuleServices)
    add_test(NAME ORGViolationPolicyTests COMMAND ORGViolationPolicyTests)
    if(WIN32)
        # What the presenter does when a swap chain cannot be made or resized, against a fake device. CPU only.
        add_executable(ORGPresenterReplaceTests tests/Present/PresenterReplaceTests.cpp)
        target_link_libraries(ORGPresenterReplaceTests PRIVATE ORGModuleServices::ORGModuleServices)
        target_compile_options(ORGPresenterReplaceTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME ORGPresenterReplaceTests COMMAND ORGPresenterReplaceTests)
        set_tests_properties(ORGPresenterReplaceTests PROPERTIES TIMEOUT 60)
    endif()
    # Indirect run coalescing, run recording and slab ordering, against a fake command list. CPU only.
    add_executable(ORGIndirectRunsTests tests/Passes/IndirectRunsTests.cpp)
    target_link_libraries(ORGIndirectRunsTests PRIVATE ORGModuleServices::ORGModuleServices)
    add_test(NAME ORGIndirectRunsTests COMMAND ORGIndirectRunsTests)
    # Bucket planning and bucketed draw recording, against a fake command list. CPU only.
    add_executable(ORGBucketsTests tests/Passes/BucketsTests.cpp)
    target_link_libraries(ORGBucketsTests PRIVATE ORGModuleServices::ORGModuleServices)
    add_test(NAME ORGBucketsTests COMMAND ORGBucketsTests)
    # Where a described dispatch puts its views in the constants. CPU only.
    add_executable(ORGDispatchPassTests tests/Passes/DispatchPassTests.cpp)
    target_link_libraries(ORGDispatchPassTests PRIVATE ORGModuleServices::ORGModuleServices)
    add_test(NAME ORGDispatchPassTests COMMAND ORGDispatchPassTests)
    # The ImGui backend's device-free parts, when it is built with an ImGui target to link.
    if(TARGET ORGModuleServices::ImGui AND TARGET ${ORG_MODULE_SERVICES_IMGUI_TARGET})
        add_executable(ORGImGuiBackendTests tests/ImGui/ImGuiBackendTests.cpp)
        target_link_libraries(ORGImGuiBackendTests PRIVATE ORGModuleServices::ImGui)
        target_compile_options(ORGImGuiBackendTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME ORGImGuiBackendTests COMMAND ORGImGuiBackendTests)
    endif()
    # Named texture versions and composed sets, against OpenRenderGraph on WARP (D3D12).
    if(WIN32)
        add_executable(ORGNamedVersionsTests tests/Versions/NamedVersionsTests.cpp)
        target_link_libraries(ORGNamedVersionsTests PRIVATE ORGModuleServices::ORGModuleServices d3d12 dxgi)
        target_include_directories(ORGNamedVersionsTests PRIVATE "${OpenRenderGraph_SOURCE_DIR}/tests")
        target_compile_definitions(ORGNamedVersionsTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        if(MSVC)
            target_compile_options(ORGNamedVersionsTests PRIVATE /utf-8)
        endif()
        add_test(NAME ORGNamedVersionsTests COMMAND ORGNamedVersionsTests)
        # Texture versions made, zero-filled on the uploader's copy queue and named, on WARP (D3D12).
        add_executable(ORGTextureVersionsTests tests/Versions/TextureVersionsTests.cpp)
        target_link_libraries(ORGTextureVersionsTests PRIVATE ORGModuleServices::ORGModuleServices d3d12 dxgi)
        target_include_directories(ORGTextureVersionsTests PRIVATE "${OpenRenderGraph_SOURCE_DIR}/tests")
        target_compile_definitions(ORGTextureVersionsTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        if(MSVC)
            target_compile_options(ORGTextureVersionsTests PRIVATE /utf-8)
        endif()
        add_test(NAME ORGTextureVersionsTests COMMAND ORGTextureVersionsTests)
        # A 4x texture cleared through its RTV, resolved by ResolveMultisamplePass through its SRV and read back, on WARP
        # (D3D12). --vulkan and --hardware pick another device. Exit code 77: skipped (no DXC, or no shader model 6.6).
        add_executable(ORGResolveMultisampleTests tests/Passes/ResolveMultisampleTests.cpp)
        target_link_libraries(ORGResolveMultisampleTests PRIVATE ORGModuleServices::ORGModuleServices d3d12 dxgi)
        target_include_directories(ORGResolveMultisampleTests PRIVATE "${OpenRenderGraph_SOURCE_DIR}/tests")
        target_compile_definitions(ORGResolveMultisampleTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
            ORG_SERVICES_TEST_SHADER_DIR="${CMAKE_CURRENT_SOURCE_DIR}/shaders")
        if(MSVC)
            target_compile_options(ORGResolveMultisampleTests PRIVATE /utf-8)
        endif()
        add_test(NAME ORGResolveMultisampleTests COMMAND ORGResolveMultisampleTests)
        set_tests_properties(ORGResolveMultisampleTests PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
        # Texel encodings for value births, against a DirectXMath reference. CPU only.
        add_executable(ORGTexelEncodingTests tests/Versions/TexelEncodingTests.cpp)
        target_link_libraries(ORGTexelEncodingTests PRIVATE ORGModuleServices::ORGModuleServices d3d12 dxgi)
        target_compile_definitions(ORGTexelEncodingTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        add_test(NAME ORGTexelEncodingTests COMMAND ORGTexelEncodingTests)
    endif()
endif()

# Shader slots and per-module shader roots.
# Virtual include prefixes (Programs/ShaderIncludePrefixes.h) are part of the base library: with none registered, every
# source and include resolves as before.
target_sources(ORGModuleServices PRIVATE src/Programs/ShaderIncludePrefixes.cpp)
# ORGModuleServices::ShaderSlots (ShaderSlots/ShaderSlots.h) is the named-slot scanner: it finds a stage's
# ResourceDescriptorIndex(name) calls with tree-sitter and rewrites them to root constant tokens. It is its own target so the
# base library stays free of tree-sitter. It needs the host's tree-sitter runtime (vcpkg port tree-sitter) and the HLSL
# grammar's generated sources, which it compiles.
option(ORG_MODULE_SERVICES_SHADER_SLOTS "Build the named-slot shader scanner (needs tree-sitter and tree-sitter-hlsl)" ON)
# ORGModuleServices::Fx (Fx/) is the FX compiler: it parses FX11-style .fx effects, lowers them to HLSL for BasicRHI's
# bindless ABI, and rewrites FXC-only code DXC rejects. std only, except the rewrites, which parse with tree-sitter.
option(ORG_MODULE_SERVICES_FX "Build the FX compiler (needs tree-sitter and tree-sitter-hlsl)" ON)
set(ORG_MODULE_SERVICES_TREE_SITTER_HLSL_DIR "${CMAKE_CURRENT_LIST_DIR}/../tree-sitter-hlsl" CACHE PATH
    "A tree-sitter-hlsl checkout: the folder holding src/parser.c and src/scanner.c")
if(ORG_MODULE_SERVICES_SHADER_SLOTS OR ORG_MODULE_SERVICES_FX)
    if(NOT TARGET unofficial::tree-sitter::tree-sitter)
        find_package(unofficial-tree-sitter CONFIG QUIET)
    endif()
    if(NOT TARGET unofficial::tree-sitter::tree-sitter)
        message(FATAL_ERROR "ORGModuleServices: ORG_MODULE_SERVICES_SHADER_SLOTS or ORG_MODULE_SERVICES_FX is ON, but tree-sitter "
            "was not found (find_package(unofficial-tree-sitter CONFIG), vcpkg port tree-sitter). Install it, give the target "
            "unofficial::tree-sitter::tree-sitter before this project, or set both options OFF.")
    endif()
    set(_org_tree_sitter_hlsl_src "${ORG_MODULE_SERVICES_TREE_SITTER_HLSL_DIR}/src")
    if(NOT EXISTS "${_org_tree_sitter_hlsl_src}/parser.c" OR NOT EXISTS "${_org_tree_sitter_hlsl_src}/scanner.c")
        message(FATAL_ERROR "ORGModuleServices: ORG_MODULE_SERVICES_TREE_SITTER_HLSL_DIR (${ORG_MODULE_SERVICES_TREE_SITTER_HLSL_DIR}) "
            "has no src/parser.c and src/scanner.c. Point it at a tree-sitter-hlsl checkout, or set "
            "ORG_MODULE_SERVICES_SHADER_SLOTS and ORG_MODULE_SERVICES_FX OFF.")
    endif()
    enable_language(C)
    add_library(ORGTreeSitterHlsl STATIC "${_org_tree_sitter_hlsl_src}/parser.c" "${_org_tree_sitter_hlsl_src}/scanner.c")
    set_target_properties(ORGTreeSitterHlsl PROPERTIES POSITION_INDEPENDENT_CODE ON UNITY_BUILD OFF)
    target_include_directories(ORGTreeSitterHlsl PRIVATE "${_org_tree_sitter_hlsl_src}")
    # Linked statically: tree_sitter_hlsl() is not exported from whatever links it.
    target_compile_definitions(ORGTreeSitterHlsl PRIVATE TREE_SITTER_HIDE_SYMBOLS)
    # Generated code: its warnings are not ours to fix. parser.c's tables are too large for some optimizers' defaults.
    if(MSVC)
        target_compile_options(ORGTreeSitterHlsl PRIVATE /w /utf-8 /bigobj)
    else()
        target_compile_options(ORGTreeSitterHlsl PRIVATE -w)
    endif()
endif()
if(ORG_MODULE_SERVICES_SHADER_SLOTS)
    add_library(ORGShaderSlots STATIC
        src/ShaderSlots/ShaderSlots.cpp
        include/ORGModuleServices/ShaderSlots/ShaderSlots.h)
    add_library(ORGModuleServices::ShaderSlots ALIAS ORGShaderSlots)
    set_target_properties(ORGShaderSlots PROPERTIES EXPORT_NAME ShaderSlots POSITION_INDEPENDENT_CODE ON)
    target_compile_features(ORGShaderSlots PUBLIC cxx_std_20)
    target_include_directories(ORGShaderSlots PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
    target_compile_definitions(ORGShaderSlots PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(ORGShaderSlots PRIVATE unofficial::tree-sitter::tree-sitter ORGTreeSitterHlsl)
    if(ORG_MODULE_SERVICES_BUILD_TESTS)
        enable_testing()
        # Slot collection across helpers, the rewrite, pruning, and the leftover-prefix check. CPU only.
        add_executable(ORGShaderSlotsTests tests/ShaderSlots/ShaderSlotsTests.cpp)
        target_link_libraries(ORGShaderSlotsTests PRIVATE ORGModuleServices::ShaderSlots)
        target_compile_options(ORGShaderSlotsTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME ORGShaderSlotsTests COMMAND ORGShaderSlotsTests)
    endif()
endif()
# ORGModuleServices::FlickerScope (FlickerScope/) is FlickerScope's CPU half: the gates that turn a detect pass's flagged cells into
# flicker events, and the worker that writes an instance's folder. std only.
option(ORG_MODULE_SERVICES_FLICKER_SCOPE "Build FlickerScope's gates and output worker" ON)
if(ORG_MODULE_SERVICES_FLICKER_SCOPE)
    add_library(ORGFlickerScope STATIC
        src/FlickerScope/Core.cpp
        src/FlickerScope/Output.cpp)
    add_library(ORGModuleServices::FlickerScope ALIAS ORGFlickerScope)
    set_target_properties(ORGFlickerScope PROPERTIES EXPORT_NAME FlickerScope POSITION_INDEPENDENT_CODE ON)
    target_compile_features(ORGFlickerScope PUBLIC cxx_std_20)
    target_include_directories(ORGFlickerScope PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
    find_package(Threads REQUIRED)
    target_link_libraries(ORGFlickerScope PUBLIC Threads::Threads)
    if(MSVC)
        target_compile_options(ORGFlickerScope PRIVATE /utf-8)
    endif()
    if(ORG_MODULE_SERVICES_BUILD_TESTS)
        enable_testing()
        # The gates on synthetic readbacks. Also `ORGFlickerScopeGatesTests --replay <features.bin>`, which feeds a run's feature
        # dump through the gates again (the file's header has the options).
        add_executable(ORGFlickerScopeGatesTests tests/FlickerScope/GatesTests.cpp)
        target_link_libraries(ORGFlickerScopeGatesTests PRIVATE ORGModuleServices::FlickerScope)
        target_compile_options(ORGFlickerScopeGatesTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
        add_test(NAME ORGFlickerScopeGatesTests COMMAND ORGFlickerScopeGatesTests)
    endif()
endif()
if(ORG_MODULE_SERVICES_FX)
    add_library(ORGFx STATIC
        src/Fx/FxLower.cpp
        src/Fx/FxParser.cpp
        src/Fx/FxRewrite.cpp
        src/Fx/FxSourceText.cpp
        src/Fx/FxValues.cpp)
    add_library(ORGModuleServices::Fx ALIAS ORGFx)
    set_target_properties(ORGFx PROPERTIES EXPORT_NAME Fx POSITION_INDEPENDENT_CODE ON)
    target_compile_features(ORGFx PUBLIC cxx_std_20)
    target_include_directories(ORGFx PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
    target_link_libraries(ORGFx PRIVATE unofficial::tree-sitter::tree-sitter ORGTreeSitterHlsl)
    if(MSVC)
        target_compile_options(ORGFx PRIVATE /utf-8)
    endif()
    if(ORG_MODULE_SERVICES_BUILD_TESTS)
        enable_testing()
        # Values against FX11's accessors: conversions, vectors, raw bounds. CPU only.
        add_executable(ORGFxValuesTests tests/Fx/FxValuesTests.cpp)
        target_link_libraries(ORGFxValuesTests PRIVATE ORGModuleServices::Fx)
        add_test(NAME ORGFxValuesTests COMMAND ORGFxValuesTests)
        # Shader and state arrays, default arguments and nested structs against FX11's rules. CPU only.
        add_executable(ORGFxLowerTests tests/Fx/FxLowerTests.cpp)
        target_link_libraries(ORGFxLowerTests PRIVATE ORGModuleServices::Fx)
        add_test(NAME ORGFxLowerTests COMMAND ORGFxLowerTests)
        # The values the DXC rewrites start at zero, and those they leave alone. CPU only.
        add_executable(ORGFxRewriteTests tests/Fx/FxRewriteTests.cpp)
        target_link_libraries(ORGFxRewriteTests PRIVATE ORGModuleServices::Fx)
        add_test(NAME ORGFxRewriteTests COMMAND ORGFxRewriteTests)
    endif()
    if(ORG_MODULE_SERVICES_BUILD_TESTS AND WIN32)
        # fx-parse-check over the test effects: the parse, $Globals layout and defaults against FXC's reflection, and the DXC
        # rewrites. Windows only (D3DCompiler). Also a console tool for preset folders (its header has the options).
        add_executable(ORGFxParseCheck tests/Fx/FxParseCheck.cpp)
        target_link_libraries(ORGFxParseCheck PRIVATE ORGModuleServices::Fx d3dcompiler dxguid)
        target_compile_features(ORGFxParseCheck PRIVATE cxx_std_23)
        target_compile_definitions(ORGFxParseCheck PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        if(MSVC)
            target_compile_options(ORGFxParseCheck PRIVATE /utf-8)
        endif()
        set(_org_fx_testdata "${CMAKE_CURRENT_SOURCE_DIR}/tests/Fx/testdata")
        add_test(NAME ORGFxParseCheck.constructs COMMAND ORGFxParseCheck "${_org_fx_testdata}/constructs.fx")
        add_test(NAME ORGFxParseCheck.packing COMMAND ORGFxParseCheck "${_org_fx_testdata}/packing.fx")
        add_test(NAME ORGFxParseCheck.many-resources COMMAND ORGFxParseCheck "${_org_fx_testdata}/many-resources.fx")
        add_test(NAME ORGFxParseCheck.shader-arrays COMMAND ORGFxParseCheck --fx5 "${_org_fx_testdata}/shader-arrays.fx")
        add_test(NAME ORGFxParseCheck.dxc-rewrites COMMAND ORGFxParseCheck --expect-rewrites 12 "${_org_fx_testdata}/dxc-rewrites.fx")
    endif()
endif()
if(ORG_MODULE_SERVICES_BUILD_TESTS)
    # Virtual include prefixes: registration and path resolution. CPU only.
    add_executable(ORGShaderIncludePrefixTests tests/ShaderSlots/ShaderIncludePrefixTests.cpp)
    target_link_libraries(ORGShaderIncludePrefixTests PRIVATE ORGModuleServices::ORGModuleServices)
    target_compile_options(ORGShaderIncludePrefixTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME ORGShaderIncludePrefixTests COMMAND ORGShaderIncludePrefixTests)
endif()

# Modules: the services a host offers render graph modules (include/ORGModuleServices/Modules/), the module shader ABI v1
# (Modules/ModuleRootAbi.h, shaders/Modules/orgModuleAbi.hlsli), the shared scene contracts (Modules/SceneContracts.h,
# shaders/Modules/orgSceneContracts.hlsli), the header-only record and revision helpers (Modules/RecordHelpers.h,
# Modules/PassRevision.h, Modules/ResourceGroupResolver.h), how a module's per-frame host data reaches its passes
# (Modules/HostFrame.h), the publication service for a module's content-sized buffers (Modules/PublicationService.h, its
# default over the state graph in Modules/DefaultPublicationService.h) and an in-memory host for plain-ORG hosts
# (Modules/DefaultModuleHost.h).
target_sources(ORGModuleServices PRIVATE
    src/Modules/DefaultModuleHost.cpp
    src/Modules/DeviceInfo.cpp
    src/Modules/ModuleRootLayout.cpp)
# The default publication service over the async state graph (cmake/ModulePublication.cmake), with the state graph.
if(ORG_MODULE_SERVICES_ENABLE_ASYNC_STATE_GRAPH)
    include(${CMAKE_CURRENT_LIST_DIR}/cmake/ModulePublication.cmake)
    if(ORG_MODULE_SERVICES_BUILD_TESTS AND WIN32)
        # On WARP (D3D12): buffer families that grow while frames run, a group published as one set, and a module that exports
        # them through ORG's resource ownership (ModuleManifest::exports).
        add_executable(ORGPublicationServiceTests tests/Modules/PublicationServiceTests.cpp)
        target_link_libraries(ORGPublicationServiceTests PRIVATE ORGModuleServices::ModulePublication d3d12 dxgi)
        target_include_directories(ORGPublicationServiceTests PRIVATE "${OpenRenderGraph_SOURCE_DIR}/tests")
        target_compile_definitions(ORGPublicationServiceTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        if(MSVC)
            target_compile_options(ORGPublicationServiceTests PRIVATE /utf-8)
        endif()
        add_test(NAME ORGPublicationServiceTests COMMAND ORGPublicationServiceTests)
        set_tests_properties(ORGPublicationServiceTests PROPERTIES TIMEOUT 60)
    endif()
endif()
if(ORG_MODULE_SERVICES_BUILD_TESTS)
    enable_testing()
    # Service lookup, the default host's settings, commands and panels, and the contracts' layouts. CPU only.
    add_executable(ORGModuleHostTests tests/Modules/ModuleHostTests.cpp)
    target_link_libraries(ORGModuleHostTests PRIVATE ORGModuleServices::ORGModuleServices)
    target_compile_definitions(ORGModuleHostTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(ORGModuleHostTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME ORGModuleHostTests COMMAND ORGModuleHostTests)
endif()
# ORGModuleServices::ModulePipelines (Modules/DefaultModulePipelineService.h): IModulePipelineService over the shader compiler
# and the named-slot scan, for plain-ORG hosts. Its own target: it needs both DXC and the scanner's tree-sitter.
if(TARGET ORGShaderSlots AND ORG_MODULE_SERVICES_DXC_INCLUDE_DIR)
    add_library(ORGModulePipelines STATIC
        src/Modules/DefaultModulePipelineService.cpp
        include/ORGModuleServices/Modules/DefaultModulePipelineService.h)
    add_library(ORGModuleServices::ModulePipelines ALIAS ORGModulePipelines)
    set_target_properties(ORGModulePipelines PROPERTIES EXPORT_NAME ModulePipelines)
    target_compile_features(ORGModulePipelines PUBLIC cxx_std_20)
    target_compile_definitions(ORGModulePipelines PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(ORGModulePipelines PUBLIC ORGModuleServices::ORGModuleServices PRIVATE ORGModuleServices::ShaderSlots)
endif()

# ORGModuleServices::Host (Host/): the services a graph host application builds on, reached through HostHooks: published graph
# resources, the image registry, build requests kept to the adoption point, GPU work outside the graphs, per-Present GPU timings,
# samplers and views outside the graphs, and passes made from descriptions (Passes/PassList.h). ORG and std only.
add_library(ORGModuleHost STATIC
    src/Host/BuildRequests.cpp
    src/Host/ExternalWork.cpp
    src/Host/HostDescriptors.cpp
    src/Host/HostHooks.cpp
    src/Host/ImageRegistry.cpp
    src/Host/PresentTimings.cpp
    src/Host/PublishedGraphResources.cpp
    src/Passes/ListedPasses.cpp
    src/Passes/PassList.cpp
    src/Passes/PassResource.cpp)
add_library(ORGModuleServices::Host ALIAS ORGModuleHost)
set_target_properties(ORGModuleHost PROPERTIES EXPORT_NAME Host)
target_compile_features(ORGModuleHost PUBLIC cxx_std_20)
target_compile_definitions(ORGModuleHost PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(ORGModuleHost PUBLIC ORGModuleServices::ORGModuleServices)
if(ORG_MODULE_SERVICES_BUILD_TESTS)
    # The image registry, build requests and Present timings without a device. Links the Host target, so it needs ORG.
    add_executable(ORGHostTests tests/Host/HostTests.cpp)
    target_link_libraries(ORGHostTests PRIVATE ORGModuleServices::Host)
    target_compile_options(ORGHostTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME ORGHostTests COMMAND ORGHostTests)
    if(WIN32)
        # Passes made from descriptions: what a list refuses, where it puts constants and gate entries, and a pass of several
        # dispatches in a graph host, on WARP (D3D12). Exit code 77: the last part was skipped (no DXC, or no shader model 6.6).
        add_executable(ORGPassListTests tests/Passes/PassListTests.cpp)
        target_link_libraries(ORGPassListTests PRIVATE ORGModuleServices::Host d3d12 dxgi)
        target_include_directories(ORGPassListTests PRIVATE "${OpenRenderGraph_SOURCE_DIR}/tests")
        target_compile_definitions(ORGPassListTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
            ORG_SERVICES_TEST_SHADER_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/Passes")
        if(MSVC)
            target_compile_options(ORGPassListTests PRIVATE /utf-8)
        endif()
        add_test(NAME ORGPassListTests COMMAND ORGPassListTests)
        set_tests_properties(ORGPassListTests PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    endif()
endif()

install(TARGETS ORGModuleServices ORGShaderStore EXPORT ORGModuleServicesTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT ORGModuleServicesTargets NAMESPACE ORGModuleServices::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ORGModuleServices)
configure_package_config_file(cmake/ORGModuleServicesConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/ORGModuleServicesConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ORGModuleServices)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/ORGModuleServicesConfigVersion.cmake
    VERSION 1.0.0 COMPATIBILITY SameMajorVersion)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/ORGModuleServicesConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/ORGModuleServicesConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ORGModuleServices)
install(FILES cmake/ORGCompileShader.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ORGModuleServices)
