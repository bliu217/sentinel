# Included before project(), which would otherwise choose a folder below Program Files, where only an
# administrator can install. A prefix given by the user is kept.
#
# SENTINEL_DEFAULT_INSTALL_PREFIX records the default this build directory was given, or is empty when it
# was given a prefix. InstallExecutables.cmake compares the two to resolve the default again when installing.
set(SENTINEL_DEFAULT_INSTALL_FOLDER "Programs/Sentinel")  # Below %LOCALAPPDATA%, also when installing.
set(default_prefix "$ENV{LOCALAPPDATA}/${SENTINEL_DEFAULT_INSTALL_FOLDER}")
file(TO_CMAKE_PATH "${default_prefix}" default_prefix)

if(NOT DEFINED CMAKE_INSTALL_PREFIX AND NOT DEFINED ENV{CMAKE_INSTALL_PREFIX})
    set(use_default ON)
elseif(DEFINED CACHE{sentinel_SOURCE_DIR} AND NOT DEFINED CACHE{SENTINEL_DEFAULT_INSTALL_PREFIX})
    # Configured before Sentinel had a default, so the folder that CMake chose then was not given by the user.
    file(TO_CMAKE_PATH "$ENV{ProgramFiles}/sentinel" program_files)
    file(TO_CMAKE_PATH "$ENV{ProgramFiles\(x86\)}/sentinel" program_files_x86)
    if(CMAKE_INSTALL_PREFIX STREQUAL program_files OR CMAKE_INSTALL_PREFIX STREQUAL program_files_x86)
        set(use_default ON)
    endif()
endif()

if(use_default)
    set(CMAKE_INSTALL_PREFIX "${default_prefix}" CACHE PATH "Folder that `cmake --install` installs into" FORCE)
    set(SENTINEL_DEFAULT_INSTALL_PREFIX "${default_prefix}" CACHE INTERNAL "")
elseif(NOT DEFINED CACHE{SENTINEL_DEFAULT_INSTALL_PREFIX})
    set(SENTINEL_DEFAULT_INSTALL_PREFIX "" CACHE INTERNAL "")
endif()
