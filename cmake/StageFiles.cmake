# cmake -DTO=<folder> -P StageFiles.cmake <file>...
# Copies the files into TO, those that differ from what is there. As StageFolder.cmake, it takes a lock: executables that share an output
# folder run this at the same time, and a copy fails while another one writes the same file.
file(LOCK "${TO}/.stage.lock" GUARD PROCESS TIMEOUT 120)
set(_script_seen FALSE)
math(EXPR _last "${CMAKE_ARGC} - 1")
foreach(_i RANGE ${_last})
    set(_argument "${CMAKE_ARGV${_i}}")
    if(_script_seen)
        get_filename_component(_name "${_argument}" NAME)
        file(COPY_FILE "${_argument}" "${TO}/${_name}" ONLY_IF_DIFFERENT)
    elseif(_argument MATCHES "StageFiles\\.cmake$")
        set(_script_seen TRUE)
    endif()
endforeach()
