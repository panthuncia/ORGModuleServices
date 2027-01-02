cmake_minimum_required(VERSION 3.21)
project(ORGMemoryTests LANGUAGES CXX)
enable_testing()

# The video memory target's shares and hysteresis (CPU only: its source alone, without BasicRHI or OpenRenderGraph).
set(_memory_root "${CMAKE_CURRENT_LIST_DIR}/../..")
add_executable(ORGBudgetTargetTests BudgetTargetTests.cpp "${_memory_root}/src/Memory/BudgetTarget.cpp")
target_compile_features(ORGBudgetTargetTests PRIVATE cxx_std_20)
target_include_directories(ORGBudgetTargetTests PRIVATE "${_memory_root}/include")
target_compile_options(ORGBudgetTargetTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGBudgetTargetTests COMMAND ORGBudgetTargetTests)

# Which slabs a cache fills, empties and gives back, against a cache made up in the test (CPU only: its source alone).
add_executable(ORGSlabDrainTests SlabDrainTests.cpp "${_memory_root}/src/Memory/SlabDrain.cpp")
target_compile_features(ORGSlabDrainTests PRIVATE cxx_std_20)
target_include_directories(ORGSlabDrainTests PRIVATE "${_memory_root}/include")
target_compile_options(ORGSlabDrainTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGSlabDrainTests COMMAND ORGSlabDrainTests)

# Who gives back memory first, with clients made up in the test (CPU only: its sources alone).
add_executable(ORGMemorySharesTests MemorySharesTests.cpp "${_memory_root}/src/Memory/MemoryShares.cpp" "${_memory_root}/src/Memory/BudgetTarget.cpp")
target_compile_features(ORGMemorySharesTests PRIVATE cxx_std_20)
target_include_directories(ORGMemorySharesTests PRIVATE "${_memory_root}/include")
target_compile_options(ORGMemorySharesTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGMemorySharesTests COMMAND ORGMemorySharesTests)

# The pool that runs a slab buffer by those rules, and ranges placed in one, with memory made up in the test: OpenRenderGraph's bookkeeping, without its device half.
if(TARGET OpenRenderGraph)
    get_target_property(_org_source_dir OpenRenderGraph SOURCE_DIR)
    add_executable(ORGSlabPoolTests SlabPoolTests.cpp "${_memory_root}/src/Memory/SlabDrain.cpp" "${_memory_root}/src/Memory/SlabPool.cpp"
        "${_memory_root}/src/Memory/SlabRanges.cpp"
        "${_org_source_dir}/src/Resources/Buffers/SlabBuffer.cpp")
    target_compile_features(ORGSlabPoolTests PRIVATE cxx_std_20)
    target_include_directories(ORGSlabPoolTests PRIVATE "${_memory_root}/include" $<TARGET_PROPERTY:OpenRenderGraph,INTERFACE_INCLUDE_DIRECTORIES>
        $<TARGET_PROPERTY:BasicRHI,INTERFACE_INCLUDE_DIRECTORIES>)
    target_compile_options(ORGSlabPoolTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME ORGSlabPoolTests COMMAND ORGSlabPoolTests)
endif()

# When empty allocator blocks go, against an allocator made up in the test (CPU only: BlockTrim's source, and nothing of OpenRenderGraph is linked).
if(TARGET OpenRenderGraph)
    add_executable(ORGBlockTrimTests BlockTrimTests.cpp "${_memory_root}/src/Memory/BlockTrim.cpp" "${_memory_root}/src/Memory/BudgetTarget.cpp")
    target_compile_features(ORGBlockTrimTests PRIVATE cxx_std_20)
    target_include_directories(ORGBlockTrimTests PRIVATE "${_memory_root}/include" $<TARGET_PROPERTY:OpenRenderGraph,INTERFACE_INCLUDE_DIRECTORIES>
        $<TARGET_PROPERTY:BasicRHI,INTERFACE_INCLUDE_DIRECTORIES>)
    target_compile_definitions(ORGBlockTrimTests PRIVATE $<TARGET_PROPERTY:OpenRenderGraph,INTERFACE_COMPILE_DEFINITIONS>
        $<TARGET_PROPERTY:BasicRHI,INTERFACE_COMPILE_DEFINITIONS>)
    target_link_libraries(ORGBlockTrimTests PRIVATE ${OPENRENDERGRAPH_SPDLOG_TARGET})
    target_compile_options(ORGBlockTrimTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME ORGBlockTrimTests COMMAND ORGBlockTrimTests)
endif()
