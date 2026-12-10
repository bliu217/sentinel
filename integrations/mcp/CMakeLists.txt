# The MCP adapter links only the shared client, so it can never open sentinel.db (ADR 0005).
add_library(sentinel_mcp STATIC src/server.cpp src/tool_results.cpp src/tools.cpp)
target_include_directories(sentinel_mcp PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(sentinel_mcp PUBLIC sentinel_client)

add_executable(sentinel-mcp src/main.cpp src/channel.cpp)
target_include_directories(sentinel-mcp PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(sentinel-mcp PRIVATE sentinel_mcp)
set_target_properties(sentinel-mcp PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")

if(SENTINEL_BUILD_TESTS)
    add_subdirectory(tests)
endif()
