# What the CMake projects of render graph modules (packages built on OpenRenderGraph and ORGModuleServices) share: their dependencies,
# their test switch, the staging of their shaders and the audit of their boundary. A module includes this file from ORGModuleServices:
#
#   if(NOT TARGET ORGModuleServices::ORGModuleServices)
#       set(ORG_MODULE_SERVICES_DIR "" CACHE PATH "ORGModuleServices source tree")
#       if(NOT EXISTS "${ORG_MODULE_SERVICES_DIR}/cmake/OrgModule.cmake")
#           message(FATAL_ERROR "ORGExample needs ORGModuleServices: ...")
#       endif()
#       set(ORG_MODULE_SERVICES_CMAKE_DIR "${ORG_MODULE_SERVICES_DIR}/cmake")
#   endif()
#   include("${ORG_MODULE_SERVICES_CMAKE_DIR}/OrgModule.cmake")
#   org_module_dependencies(ORGExample)
#
# ORGModuleServices sets ORG_MODULE_SERVICES_CMAKE_DIR for the whole build, so a module added after it needs no path.
include_guard(GLOBAL)

set(ORG_MODULE_BOUNDARY_AUDIT "${CMAKE_CURRENT_LIST_DIR}/OrgModuleBoundaryAudit.cmake" CACHE INTERNAL "The modules' boundary audit script")

# org_module_dependency(<module> <target> <directory variable> <description> [SUGGESTION <dir>] [DOWNLOAD <url>])
# Makes <target> available to <module>: the host's if there is one, otherwise from the source tree <directory variable> names
# (SUGGESTION is used when the variable is empty and the folder is there). With neither, the configure stops and says what to do.
# A macro, so that what the source tree sets for its parent reaches the module.
macro(org_module_dependency module target variable description)
    if(NOT TARGET ${target})
        cmake_parse_arguments(_org_dependency "" "SUGGESTION;DOWNLOAD" "" ${ARGN})
        set(${variable} "" CACHE PATH "${description} source tree")
        set(_org_dependency_dir "${${variable}}")
        if(NOT _org_dependency_dir AND _org_dependency_SUGGESTION AND EXISTS "${_org_dependency_SUGGESTION}/CMakeLists.txt")
            get_filename_component(_org_dependency_dir "${_org_dependency_SUGGESTION}" ABSOLUTE)
        endif()
        if(NOT EXISTS "${_org_dependency_dir}/CMakeLists.txt")
            set(_org_dependency_found "it is not set")
            if(_org_dependency_dir)
                set(_org_dependency_found "it is \"${_org_dependency_dir}\", which has no CMakeLists.txt")
            endif()
            set(_org_dependency_from)
            if(_org_dependency_DOWNLOAD)
                set(_org_dependency_from " (${_org_dependency_DOWNLOAD})")
            endif()
            message(FATAL_ERROR "${module} needs ${description}, and there is no target ${target}. Either add ${description} to the build "
                "before ${module}, or set ${variable} to its source tree${_org_dependency_from}; ${_org_dependency_found}.")
        endif()
        string(MAKE_C_IDENTIFIER "${description}" _org_dependency_id)
        add_subdirectory("${_org_dependency_dir}" "${CMAKE_BINARY_DIR}/_deps/${_org_dependency_id}")
        if(NOT TARGET ${target})
            message(FATAL_ERROR "${module} needs ${target}, which \"${_org_dependency_dir}\" (${variable}) does not define.")
        endif()
    endif()
endmacro()

