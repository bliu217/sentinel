#include "protocol.h"

#include "wire_values.h"
#include "sentinel/text_encoding.h"

#include <nlohmann/json.hpp>

namespace sentinel::monitoring {
namespace {

using Json = nlohmann::json;

using detail::encodeOptional;
using detail::millis;

template<class T>
void decodeOptional(const Json& value, std::optional<T>& result) {
    if (value.is_null()) result.reset();
    else result = value.get<T>();
}

[[nodiscard]] std::chrono::system_clock::time_point utc(std::int64_t value) {
    return std::chrono::system_clock::time_point{std::chrono::milliseconds(value)};
}

}  // namespace

void to_json(Json& json, const Diagnostic& value) {
    json = {{"utcMs", value.utcMs}, {"source", value.source}, {"operation", value.operation},
        {"message", value.message}, {"code", encodeOptional(value.code)}, {"generation", value.generation}};
}

void from_json(const Json& json, Diagnostic& value) {
    json.at("utcMs").get_to(value.utcMs);
    json.at("source").get_to(value.source);
    json.at("operation").get_to(value.operation);
    json.at("message").get_to(value.message);
    decodeOptional(json.at("code"), value.code);
    json.at("generation").get_to(value.generation);
}

void to_json(Json& json, const EpisodeInProgress& value) {
    json = {{"type", value.type}, {"startedUtcMs", value.startedUtcMs}, {"valueAtStart", value.valueAtStart}};
}

void from_json(const Json& json, EpisodeInProgress& value) {
    json.at("type").get_to(value.type);
    json.at("startedUtcMs").get_to(value.startedUtcMs);
    json.at("valueAtStart").get_to(value.valueAtStart);
}

void to_json(Json& json, const SourceHealth& value) {
    json = {{"availability", value.availability}, {"lastSuccessUtcMs", encodeOptional(value.lastSuccessUtcMs)},
        {"consecutiveFailures", value.consecutiveFailures}, {"attemptedUtcMs", millis(value.report.attemptedAt)},
        {"operation", value.report.operation}, {"errorCode", encodeOptional(value.report.errorCode)},
        {"isBaseline", value.report.isBaseline}, {"hasCpuBaseline", value.report.hasCpuBaseline},
        {"enumerated", value.report.enumerated}, {"read", value.report.read}, {"skipped", value.report.skipped}};
}

void from_json(const Json& json, SourceHealth& value) {
    json.at("availability").get_to(value.availability);
    decodeOptional(json.at("lastSuccessUtcMs"), value.lastSuccessUtcMs);
    json.at("consecutiveFailures").get_to(value.consecutiveFailures);
    value.report.attemptedAt = utc(json.at("attemptedUtcMs").get<std::int64_t>());
    json.at("operation").get_to(value.report.operation);
    decodeOptional(json.at("errorCode"), value.report.errorCode);
    json.at("isBaseline").get_to(value.report.isBaseline);
    json.at("hasCpuBaseline").get_to(value.report.hasCpuBaseline);
    json.at("enumerated").get_to(value.report.enumerated);
    json.at("read").get_to(value.report.read);
    json.at("skipped").get_to(value.report.skipped);
}

void to_json(Json& json, const SavedSnapshot& value) {
    json = {{"ownerId", value.ownerId}, {"generation", value.generation}, {"sequence", value.sequence},
        {"tickUtcMs", value.tickUtcMs}, {"system", nullptr}, {"processes", nullptr}};
    if (value.system) {
        json["system"] = {{"utcMs", millis(value.system->utcTimestamp)},
            {"cpuUsagePercent", value.system->cpuUsagePercent}, {"memoryUsedBytes", value.system->memoryUsedBytes},
            {"memoryAvailableBytes", value.system->memoryAvailableBytes}};
    }
    if (value.processes) {
        Json groups = Json::array();
        for (const telemetry::ProcessGroup& group : value.processes->groups) {
            groups.push_back(detail::encodeProcessGroup(group));
        }
        json["processes"] = {{"utcMs", millis(value.processes->time.utc)}, {"groups", std::move(groups)}};
    }
}

void from_json(const Json& json, SavedSnapshot& value) {
    json.at("ownerId").get_to(value.ownerId);
    json.at("generation").get_to(value.generation);
    json.at("sequence").get_to(value.sequence);
    json.at("tickUtcMs").get_to(value.tickUtcMs);
    if (!json.at("system").is_null()) {
        const Json& system = json.at("system");
        value.system = telemetry::SystemSample{.cpuUsagePercent = system.at("cpuUsagePercent").get<double>(),
            .memoryUsedBytes = system.at("memoryUsedBytes").get<std::uint64_t>(),
            .memoryAvailableBytes = system.at("memoryAvailableBytes").get<std::uint64_t>(),
            .utcTimestamp = utc(system.at("utcMs").get<std::int64_t>())};
    }
    if (!json.at("processes").is_null()) {
        const Json& processes = json.at("processes");
        value.processes.emplace();
        value.processes->time.utc = utc(processes.at("utcMs").get<std::int64_t>());
        for (const Json& group : processes.at("groups")) {
            telemetry::ProcessGroup item;
            item.name = text::fromUtf8(group.at("name").get<std::string>());
            decodeOptional(group.at("cpuUsagePercent"), item.cpuUsagePercent);
            group.at("workingSetBytes").get_to(item.workingSetBytes);
            group.at("privateBytes").get_to(item.privateBytes);
            group.at("processCount").get_to(item.processCount);
            if (const auto measured = group.find("measuredProcessCount"); measured != group.end()) {
                decodeOptional(*measured, item.measuredProcessCount);
            }
            value.processes->groups.push_back(std::move(item));
        }
    }
}

void to_json(Json& json, const MonitoringHealth& value) {
    json = {{"state", value.state}, {"system", value.system}, {"processes", value.processes},
        {"recoveryAttempts", value.recoveryAttempts}, {"nextRecoveryUtcMs", encodeOptional(value.nextRecoveryUtcMs)},
        {"gapStartedUtcMs", encodeOptional(value.gapStartedUtcMs)},
        {"lastGapMilliseconds", encodeOptional(value.lastGapMilliseconds)},
        {"lastFailure", encodeOptional(value.lastFailure)}, {"hasLoggingFailure", value.hasLoggingFailure}};
}

void from_json(const Json& json, MonitoringHealth& value) {
    json.at("state").get_to(value.state);
    json.at("system").get_to(value.system);
    json.at("processes").get_to(value.processes);
    json.at("recoveryAttempts").get_to(value.recoveryAttempts);
    decodeOptional(json.at("nextRecoveryUtcMs"), value.nextRecoveryUtcMs);
    decodeOptional(json.at("gapStartedUtcMs"), value.gapStartedUtcMs);
    decodeOptional(json.at("lastGapMilliseconds"), value.lastGapMilliseconds);
    decodeOptional(json.at("lastFailure"), value.lastFailure);
    json.at("hasLoggingFailure").get_to(value.hasLoggingFailure);
}

namespace detail {
namespace {

[[nodiscard]] Json statusToJson(const MonitoringStatus& status) {
    return Json{{"ownerId", status.ownerId}, {"generation", status.generation},
        {"health", status.health}, {"snapshot", encodeOptional(status.snapshot)},
        {"diagnostics", status.diagnostics}, {"episodesInProgress", status.episodesInProgress}};
}

[[nodiscard]] std::string respond(Json result) {
    return Json{{"protocol", PROTOCOL_VERSION}, {"result", std::move(result)}}.dump();
}

[[nodiscard]] std::string refuse(ErrorKind kind, std::string message,
    const std::optional<ErrorReason>& reason = std::nullopt) {
    Json error{{"kind", kind}, {"message", std::move(message)}};
    if (reason) error["reason"] = *reason;
    return Json{{"protocol", PROTOCOL_VERSION}, {"error", std::move(error)}}.dump();
}

[[nodiscard]] std::string refuseOversizedResponse() {
    return refuse(ErrorKind::TooLarge, "The response exceeds " + std::to_string(MAX_RESPONSE_BYTES) + " bytes");
}

/** Every answer is held to the response limit, whichever method produced it. */
[[nodiscard]] std::string limitResponse(std::string response) {
    return response.size() > MAX_RESPONSE_BYTES ? refuseOversizedResponse() : response;
}

/** Answer a method other than `status`, or refuse it as unknown. */
[[nodiscard]] std::string answerMethod(const std::string& name, const Json& params, const MethodHandler& methods) {
    std::optional<MethodAnswer> answer;
    try {
        if (methods) answer = methods(name, params);
    } catch (const std::exception& error) {
        return refuse(ErrorKind::Unavailable, std::string("The owner could not answer: ") + error.what());
    }
    if (!answer) return refuse(ErrorKind::UnknownMethod, "Unknown method: " + name);
    if (auto* error = std::get_if<ProtocolError>(&*answer)) {
        return refuse(error->kind, std::move(error->message), error->reason);
    }
    // A result too large to encode within the limit is refused rather than truncated.
    return limitResponse(respond(std::move(std::get<Json>(*answer))));
}

}  // namespace

std::string encodeRequest(const std::string& method, const Json& params) {
    return Json{{"protocol", PROTOCOL_VERSION}, {"method", method}, {"params", params}}.dump();
}

Answer answerRequest(std::string_view text, const std::function<MonitoringStatus()>& readStatus,
    bool canStop, const MethodHandler& methods) {
    const Json request = Json::parse(text, nullptr, false);
    if (!request.is_object()) return {refuse(ErrorKind::InvalidParams, "The request is not a JSON object")};
    const auto protocol = request.find("protocol");
    if (protocol == request.end() || *protocol != PROTOCOL_VERSION) {
        return {refuse(ErrorKind::InvalidParams, "Unsupported protocol; this owner speaks protocol " +
            std::to_string(PROTOCOL_VERSION))};
    }
    const auto method = request.find("method");
    if (method == request.end() || !method->is_string()) {
        return {refuse(ErrorKind::InvalidParams, "The request has no method name")};
    }
    const auto params = request.find("params");
    const Json noParams = Json::object();
    const Json& values = params == request.end() || params->is_null() ? noParams : *params;
    if (!values.is_object()) return {refuse(ErrorKind::InvalidParams, "params must be a JSON object")};
    const std::string& name = method->get_ref<const std::string&>();
    if (name == "stop" && canStop) {
        if (!values.empty()) return {refuse(ErrorKind::InvalidParams, "stop takes no parameters")};
        return {respond(Json::object()), true};
    }
    if (name != "status") return {answerMethod(name, values, methods)};
    if (!values.empty()) return {refuse(ErrorKind::InvalidParams, "status takes no parameters")};
    return {limitResponse(respond(statusToJson(readStatus())))};
}

std::string refuseOversizedRequest() {
    return refuse(ErrorKind::TooLarge, "The request exceeds " + std::to_string(MAX_REQUEST_BYTES) + " bytes");
}

Response decodeResponse(std::string raw) {
    const Json json = Json::parse(raw);
    if (json.at("protocol") != PROTOCOL_VERSION) throw std::runtime_error("Unsupported response protocol");
    Response response;
    if (const auto error = json.find("error"); error != json.end() && !error->is_null()) {
        ProtocolError value;
        error->at("kind").get_to(value.kindName);
        // A kind added by a newer owner is still a typed error: `Unrecognized`, with its name kept.
        error->at("kind").get_to(value.kind);
        error->at("message").get_to(value.message);
        if (const auto reason = error->find("reason"); reason != error->end()) decodeOptional(*reason, value.reason);
        response.error = std::move(value);
    } else {
        response.result = json.at("result");
    }
    response.raw = std::move(raw);
    return response;
}

MonitoringStatus decodeStatus(const Json& json) {
    MonitoringStatus result;
    json.at("ownerId").get_to(result.ownerId);
    json.at("generation").get_to(result.generation);
    json.at("health").get_to(result.health);
    decodeOptional(json.at("snapshot"), result.snapshot);
    json.at("diagnostics").get_to(result.diagnostics);
    json.at("episodesInProgress").get_to(result.episodesInProgress);
    return result;
}

}  // namespace detail

}  // namespace sentinel::monitoring
