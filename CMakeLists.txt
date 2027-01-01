cmake_minimum_required(VERSION 3.21)
include(cmake/DefaultInstallPrefix.cmake)
project(sentinel VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

include(FetchContent)
FetchContent_Declare(sqlite_amalgamation
    URL https://www.sqlite.org/2024/sqlite-amalgamation-3460100.zip
    URL_HASH SHA256=77823cb110929c2bcb0f5d48e4833b5c59a8a6e40cdea3936b99e199dbbe5784
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(sqlite_amalgamation)
add_library(sentinel_sqlite STATIC "${sqlite_amalgamation_SOURCE_DIR}/sqlite3.c")
target_include_directories(sentinel_sqlite PUBLIC "${sqlite_amalgamation_SOURCE_DIR}")

FetchContent_Declare(nlohmann_json
    URL https://github.com/nlohmann/json/archive/refs/tags/v3.11.3.zip
    URL_HASH SHA256=04022b05d806eb5ff73023c280b68697d12b93e1b7267a0b22a1a39ec7578069
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(nlohmann_json)

option(SENTINEL_BUILD_TESTS "Build unit tests" ON)
if(SENTINEL_BUILD_TESTS)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.15.2
    )
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
    enable_testing()
endif()

add_subdirectory(engine)
add_subdirectory(apps/launch)
add_subdirectory(apps/background)
add_subdirectory(apps/cli)
add_subdirectory(apps/desktop-helper)
add_subdirectory(integrations/mcp)

# Not install(TARGETS), which cannot replace an executable that is running.
install(CODE "set(default_prefix [[${SENTINEL_DEFAULT_INSTALL_PREFIX}]])
set(default_folder [[${SENTINEL_DEFAULT_INSTALL_FOLDER}]])
set(executables
    [[$<TARGET_FILE:sentinel>]] [[$<TARGET_FILE:sentinel-background>]]
    [[$<TARGET_FILE:sentinel-desktop-helper>]] [[$<TARGET_FILE:sentinel-mcp>]])
if(NOT DEFINED SENTINEL_INSTALL_CLI)
    set(SENTINEL_INSTALL_CLI [[$<TARGET_FILE:sentinel>]])
endif()")
install(SCRIPT cmake/InstallExecutables.cmake)
