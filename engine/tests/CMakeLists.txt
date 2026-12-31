add_executable(sentinel_tests
    cpu_math_test.cpp
    process_telemetry_test.cpp
    anomaly_detector_test.cpp
    event_attribution_test.cpp
    text_encoding_test.cpp
    persistence_test.cpp
    monitoring_test.cpp
)
set_target_properties(sentinel_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
target_link_libraries(sentinel_tests PRIVATE sentinel_engine sentinel_client GTest::gtest_main)
target_include_directories(sentinel_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/src")
add_executable(sentinel_test_owner monitoring_test_owner.cpp)
target_link_libraries(sentinel_test_owner PRIVATE sentinel_engine sentinel_client)
set_target_properties(sentinel_test_owner PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
add_dependencies(sentinel_tests sentinel_test_owner)
# The production CLI entry point, with its data paths, owner channel, and registry location read from the environment.
add_executable(sentinel_test_cli "${PROJECT_SOURCE_DIR}/apps/cli/main.cpp"
    "${PROJECT_SOURCE_DIR}/apps/cli/background_owner.cpp" "${PROJECT_SOURCE_DIR}/apps/cli/autostart.cpp"
    monitoring_cli_paths.cpp monitoring_cli_channel.cpp autostart_test_location.cpp)
target_include_directories(sentinel_test_cli PRIVATE "${PROJECT_SOURCE_DIR}/apps/cli")
target_link_libraries(sentinel_test_cli PRIVATE sentinel_owner_host)
set_target_properties(sentinel_test_cli PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
# The production background entry point, with the same substitutes; the tests install it beside the CLI.
add_executable(sentinel_test_background WIN32 "${PROJECT_SOURCE_DIR}/apps/background/main.cpp"
    monitoring_cli_paths.cpp monitoring_cli_channel.cpp)
target_include_directories(sentinel_test_background PRIVATE "${PROJECT_SOURCE_DIR}/apps/cli")
target_link_libraries(sentinel_test_background PRIVATE sentinel_owner_host)
set_target_properties(sentinel_test_background PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
add_dependencies(sentinel_tests sentinel_test_cli sentinel_test_background sentinel sentinel-background)
include(GoogleTest)
set(CMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE PRE_TEST)
gtest_discover_tests(sentinel_tests)
# Runs the install rules of this build into temporary folders, asking the test CLI about a running owner.
add_executable(sentinel_install_tests install_test.cpp)
set_target_properties(sentinel_install_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
target_link_libraries(sentinel_install_tests PRIVATE sentinel_client GTest::gtest_main)
target_compile_definitions(sentinel_install_tests PRIVATE
    SENTINEL_BUILD_DIRECTORY=L"${PROJECT_BINARY_DIR}"
    SENTINEL_CMAKE_COMMAND=L"${CMAKE_COMMAND}"
    SENTINEL_CONFIGURATION=L"$<CONFIG>")
add_dependencies(sentinel_install_tests sentinel sentinel-background sentinel-mcp sentinel_test_cli sentinel_test_mcp)
# Each install writes the same manifest in the build directory.
gtest_discover_tests(sentinel_install_tests PROPERTIES RESOURCE_LOCK sentinel_install)
