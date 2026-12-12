include_guard(GLOBAL)
if(TARGET ORGModuleServices::ModulePublication)
    return()
endif()
# The default publication service (Modules/DefaultPublicationService.h) and DefaultModuleHost::EnablePublication: module buffer
# families built and published on the async state graph. Its own target, so the base library needs no state graph. A host that
# includes it has made ORGModuleServices and the state graph (AsyncStateGraph.cmake) first.
include(${CMAKE_CURRENT_LIST_DIR}/AsyncStateGraph.cmake)
add_library(ORGModulePublication STATIC
    ${CMAKE_CURRENT_LIST_DIR}/../src/Modules/DefaultPublicationService.cpp
    ${CMAKE_CURRENT_LIST_DIR}/../include/ORGModuleServices/Modules/DefaultPublicationService.h
    ${CMAKE_CURRENT_LIST_DIR}/../include/ORGModuleServices/Modules/PublicationService.h)
add_library(ORGModuleServices::ModulePublication ALIAS ORGModulePublication)
set_target_properties(ORGModulePublication PROPERTIES EXPORT_NAME ModulePublication POSITION_INDEPENDENT_CODE ON)
target_compile_features(ORGModulePublication PUBLIC cxx_std_23)
target_compile_definitions(ORGModulePublication PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(ORGModulePublication PUBLIC ORGModuleServices::ORGModuleServices ORGModuleServices::AsyncStateGraph)
