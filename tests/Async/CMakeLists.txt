cmake_minimum_required(VERSION 3.21)
project(ORGAsyncPrimitivesTests LANGUAGES CXX)
enable_testing()
find_package(Threads REQUIRED)
include(../../cmake/AsyncRuntime.cmake)
add_executable(ORGAsyncPrimitivesTests AsyncPrimitivesTests.cpp)
target_compile_features(ORGAsyncPrimitivesTests PRIVATE cxx_std_20)
target_link_libraries(ORGAsyncPrimitivesTests PRIVATE Threads::Threads ORGModuleServices::AsyncPrimitives)
target_compile_options(ORGAsyncPrimitivesTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGAsyncPrimitivesTests COMMAND ORGAsyncPrimitivesTests)

add_executable(ORGAsyncRuntimeTests AsyncRuntimeTests.cpp SuspensionIdentityTestPeer.cpp)
target_link_libraries(ORGAsyncRuntimeTests PRIVATE Threads::Threads ORGModuleServices::AsyncRuntime)
target_compile_options(ORGAsyncRuntimeTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGAsyncRuntimeTests COMMAND ORGAsyncRuntimeTests)

# The build pump on a hand-run dispatcher and on threads (CPU only).
add_executable(ORGBuildPumpTests BuildPumpTests.cpp ../../src/Async/BuildPump.cpp)
target_link_libraries(ORGBuildPumpTests PRIVATE Threads::Threads ORGModuleServices::AsyncPrimitives)
target_compile_options(ORGBuildPumpTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGBuildPumpTests COMMAND ORGBuildPumpTests)

add_executable(ORGAsyncFrameTests FrameTests.cpp)
target_link_libraries(ORGAsyncFrameTests PRIVATE ORGModuleServices::AsyncPrimitives)
target_compile_options(ORGAsyncFrameTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGAsyncFrameTests COMMAND ORGAsyncFrameTests)

# Kept arrays, change journals, slot tables and counted sets (header-only, CPU only).
add_executable(ORGKeptStateTests KeptStateTests.cpp)
target_link_libraries(ORGKeptStateTests PRIVATE Threads::Threads ORGModuleServices::AsyncPrimitives)  # the concurrent writes after PrepareWrites
target_compile_options(ORGKeptStateTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGKeptStateTests COMMAND ORGKeptStateTests)

# The mailboxes (header-only, CPU only).
add_executable(ORGLatestSlotTests LatestSlotTests.cpp)
target_link_libraries(ORGLatestSlotTests PRIVATE Threads::Threads ORGModuleServices::AsyncPrimitives)
target_compile_options(ORGLatestSlotTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGLatestSlotTests COMMAND ORGLatestSlotTests)

add_executable(ORGTripleSlotsTests TripleSlotsTests.cpp)
target_link_libraries(ORGTripleSlotsTests PRIVATE Threads::Threads ORGModuleServices::AsyncPrimitives)
target_compile_options(ORGTripleSlotsTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGTripleSlotsTests COMMAND ORGTripleSlotsTests)

# Versions that readers pin, paged arrays and the one-consumer inbox (header-only, CPU only).
add_executable(ORGPinnedVersionsTests PinnedVersionsTests.cpp)
target_link_libraries(ORGPinnedVersionsTests PRIVATE Threads::Threads ORGModuleServices::AsyncPrimitives)
# SingleConsumerInbox is OpenRenderGraph's PushStack.
target_include_directories(ORGPinnedVersionsTests PRIVATE $<TARGET_PROPERTY:OpenRenderGraph::OpenRenderGraph,INTERFACE_INCLUDE_DIRECTORIES>)
target_compile_options(ORGPinnedVersionsTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGPinnedVersionsTests COMMAND ORGPinnedVersionsTests)

add_executable(ORGThreadLogsTests ThreadLogsTests.cpp)
target_link_libraries(ORGThreadLogsTests PRIVATE Threads::Threads ORGModuleServices::AsyncPrimitives)
target_compile_options(ORGThreadLogsTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGThreadLogsTests COMMAND ORGThreadLogsTests)

