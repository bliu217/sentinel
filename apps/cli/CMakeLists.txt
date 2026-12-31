add_executable(sentinel main.cpp channel.cpp background_owner.cpp autostart.cpp autostart_location.cpp)
target_link_libraries(sentinel PRIVATE sentinel_owner_host)
set_target_properties(sentinel PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
