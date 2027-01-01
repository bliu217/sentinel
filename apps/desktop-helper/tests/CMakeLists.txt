# The production helper, with its owner channel and registry location read from the environment.
add_executable(sentinel_test_desktop_helper ../main.cpp ../crash.cpp ../requests.cpp
    "${PROJECT_SOURCE_DIR}/engine/tests/monitoring_cli_channel.cpp"
    "${PROJECT_SOURCE_DIR}/engine/tests/autostart_test_location.cpp")
target_include_directories(sentinel_test_desktop_helper PRIVATE "${PROJECT_SOURCE_DIR}/engine/tests")
target_link_libraries(sentinel_test_desktop_helper PRIVATE sentinel_launch)
set_target_properties(sentinel_test_desktop_helper PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")

add_executable(sentinel_desktop_helper_tests desktop_helper_test.cpp)
set_target_properties(sentinel_desktop_helper_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
target_link_libraries(sentinel_desktop_helper_tests PRIVATE sentinel_client GTest::gtest_main)
target_include_directories(sentinel_desktop_helper_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/tests")
add_dependencies(sentinel_desktop_helper_tests sentinel_test_desktop_helper sentinel_test_cli
    sentinel_test_background sentinel-desktop-helper sentinel)

include(GoogleTest)
gtest_discover_tests(sentinel_desktop_helper_tests DISCOVERY_MODE PRE_TEST)