# The retirement chain and Retired. Header-only, but Retired queues through OpenRenderGraph's EventQueue header.
set(ORG_ASYNC_TEST_ORG_INCLUDE "${CMAKE_CURRENT_LIST_DIR}/../../../OpenRenderGraph/include" CACHE PATH "OpenRenderGraph's include directory")
if(EXISTS "${ORG_ASYNC_TEST_ORG_INCLUDE}/Render/Runtime/EventQueue.h")
    add_executable(ORGRetirementChainTests RetirementChainTests.cpp)
    target_compile_features(ORGRetirementChainTests PRIVATE cxx_std_20)
    target_include_directories(ORGRetirementChainTests PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../../include" "${ORG_ASYNC_TEST_ORG_INCLUDE}")
    target_link_libraries(ORGRetirementChainTests PRIVATE Threads::Threads)
    target_compile_options(ORGRetirementChainTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME ORGRetirementChainTests COMMAND ORGRetirementChainTests)
else()
    message(STATUS "ORGRetirementChainTests: OpenRenderGraph's headers not found (ORG_ASYNC_TEST_ORG_INCLUDE); skipped")
endif()

# The oneTBB scheduler and its lanes.
include(../../cmake/AsyncScheduler.cmake)
add_executable(ORGTbbSchedulerTests TbbSchedulerTests.cpp)
target_link_libraries(ORGTbbSchedulerTests PRIVATE ORGModuleServices::AsyncScheduler)
target_compile_options(ORGTbbSchedulerTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGTbbSchedulerTests COMMAND ORGTbbSchedulerTests)
set_tests_properties(ORGTbbSchedulerTests PROPERTIES TIMEOUT 60)

# The OpenRenderGraph task service over the scheduler. It needs only OpenRenderGraph's ITaskService.h header, so the test
# compiles the service's source itself when an OpenRenderGraph checkout sits beside this one.
set(ORG_ASYNC_TEST_ORG_INCLUDE "${CMAKE_CURRENT_LIST_DIR}/../../../OpenRenderGraph/include" CACHE PATH
    "OpenRenderGraph's include folder, for the task service test")
if(EXISTS "${ORG_ASYNC_TEST_ORG_INCLUDE}/Render/Runtime/ITaskService.h")
    add_executable(ORGSchedulerTaskServiceTests SchedulerTaskServiceTests.cpp ../../src/Async/SchedulerTaskService.cpp)
    target_include_directories(ORGSchedulerTaskServiceTests PRIVATE "${ORG_ASYNC_TEST_ORG_INCLUDE}")
    target_link_libraries(ORGSchedulerTaskServiceTests PRIVATE ORGModuleServices::AsyncScheduler)
    target_compile_options(ORGSchedulerTaskServiceTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME ORGSchedulerTaskServiceTests COMMAND ORGSchedulerTaskServiceTests)
    set_tests_properties(ORGSchedulerTaskServiceTests PROPERTIES TIMEOUT 60)
else()
    message(STATUS "ORGSchedulerTaskServiceTests skipped: no OpenRenderGraph headers at ${ORG_ASYNC_TEST_ORG_INCLUDE}")
endif()

# A shared TBB goes beside the test executables.
if(WIN32)
    get_target_property(_org_tbb_type TBB::tbb TYPE)
    if(_org_tbb_type STREQUAL "SHARED_LIBRARY")
        foreach(_org_test IN ITEMS ORGTbbSchedulerTests ORGSchedulerTaskServiceTests)
            if(TARGET ${_org_test})
                add_custom_command(TARGET ${_org_test} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:TBB::tbb> $<TARGET_FILE_DIR:${_org_test}>)
            endif()
        endforeach()
    endif()
endif()

# The lock-free latest shared value over pinned versions (header-only, CPU only).
add_executable(ORGPublishedValueTests PublishedValueTests.cpp)
target_link_libraries(ORGPublishedValueTests PRIVATE Threads::Threads ORGModuleServices::AsyncPrimitives)
target_compile_options(ORGPublishedValueTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGPublishedValueTests COMMAND ORGPublishedValueTests)

# Pooled snapshots brought up by replay, with spare catch-ups (header-only, CPU only).
add_executable(ORGReplayPoolTests ReplayPoolTests.cpp)
target_link_libraries(ORGReplayPoolTests PRIVATE Threads::Threads ORGModuleServices::AsyncPrimitives)
target_compile_options(ORGReplayPoolTests PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
add_test(NAME ORGReplayPoolTests COMMAND ORGReplayPoolTests)
