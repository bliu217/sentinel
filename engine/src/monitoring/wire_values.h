#pragma once

#include "sentinel/monitoring/client.h"
#include "sentinel/storage/sqlite_store.h"
#include "sentinel/text_encoding.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <optional>

/** Protocol encodings shared by the status answer and history answers: every enumerated value as its name. */

namespace sentinel::monitoring {

NLOHMANN_JSON_SERIALIZE_ENUM(MonitoringState, {
    {MonitoringState::Starting, "Starting"}, {MonitoringState::Operating, "Operating"},
    {MonitoringState::Recovering, "Recovering"}, {MonitoringState::Failed, "Failed"},
    {MonitoringState::Stopped, "Stopped"}})
NLOHMANN_JSON_SERIALIZE_ENUM(Availability, {
    {Availability::Unavailable, "Unavailable"}, {Availability::Baseline, "Baseline"},
    {Availability::Available, "Available"}})
// The first entry is what any name missing from this table decodes to; an owner never sends it.
NLOHMANN_JSON_SERIALIZE_ENUM(ErrorKind, {
    {ErrorKind::Unrecognized, nullptr}, {ErrorKind::UnknownMethod, "UnknownMethod"}, {ErrorKind::InvalidParams, "InvalidParams"},
    {ErrorKind::Unavailable, "Unavailable"}, {ErrorKind::TooLarge, "TooLarge"}})
NLOHMANN_JSON_SERIALIZE_ENUM(ErrorReason, {
    {ErrorReason::Unrecognized, nullptr}, {ErrorReason::Timeout, "Timeout"}, {ErrorReason::Unreadable, "Unreadable"}})

}  // namespace sentinel::monitoring

namespace sentinel::telemetry {

NLOHMANN_JSON_SERIALIZE_ENUM(CollectionOperation, {
    {CollectionOperation::None, "None"}, {CollectionOperation::GetSystemTimes, "GetSystemTimes"},
    {CollectionOperation::GlobalMemoryStatusEx, "GlobalMemoryStatusEx"},
    {CollectionOperation::ReadProcessList, "ReadProcessList"}})

}  // namespace sentinel::telemetry

namespace sentinel::detection {

NLOHMANN_JSON_SERIALIZE_ENUM(EventType, {
    {EventType::HighCpu, "HighCpu"}, {EventType::HighMemory, "HighMemory"},
    {EventType::SamplingDelay, "SamplingDelay"}})
NLOHMANN_JSON_SERIALIZE_ENUM(EventState, {
    {EventState::Started, "Started"}, {EventState::Stopped, "Stopped"}, {EventState::Occurred, "Occurred"}})

}  // namespace sentinel::detection

namespace sentinel::storage {

NLOHMANN_JSON_SERIALIZE_ENUM(EpisodeEnd, {
    {EpisodeEnd::Observed, "Observed"}, {EpisodeEnd::InProgress, "InProgress"}, {EpisodeEnd::NotObserved, "NotObserved"}})
NLOHMANN_JSON_SERIALIZE_ENUM(GapCause, {
    {GapCause::Recovery, "Recovery"}, {GapCause::OwnerStopped, "OwnerStopped"},
    {GapCause::OwnerInterrupted, "OwnerInterrupted"}, {GapCause::Suspension, "Suspension"}})

}  // namespace sentinel::storage

namespace sentinel::monitoring::detail {

/** A UTC time as the protocol sends it: integer milliseconds since the Unix epoch. */
[[nodiscard]] inline std::int64_t millis(std::chrono::system_clock::time_point value) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(value.time_since_epoch()).count();
}

template<class T>
[[nodiscard]] nlohmann::json encodeOptional(const std::optional<T>& value) {
    return value ? nlohmann::json(*value) : nlohmann::json(nullptr);
}

/** One process group as every response names it: canonical name, CPU, memory, and member coverage. */
[[nodiscard]] inline nlohmann::json encodeProcessGroup(const telemetry::ProcessGroup& group) {
    return {{"name", text::toUtf8(group.name)}, {"cpuUsagePercent", encodeOptional(group.cpuUsagePercent)},
        {"workingSetBytes", group.workingSetBytes}, {"privateBytes", group.privateBytes},
        {"processCount", group.processCount},
        {"measuredProcessCount", encodeOptional(group.measuredProcessCount)}};
}

}  // namespace sentinel::monitoring::detail