# vcpkg's fmt and spdlog, built with cl, pass cl's options (/Zc:...) on to whoever links them. clang++ with the GNU driver reads those as file
# names, and behaves as they ask anyway, so they are dropped for it. The packages are found here, in the module's directory, for
# the subdirectories to share.
macro(_org_module_strip_cl_options)
    if(NOT MSVC AND CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
        find_package(fmt CONFIG QUIET)
        find_package(spdlog CONFIG QUIET)
        foreach(_org_strip_target fmt::fmt fmt::fmt-header-only spdlog::spdlog spdlog::spdlog_header_only)
            set(_org_strip_imported FALSE)
            if(TARGET ${_org_strip_target}) # a host's own fmt or spdlog, built from source, is left alone
                get_target_property(_org_strip_imported ${_org_strip_target} IMPORTED)
            endif()
            if(_org_strip_imported)
                get_target_property(_org_strip_options ${_org_strip_target} INTERFACE_COMPILE_OPTIONS)
                if(_org_strip_options)
                    list(FILTER _org_strip_options EXCLUDE REGEX "^/")
                    set_property(TARGET ${_org_strip_target} PROPERTY INTERFACE_COMPILE_OPTIONS "${_org_strip_options}")
                endif()
            endif()
        endforeach()
    endif()
endmacro()

# org_module_dependencies(<module>): OpenRenderGraph and ORGModuleServices, which every module links. OpenRenderGraph is looked for
# beside ORGModuleServices when ORG_OPENRENDERGRAPH_DIR does not name it.
macro(org_module_dependencies module)
    # In every module, not only the one that adds OpenRenderGraph: imported targets belong to the directory whose find_package made them.
    _org_module_strip_cl_options()
    org_module_dependency(${module} OpenRenderGraph::OpenRenderGraph ORG_OPENRENDERGRAPH_DIR OpenRenderGraph
        SUGGESTION "${ORG_MODULE_SERVICES_CMAKE_DIR}/../../OpenRenderGraph" DOWNLOAD "https://github.com/panthuncia/OpenRenderGraph")
    org_module_dependency(${module} ORGModuleServices::ORGModuleServices ORG_MODULE_SERVICES_DIR ORGModuleServices
        DOWNLOAD "https://github.com/panthuncia/ORGModuleServices")
endmacro()

# org_module_package(<module> <package> <target> <vcpkg port> [find_package arguments...]): find_package for a third-party library a module
# links, with a message that names the module and the package to install. A host that already has <target> keeps its own.
macro(org_module_package module package target port)
    if(NOT TARGET ${target})
        find_package(${package} ${ARGN} QUIET)
        if(NOT TARGET ${target})
            message(FATAL_ERROR "${module} needs ${target}, and find_package(${package}) did not provide it. Install the package (vcpkg port "
                "${port}) and pass vcpkg's toolchain file or CMAKE_PREFIX_PATH, or define the target before ${module}.")
        endif()
    endif()
endmacro()

# org_module_switch(<option> <what it builds>): an option that is ON when the module is the project being configured and OFF inside
# another project. A host that wants a module's tests, tools or samples sets it before adding the module.
macro(org_module_switch option description)
    if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
        option(${option} "${description}" ON)
    else()
        option(${option} "${description}" OFF)
    endif()
endmacro()

# org_module_shader_files(<id> <folder> <file>...): <file>s are staged into <folder> ("" for the root) of the module's shader folder.
# Kept as global properties, because hosts stage from their own directories.
function(org_module_shader_files id folder)
    set(_folder "${folder}")
    if(_folder STREQUAL "")
        set(_folder ".")
    endif()
    foreach(_file IN LISTS ARGN)
        if(NOT EXISTS "${_file}")
            message(FATAL_ERROR "org_module_shader_files(${id}): ${_file} does not exist")
        endif()
    endforeach()
    get_property(_folders GLOBAL PROPERTY ORG_MODULE_SHADER_FOLDERS_${id})
    if(NOT _folder IN_LIST _folders)
        set_property(GLOBAL APPEND PROPERTY ORG_MODULE_SHADER_FOLDERS_${id} "${_folder}")
    endif()
    set_property(GLOBAL APPEND PROPERTY "ORG_MODULE_SHADER_FILES_${id}_${_folder}" ${ARGN})
endfunction()

# org_module_stage_shaders(<id> <target> <stage dir>): copies the files registered for <id> into <stage dir> before <target> builds.
function(org_module_stage_shaders id target stage_dir)
    get_property(_folders GLOBAL PROPERTY ORG_MODULE_SHADER_FOLDERS_${id})
    if(NOT _folders)
        message(FATAL_ERROR "org_module_stage_shaders: no module registered shaders as ${id}")
    endif()
    string(MAKE_C_IDENTIFIER "${target}" _target_id)
    set(_stamp "${CMAKE_CURRENT_BINARY_DIR}/${_target_id}_${id}Shaders.stamp")
    set(_commands)
    set(_all)
    foreach(_folder IN LISTS _folders)
        get_property(_files GLOBAL PROPERTY "ORG_MODULE_SHADER_FILES_${id}_${_folder}")
        if(_folder STREQUAL ".")
            set(_destination "${stage_dir}")
        else()
            set(_destination "${stage_dir}/${_folder}")
        endif()
        list(APPEND _commands COMMAND "${CMAKE_COMMAND}" -E make_directory "${_destination}")
        list(APPEND _commands COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${_files} "${_destination}")
        list(APPEND _all ${_files})
    endforeach()
    add_custom_command(
        OUTPUT "${_stamp}"
        ${_commands}
        COMMAND "${CMAKE_COMMAND}" -E touch "${_stamp}"
        DEPENDS ${_all}
        COMMENT "Staging the ${id} module's shaders for ${target}"
        VERBATIM)
    add_custom_target(${_target_id}_${id}Shaders DEPENDS "${_stamp}")
    add_dependencies(${target} ${_target_id}_${id}Shaders)
endfunction()

# org_module_device_executable(<target>): what a test or sample that links BasicRHI's D3D12 backend needs beside its own libraries: d3d12
# and dxgi, BasicRHI's Streamline stubs when BasicRHI was built for Streamline, and, copied beside the executable, the PIX runtime, DXC and the
# DLLs of the libraries it links. The DLLs and the Agility SDK (a D3D/ folder) come from ORG_RUNTIME_DIR; empty, from the BasicRenderer folder beside
# BasicRHI, if there is one. ORG_MODULE_AGILITY_SDK_<target> is TRUE in the caller when D3D/ was copied, for a program that exports the Agility
# SDK's version and path.
function(org_module_device_executable target)
    if(NOT WIN32)
        return()
    endif()
    set(ORG_RUNTIME_DIR "" CACHE PATH "Folder of dxcompiler.dll, dxil.dll, WinPixEventRuntime.dll and D3D/ for the ORG modules' tests and samples")
    get_target_property(_rhi BasicRHI::BasicRHI ALIASED_TARGET)
    if(NOT _rhi)
        set(_rhi BasicRHI::BasicRHI)
    endif()
    get_target_property(_rhi_dir ${_rhi} SOURCE_DIR)
    set(_runtime "${ORG_RUNTIME_DIR}")
    if(NOT _runtime AND _rhi_dir)
        get_filename_component(_runtime "${_rhi_dir}/../BasicRenderer" ABSOLUTE)
    endif()
    target_link_libraries(${target} PRIVATE d3d12 dxgi)
    if(TARGET BasicRHI::StreamlineStubs)
        target_link_libraries(${target} PRIVATE BasicRHI::StreamlineStubs)
    endif()
    if(TARGET Pix::headers)
        find_library(ORG_MODULE_PIX_RUNTIME NAMES WinPixEventRuntime HINTS "${_runtime}")
        if(ORG_MODULE_PIX_RUNTIME)
            target_link_libraries(${target} PRIVATE "${ORG_MODULE_PIX_RUNTIME}")
        endif()
    endif()
    foreach(_dll WinPixEventRuntime.dll dxcompiler.dll dxil.dll)
        if(EXISTS "${_runtime}/${_dll}")
            add_custom_command(TARGET ${target} POST_BUILD
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_runtime}/${_dll}" "$<TARGET_FILE_DIR:${target}>"
                VERBATIM)
        endif()
    endforeach()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E $<IF:$<BOOL:$<TARGET_RUNTIME_DLLS:${target}>>,copy_if_different,true> $<TARGET_RUNTIME_DLLS:${target}> "$<TARGET_FILE_DIR:${target}>"
        COMMAND_EXPAND_LISTS
        VERBATIM)
    set(_agility FALSE)
    if(EXISTS "${_runtime}/D3D/D3D12Core.dll")
        set(_agility TRUE)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" "-DFROM=${_runtime}/D3D" "-DTO=$<TARGET_FILE_DIR:${target}>/D3D" -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/StageFolder.cmake"
            VERBATIM)
    endif()
    set(ORG_MODULE_AGILITY_SDK_${target} ${_agility} PARENT_SCOPE)
