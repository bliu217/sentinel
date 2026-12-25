add_executable(sentinel-background WIN32 main.cpp "${PROJECT_SOURCE_DIR}/apps/cli/channel.cpp")
target_include_directories(sentinel-background PRIVATE "${PROJECT_SOURCE_DIR}/apps/cli")
target_link_libraries(sentinel-background PRIVATE sentinel_owner_host)
set_target_properties(sentinel-background PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
