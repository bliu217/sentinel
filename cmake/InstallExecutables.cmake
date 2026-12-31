# Run by `cmake --install`. The root CMakeLists.txt sets `executables`, the files to install,
# `default_prefix`, the default folder when the build was configured, `default_folder`, that folder below
# %LOCALAPPDATA%, and SENTINEL_INSTALL_CLI, the `sentinel.exe` that says whether a monitoring owner is
# running. Only tests set another CLI.

# Like CMake, take a relative prefix from the folder the command runs in. file(GLOB) finds nothing below one.
file(TO_CMAKE_PATH "${CMAKE_INSTALL_PREFIX}" CMAKE_INSTALL_PREFIX)
cmake_path(ABSOLUTE_PATH CMAKE_INSTALL_PREFIX BASE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" NORMALIZE)
string(REGEX REPLACE "/$" "" CMAKE_INSTALL_PREFIX "${CMAKE_INSTALL_PREFIX}")
if(CMAKE_INSTALL_PREFIX STREQUAL default_prefix)
    # The folder of whoever installs, who may not be the user who configured the build.
    if("$ENV{LOCALAPPDATA}" STREQUAL "")
        message(FATAL_ERROR " LOCALAPPDATA is not set, so there is no default folder; give one with --prefix.")
    endif()
    file(TO_CMAKE_PATH "$ENV{LOCALAPPDATA}/${default_folder}" CMAKE_INSTALL_PREFIX)
endif()

# Set `refusal` to why the install must not go on, or to nothing if the CLI says that no owner is running.
# Any other failure of the CLI may hide one.
function(check_for_owner refusal)
    execute_process(COMMAND "${SENTINEL_INSTALL_CLI}" status
        RESULT_VARIABLE result OUTPUT_QUIET ERROR_VARIABLE reason TIMEOUT 30)
    set(text "")
    if(result STREQUAL "0" OR result STREQUAL "2")
        string(CONCAT text "The Sentinel monitoring owner is running, so nothing was installed in\n"
            "   ${CMAKE_INSTALL_PREFIX}\n"
            " Stop it with `sentinel stop`, then install again.")
    elseif(NOT result STREQUAL "1" OR NOT reason MATCHES "Sentinel monitoring owner is unreachable")
        string(STRIP "${reason}" reason)
        string(CONCAT text "Cannot tell whether a Sentinel monitoring owner is running, so nothing was installed in\n"
            "   ${CMAKE_INSTALL_PREFIX}\n"
            " Run `sentinel stop`, then install again.\n"
            " `sentinel status` ended with ${result}: ${reason}")
    endif()
    set(${refusal} "${text}" PARENT_SCOPE)
endfunction()

check_for_owner(refusal)
if(NOT refusal STREQUAL "")
    message(FATAL_ERROR " ${refusal}")
endif()

# In a GLOB, `[` would start a set of characters.
function(escape_glob result path)
    string(REPLACE "[" "[[]" escaped "${path}")
    set(${result} "${escaped}" PARENT_SCOPE)
endfunction()

string(TIMESTAMP now "%Y%m%dT%H%M%SZ" UTC)
set(copied_names "")    # The names whose new executable was copied beside the one it will replace.
set(replaced_names "")  # The names already replaced, or being replaced.

# The nearest folder that is there already. A failed install removes the ones it created below it.
set(existing_folder "${CMAKE_INSTALL_PREFIX}")
while(NOT EXISTS "${existing_folder}")
    cmake_path(GET existing_folder PARENT_PATH parent)
    if(parent STREQUAL existing_folder)
        break()  # A drive that is not there.
    endif()
    set(existing_folder "${parent}")
endwhile()

# Put back every executable replaced so far, and remove the copies and the folders created, then fail.
function(undo_and_fail reason)
    set(lost "")
    foreach(name IN LISTS replaced_names)
        # The new executable may be running already, so it steps aside too.
        file(RENAME "${CMAKE_INSTALL_PREFIX}/${name}" "${CMAKE_INSTALL_PREFIX}/${name}.new-${now}" RESULT ignored)
        if(DEFINED old_${name})
            file(RENAME "${old_${name}}" "${CMAKE_INSTALL_PREFIX}/${name}" RESULT error)
            if(NOT error STREQUAL "0")
                string(APPEND lost "\n Could not put back ${old_${name}}: ${error}")
            endif()
        endif()
    endforeach()
    set(left "")
    foreach(name IN LISTS copied_names)
        file(REMOVE "${CMAKE_INSTALL_PREFIX}/${name}.new-${now}")
        if(EXISTS "${CMAKE_INSTALL_PREFIX}/${name}.new-${now}")
            string(APPEND left "\n Still in use, so left for a later install to delete: ${name}.new-${now}")
        endif()
    endforeach()
    set(folder "${CMAKE_INSTALL_PREFIX}")
    while(NOT folder STREQUAL existing_folder)
        escape_glob(pattern "${folder}")
        file(GLOB contents "${pattern}/*")
        if(NOT contents STREQUAL "")
            break()
        endif()
        file(REMOVE_RECURSE "${folder}")
        cmake_path(GET folder PARENT_PATH folder)
    endwhile()
    if(lost STREQUAL "")
        set(lost "\n Any earlier executables are still in place.")
    endif()
    message(FATAL_ERROR " ${reason}${lost}${left}")
endfunction()

# Copy everything first, since copying is what is most likely to fail, such as on a full disk.
file(MAKE_DIRECTORY "${CMAKE_INSTALL_PREFIX}")
foreach(executable IN LISTS executables)
    get_filename_component(name "${executable}" NAME)
    list(APPEND copied_names "${name}")
    file(COPY_FILE "${executable}" "${CMAKE_INSTALL_PREFIX}/${name}.new-${now}" RESULT error)
    if(NOT error STREQUAL "0")
        undo_and_fail("Cannot copy ${executable} to ${CMAKE_INSTALL_PREFIX}: ${error}")
    endif()
endforeach()

check_for_owner(refusal)
if(NOT refusal STREQUAL "")
    undo_and_fail("${refusal}")
endif()

# Windows lets a running program be renamed but not overwritten, so each earlier executable steps aside.
foreach(name IN LISTS copied_names)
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
    list(APPEND replaced_names "${name}")
    file(RENAME "${installed}.new-${now}" "${installed}" RESULT error)
    if(NOT error STREQUAL "0")
        undo_and_fail("Cannot replace ${installed}: ${error}")
    endif()
endforeach()

# An owner that started since the check above may run from an executable that was renamed. This finds one
# that answers by now. Not found is one started just before its executable was renamed that does not answer
# yet: it keeps running from the old copy until it is stopped. Any started later runs the new executable.
check_for_owner(refusal)
if(NOT refusal STREQUAL "")
    undo_and_fail("${refusal}")
endif()
foreach(name IN LISTS copied_names)
    message(STATUS "Installed: ${CMAKE_INSTALL_PREFIX}/${name}")
endforeach()

# Delete every old copy that no process runs from any more, including those just renamed, and any new
# copy that an interrupted install left.
escape_glob(pattern "${CMAKE_INSTALL_PREFIX}")
foreach(name IN LISTS copied_names)
    file(GLOB leftovers RELATIVE "${CMAKE_INSTALL_PREFIX}" "${pattern}/${name}.old-*" "${pattern}/${name}.new-*")
    foreach(leftover IN LISTS leftovers)
        file(REMOVE "${CMAKE_INSTALL_PREFIX}/${leftover}")
        if(EXISTS "${CMAKE_INSTALL_PREFIX}/${leftover}")
            message(STATUS "Still in use, so left for a later install to delete: ${CMAKE_INSTALL_PREFIX}/${leftover}")
        endif()
    endforeach()
endforeach()
