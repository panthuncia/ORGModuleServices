include_guard(GLOBAL)
if(TARGET ORGModuleServices::AsyncScheduler)
    return()
endif()
# AsyncRuntime brings AsyncPrimitives and installs it, so this target's export can name it.
include(${CMAKE_CURRENT_LIST_DIR}/AsyncRuntime.cmake)
find_package(Threads REQUIRED)
# oneTBB's target. A host whose TBB::tbb is something else (USD's legacy TBB, which has no oneapi headers) names its own.
if(NOT ORG_MODULE_SERVICES_ONETBB_TARGET)
    if(NOT TARGET TBB::tbb)
        find_package(TBB CONFIG REQUIRED)
    endif()
    set(ORG_MODULE_SERVICES_ONETBB_TARGET TBB::tbb)
endif()

# The oneTBB GraphScheduler (Async/TbbScheduler.h), its lanes (Async/Lanes.h) and the build pump that runs on any scheduler's
# pools (Async/BuildPump.h). CPU only: no renderer, RHI or shader
# dependency, so CPU-only hosts and tests link it alone. The OpenRenderGraph task service over it
# (Async/SchedulerTaskService.h) is in ORGModuleServices, which links OpenRenderGraph.
add_library(ORGAsyncScheduler STATIC
    ${CMAKE_CURRENT_LIST_DIR}/../src/Async/TbbScheduler.cpp
    ${CMAKE_CURRENT_LIST_DIR}/../src/Async/Lanes.cpp
    ${CMAKE_CURRENT_LIST_DIR}/../src/Async/BuildPump.cpp
    ${CMAKE_CURRENT_LIST_DIR}/../include/ORGModuleServices/Async/PoolScheduler.h
    ${CMAKE_CURRENT_LIST_DIR}/../include/ORGModuleServices/Async/TbbScheduler.h
    ${CMAKE_CURRENT_LIST_DIR}/../include/ORGModuleServices/Async/Lanes.h
    ${CMAKE_CURRENT_LIST_DIR}/../include/ORGModuleServices/Async/BuildPump.h)
add_library(ORGModuleServices::AsyncScheduler ALIAS ORGAsyncScheduler)
set_target_properties(ORGAsyncScheduler PROPERTIES EXPORT_NAME AsyncScheduler POSITION_INDEPENDENT_CODE ON)
target_compile_features(ORGAsyncScheduler PUBLIC cxx_std_20)
# The fast leave policy (task_arena::leave_policy) is a oneTBB preview: the library must be built with the same macro
# (CS's overlay port cmake/ports/tbb does).
target_compile_definitions(ORGAsyncScheduler PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN __TBB_PREVIEW_PARALLEL_PHASE=1)
target_link_libraries(ORGAsyncScheduler PUBLIC ORGModuleServices::AsyncPrimitives Threads::Threads PRIVATE $<BUILD_INTERFACE:${ORG_MODULE_SERVICES_ONETBB_TARGET}>
    $<INSTALL_INTERFACE:TBB::tbb>)
# A Tracy zone on each enqueue from outside the arenas, when the host has Tracy (cpu-scheduling.md, Q-4).
if(TARGET BasicTelemetry::Tracy)
    target_link_libraries(ORGAsyncScheduler PRIVATE $<BUILD_INTERFACE:BasicTelemetry::Tracy>)
    target_compile_definitions(ORGAsyncScheduler PRIVATE ORG_ASYNC_TRACY=1)
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
install(TARGETS ORGAsyncScheduler EXPORT ORGAsyncSchedulerTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
    INCLUDES DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT ORGAsyncSchedulerTargets NAMESPACE ORGModuleServices::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ORGAsyncScheduler)
configure_package_config_file(${CMAKE_CURRENT_LIST_DIR}/ORGAsyncSchedulerConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/ORGAsyncSchedulerConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ORGAsyncScheduler)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/ORGAsyncSchedulerConfig.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ORGAsyncScheduler)
