# Run by `cmake --install`. The root CMakeLists.txt sets `executables`, the files to install,
# `default_prefix`, the default folder when the build was configured, and SENTINEL_INSTALL_CLI, the
# `sentinel.exe` that says whether a monitoring owner is running. Only tests set another CLI.

# Like CMake, take a relative prefix from the folder the command runs in. file(GLOB) finds nothing below one.
file(TO_CMAKE_PATH "${CMAKE_INSTALL_PREFIX}" CMAKE_INSTALL_PREFIX)
cmake_path(ABSOLUTE_PATH CMAKE_INSTALL_PREFIX BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" NORMALIZE)
string(REGEX REPLACE "/$" "" CMAKE_INSTALL_PREFIX "${CMAKE_INSTALL_PREFIX}")
if(CMAKE_INSTALL_PREFIX STREQUAL default_prefix)
    # The folder of whoever installs, who may not be the user who configured the build.
    if("$ENV{LOCALAPPDATA}" STREQUAL "")
        message(FATAL_ERROR " LOCALAPPDATA is not set, so there is no default folder; give one with --prefix.")
    endif()
    file(TO_CMAKE_PATH "$ENV{LOCALAPPDATA}/Programs/Sentinel" CMAKE_INSTALL_PREFIX)
endif()

# Refuse unless the CLI says that no owner is running: any other failure may hide one.
execute_process(COMMAND "${SENTINEL_INSTALL_CLI}" status
    RESULT_VARIABLE result OUTPUT_QUIET ERROR_VARIABLE reason TIMEOUT 30)
if(result STREQUAL "0" OR result STREQUAL "2")
    message(FATAL_ERROR " The Sentinel monitoring owner is running, so nothing was installed in\n"
        "   ${CMAKE_INSTALL_PREFIX}\n"
        " Stop it with `sentinel stop`, then install again.")
elseif(NOT result STREQUAL "1" OR NOT reason MATCHES "Sentinel monitoring owner is unreachable")
    string(STRIP "${reason}" reason)
    message(FATAL_ERROR " Cannot tell whether a Sentinel monitoring owner is running, so nothing was installed in\n"
        "   ${CMAKE_INSTALL_PREFIX}\n"
        " Run `sentinel stop`, then install again.\n"
        " `sentinel status` ended with ${result}: ${reason}")
endif()

string(TIMESTAMP now "%Y%m%dT%H%M%SZ" UTC)
set(copies "")    # The new executables, copied beside the ones they will replace.
set(replaced "")  # The names already replaced, or being replaced.

# Put back every executable replaced so far and remove the copies, then fail.
function(undo_and_fail reason)
    set(lost "")
    foreach(name IN LISTS replaced)
        if(DEFINED old_${name})
            file(RENAME "${old_${name}}" "${CMAKE_INSTALL_PREFIX}/${name}" RESULT error)
            if(NOT error STREQUAL "0")
                string(APPEND lost "\n Could not put back ${old_${name}}: ${error}")
            endif()
        else()
            file(REMOVE "${CMAKE_INSTALL_PREFIX}/${name}")
        endif()
    endforeach()
    foreach(name IN LISTS copies)
        file(REMOVE "${CMAKE_INSTALL_PREFIX}/${name}.new-${now}")
    endforeach()
    if(lost STREQUAL "")
        set(lost "\n Any earlier executables are still in place.")
    endif()
    message(FATAL_ERROR " ${reason}${lost}")
endfunction()

# Copy everything first, since copying is what is most likely to fail, such as on a full disk.
file(MAKE_DIRECTORY "${CMAKE_INSTALL_PREFIX}")
foreach(executable IN LISTS executables)
    get_filename_component(name "${executable}" NAME)
    list(APPEND copies "${name}")
    file(COPY_FILE "${executable}" "${CMAKE_INSTALL_PREFIX}/${name}.new-${now}" RESULT error)
    if(NOT error STREQUAL "0")
        undo_and_fail("Cannot copy ${executable} to ${CMAKE_INSTALL_PREFIX}: ${error}")
    endif()
endforeach()

# Windows lets a running program be renamed but not overwritten, so each earlier executable steps aside.
foreach(name IN LISTS copies)
    set(installed "${CMAKE_INSTALL_PREFIX}/${name}")
    if(EXISTS "${installed}")
        set(old "${installed}.old-${now}")
        set(attempt 1)
        while(EXISTS "${old}")
            math(EXPR attempt "${attempt} + 1")
            set(old "${installed}.old-${now}-${attempt}")
        endwhile()
        file(RENAME "${installed}" "${old}" RESULT error)
        if(NOT error STREQUAL "0")
            undo_and_fail("Cannot rename ${installed}: ${error}")
        endif()
        set(old_${name} "${old}")
    endif()
    list(APPEND replaced "${name}")
    file(RENAME "${installed}.new-${now}" "${installed}" RESULT error)
    if(NOT error STREQUAL "0")
        undo_and_fail("Cannot replace ${installed}: ${error}")
    endif()
    message(STATUS "Installed: ${installed}")
endforeach()

# Delete every old copy that no process runs from any more, including those just renamed, and any new
# copy that an interrupted install left. In a GLOB, `[` would start a set of characters.
string(REPLACE "[" "[[]" folder "${CMAKE_INSTALL_PREFIX}")
foreach(name IN LISTS copies)
    file(GLOB leftovers RELATIVE "${CMAKE_INSTALL_PREFIX}" "${folder}/${name}.old-*" "${folder}/${name}.new-*")
    foreach(leftover IN LISTS leftovers)
        file(REMOVE "${CMAKE_INSTALL_PREFIX}/${leftover}")
        if(EXISTS "${CMAKE_INSTALL_PREFIX}/${leftover}")
            message(STATUS "Still in use, so left for a later install to delete: ${CMAKE_INSTALL_PREFIX}/${leftover}")
        endif()
    endforeach()
endforeach()