endfunction()

# org_module_boundary_audit(<test name> INCLUDE_PREFIX <prefix> [SHADER_PREFIXES <prefix>...] [FOLDERS <folder>...]
#                           [EXCLUDE <regex>] [LINKS <library>...])
# Adds a test that the module in the current source directory reaches into no host and no other module: see OrgModuleBoundaryAudit.cmake.
function(org_module_boundary_audit test)
    cmake_parse_arguments(_audit "" "INCLUDE_PREFIX;EXCLUDE" "SHADER_PREFIXES;FOLDERS;LINKS" ${ARGN})
    if(NOT _audit_INCLUDE_PREFIX)
        message(FATAL_ERROR "org_module_boundary_audit(${test}): INCLUDE_PREFIX is missing")
    endif()
    # A test's arguments cannot hold ";", so lists travel "|"-separated.
    string(REPLACE ";" "|" _shader_prefixes "${_audit_SHADER_PREFIXES}")
    string(REPLACE ";" "|" _folders "${_audit_FOLDERS}")
    string(REPLACE ";" "|" _links "${_audit_LINKS}")
    add_test(NAME ${test}
        COMMAND "${CMAKE_COMMAND}"
            "-DMODULE_ROOT=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DINCLUDE_PREFIX=${_audit_INCLUDE_PREFIX}"
            "-DSHADER_PREFIXES=${_shader_prefixes}"
            "-DFOLDERS=${_folders}"
            "-DEXCLUDE=${_audit_EXCLUDE}"
            "-DLINKS=${_links}"
            -P "${ORG_MODULE_BOUNDARY_AUDIT}")
endfunction()
