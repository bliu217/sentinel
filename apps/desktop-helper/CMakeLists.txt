# The desktop app's way to the owner. It links no engine code, so it can never open sentinel.db (ADR 0008).
add_executable(sentinel-desktop-helper main.cpp crash.cpp requests.cpp)
target_link_libraries(sentinel-desktop-helper PRIVATE sentinel_launch sentinel_production_locations)
set_target_properties(sentinel-desktop-helper PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")

if(SENTINEL_BUILD_TESTS)
    add_subdirectory(tests)
endif()
