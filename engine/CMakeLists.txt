# Text encoding conversions shared by the engine, the client, and the CLI.
add_library(sentinel_text STATIC src/text_encoding.cpp)
target_include_directories(sentinel_text PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")

add_library(sentinel_engine STATIC
    src/monitoring/monitor.cpp
    src/monitoring/history.cpp
    src/monitoring/diagnostic_log.cpp
    src/monitoring/settings.cpp
    src/monitoring/power_notifications.cpp
    src/paths.cpp
    src/telemetry/system_collector.cpp
    src/telemetry/process_collector.cpp
    src/telemetry/system_process_list.cpp
    src/telemetry/process_tracker.cpp
    src/telemetry/process_aggregator.cpp
    src/storage/sqlite_store.cpp
    src/storage/packed_data.cpp
    src/storage/history_summary.cpp
    src/storage/history_totals.cpp
    src/storage/tick_block.cpp
    src/storage/tick_block_unpacker.cpp
    src/storage/anomaly_episodes.cpp
    src/storage/archive_manager.cpp
    src/attribution/anomaly_event.cpp
    src/detection/anomaly_detector.cpp
)
target_include_directories(sentinel_engine PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(sentinel_engine PUBLIC sentinel_text sentinel_sqlite nlohmann_json::nlohmann_json)
if(WIN32)
    target_link_libraries(sentinel_engine PUBLIC ntdll Shell32 Ole32 Advapi32 PowrProf Cabinet)
endif()

# The reusable client has no SQLite/collector dependency.
add_library(sentinel_client STATIC src/monitoring/protocol.cpp src/monitoring/pipe_transport.cpp)
target_include_directories(sentinel_client PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(sentinel_client PUBLIC sentinel_text nlohmann_json::nlohmann_json Advapi32)

# Runs the owner over the engine and the pipe, for each executable that can be the owner.
add_library(sentinel_owner_host STATIC src/monitoring/owner_host.cpp)
target_link_libraries(sentinel_owner_host PUBLIC sentinel_engine sentinel_client)

if(MSVC)
    foreach(target sentinel_text sentinel_engine sentinel_client)
        target_compile_options(${target} PUBLIC /W4 /permissive-)
        target_compile_definitions(${target} PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
    endforeach()
endif()

# Preserve the existing library target for downstream CMake users.
add_library(sentinel_telemetry ALIAS sentinel_engine)

if(SENTINEL_BUILD_TESTS)
    add_subdirectory(tests)
endif()
