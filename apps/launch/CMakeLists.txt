# Starts the background owner and manages autostart, for the CLI and the desktop helper (ADR 0008).
# It uses only the shared client, so that linking it brings in no engine code.
add_library(sentinel_launch STATIC background_owner.cpp autostart.cpp)
target_include_directories(sentinel_launch PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(sentinel_launch PUBLIC sentinel_client Shell32 Advapi32)

# The user's own owner channel and sign-in entries, which only production executables link. Apart from
# the library, so that a test build without its substitutes fails to link instead of reaching them.
add_library(sentinel_production_locations STATIC channel.cpp autostart_location.cpp)
target_link_libraries(sentinel_production_locations PUBLIC sentinel_launch)
