add_executable(sentinel_mcp_tests mcp_test.cpp)
set_target_properties(sentinel_mcp_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
# The tests run a real owner, so they link the engine; the adapter itself never does.
target_link_libraries(sentinel_mcp_tests PRIVATE sentinel_mcp sentinel_engine GTest::gtest_main)
target_include_directories(sentinel_mcp_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/src"
    "${PROJECT_SOURCE_DIR}/engine/tests")

# The production entry point, reading its owner channel from SENTINEL_TEST_CHANNEL.
add_executable(sentinel_test_mcp "${PROJECT_SOURCE_DIR}/integrations/mcp/src/main.cpp" mcp_test_channel.cpp)
target_include_directories(sentinel_test_mcp PRIVATE "${PROJECT_SOURCE_DIR}/integrations/mcp/src")
target_link_libraries(sentinel_test_mcp PRIVATE sentinel_mcp)
set_target_properties(sentinel_test_mcp PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
add_dependencies(sentinel_mcp_tests sentinel_test_mcp sentinel-mcp sentinel)

include(GoogleTest)
gtest_discover_tests(sentinel_mcp_tests DISCOVERY_MODE PRE_TEST)
