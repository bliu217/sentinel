#include "requests.h"

#include "autostart.h"
#include "background_owner.h"
#include "channel.h"
#include "sentinel/monitoring/client.h"
#include "sentinel/text_encoding.h"

#include <nlohmann/json.hpp>

#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace sentinel::desktop {
namespace {

using Json = nlohmann::json;
/** Carries out one checked request and returns its reply, without the id. */
using Action = std::function<Json()>;

/** The deepest nesting accepted. Encoding recurses, so without a limit one request could end the helper. */
constexpr int MAX_DEPTH = 64;

/** The kinds of error that the helper reports itself, which the README's "Desktop helper" section explains. */
enum class HelperErrorKind {
    NotRunning, ConnectionFailed, RequestTooLarge, AlreadyRunning, MissingExecutable, LaunchFailed, OwnerEnded,
    NotAnswering, AutostartFailed, StopNotAllowed, InvalidRequest, UnknownCommand, InternalError
};

/** The name of `kind` in replies, on which the desktop app relies. */
[[nodiscard]] const char* nameOf(HelperErrorKind kind) {
    switch (kind) {
    case HelperErrorKind::NotRunning: return "NotRunning";
    case HelperErrorKind::ConnectionFailed: return "ConnectionFailed";
    case HelperErrorKind::RequestTooLarge: return "RequestTooLarge";
    case HelperErrorKind::AlreadyRunning: return "AlreadyRunning";
    case HelperErrorKind::MissingExecutable: return "MissingExecutable";
    case HelperErrorKind::LaunchFailed: return "LaunchFailed";
    case HelperErrorKind::OwnerEnded: return "OwnerEnded";
    case HelperErrorKind::NotAnswering: return "NotAnswering";
    case HelperErrorKind::AutostartFailed: return "AutostartFailed";
    case HelperErrorKind::StopNotAllowed: return "StopNotAllowed";
    case HelperErrorKind::InvalidRequest: return "InvalidRequest";
    case HelperErrorKind::UnknownCommand: return "UnknownCommand";
    default: return "InternalError";
    }
}

/** An error that the helper reports itself; the owner's errors keep their own kinds. */
class HelperError : public std::runtime_error {
public:
    HelperError(HelperErrorKind kind, const std::string& message) : std::runtime_error(message), kind_(kind) {}
    [[nodiscard]] HelperErrorKind kind() const noexcept { return kind_; }
private:
    HelperErrorKind kind_;
};

/** An exception's message as UTF-8: one with a path or Windows's own text is in the ANSI code page. */
[[nodiscard]] std::string describe(const std::exception& error) {
    return text::toUtf8(text::fromAnsiCodePage(error.what()));
}

[[nodiscard]] Json errorReply(HelperErrorKind kind, std::string message) {
    return {{"error", {{"source", "helper"}, {"kind", nameOf(kind)}, {"message", std::move(message)}}}};
}

/** The reply that `action` returns, or else one for what it throws. */
[[nodiscard]] Json run(const Action& action) {
    try {
        return action();
    } catch (const HelperError& error) {
        return errorReply(error.kind(), error.what());
    } catch (const monitoring::NoOwnerError&) {
        return errorReply(HelperErrorKind::NotRunning, "No Sentinel monitoring owner is running");
    } catch (const monitoring::ConnectionError& error) {
        return errorReply(HelperErrorKind::ConnectionFailed, describe(error));
    } catch (const std::exception& error) {
        return errorReply(HelperErrorKind::InternalError, describe(error));
    } catch (...) {
        return errorReply(HelperErrorKind::InternalError, "The helper failed for an unknown reason");
    }
}

void send(const LineWriter& write, const Json& id, Json reply) {
    reply["id"] = id;
    write(reply.dump(-1, ' ', false, Json::error_handler_t::replace));
}

/** Run `action` and send its reply. Lets nothing escape, since on a thread that would end the helper. */
void answer(const LineWriter& write, const Json& id, const Action& action) noexcept {
    try {
        send(write, id, run(action));
    } catch (...) {
        // Most likely out of memory for a large reply, where a small one may still do.
        try { send(write, id, errorReply(HelperErrorKind::InternalError, "The helper could not send the reply")); }
        catch (...) {}
    }
}

/** Ask the owner for one of its methods; the reply holds its result or its typed error, unchanged. */
[[nodiscard]] Json query(const std::string& method, const Json& params) {
    const monitoring::MonitoringClient client(launch::monitoringChannel());
    monitoring::Response response;
    try {
        response = client.request(method, params);
    } catch (const std::invalid_argument& error) {
        throw HelperError(HelperErrorKind::RequestTooLarge, error.what());
    }
    if (!response.error) return {{"result", std::move(*response.result)}};
    // From the raw answer, so that a field or kind this helper predates reaches the app too.
    Json error = Json::parse(response.raw).at("error");
    error["source"] = "owner";
    return {{"error", std::move(error)}};
}

/** Start the owner in the background, as `sentinel start --background` does. */
[[nodiscard]] Json startOwner() {
    try {
        const launch::OwnerLifetime lifetime =
            launch::startBackgroundOwner(std::nullopt, launch::monitoringChannel());
        return {{"result", {{"mayEndWithCaller", lifetime == launch::OwnerLifetime::MayEndWithCaller}}}};
    } catch (const monitoring::OwnerAlreadyRunningError& error) {
        throw HelperError(HelperErrorKind::AlreadyRunning, describe(error));
    } catch (const launch::MissingBackgroundExecutableError& error) {
        throw HelperError(HelperErrorKind::MissingExecutable, describe(error));
    } catch (const launch::OwnerEndedError& error) {
        throw HelperError(HelperErrorKind::OwnerEnded, describe(error));
    } catch (const launch::OwnerNotAnsweringError& error) {
        throw HelperError(HelperErrorKind::NotAnswering, describe(error));
    } catch (const std::runtime_error& error) {
        throw HelperError(HelperErrorKind::LaunchFailed, describe(error));
    }
}

[[nodiscard]] const char* nameOf(launch::StartupAppsSwitch value) {
    switch (value) {
    case launch::StartupAppsSwitch::On: return "On";
    case launch::StartupAppsSwitch::Off: return "Off";
    default: return "Unknown";
    }
}

/** Carry out an autostart command and reply with the sign-in entry as it then is. */
[[nodiscard]] Json answerAutostart(std::optional<launch::AutostartEntry> (*carryOut)()) {
    try {
        const std::optional<launch::AutostartEntry> entry = carryOut();
        if (!entry) return {{"result", {{"entry", nullptr}}}};
        return {{"result", {{"entry", {{"command", text::toUtf8(entry->command)},
            {"hasExecutable", entry->hasExecutable}, {"startupApps", nameOf(entry->startupApps)}}}}}};
    } catch (const launch::MissingBackgroundExecutableError& error) {
        throw HelperError(HelperErrorKind::MissingExecutable, describe(error));
    } catch (const std::runtime_error& error) {
        throw HelperError(HelperErrorKind::AutostartFailed, describe(error));
    }
}

/**
 * Runs tasks one at a time in the order added, on a thread that lasts only while there are any. Used
 * until the process exits, so that the thread never outlives it.
 */
class OrderedTasks {
public:
    /**
     * Run `task`, which must let nothing escape, after those already added. Throws, without adding it, when
     * no thread can be created.
     */
    void add(std::function<void()> task) {
        const std::lock_guard lock(mutex_);
        tasks_.push_back(std::move(task));
        if (isRunning_) return;
        try {
            std::thread([this] { run(); }).detach();
        } catch (...) {
            tasks_.pop_back();
            throw;
        }
        isRunning_ = true;
    }
private:
    void run() {
        std::unique_lock lock(mutex_);
        while (!tasks_.empty()) {
            const std::function<void()> task = std::move(tasks_.front());
            tasks_.pop_front();
            lock.unlock();
            task();
            lock.lock();
        }
        isRunning_ = false;
    }
    std::mutex mutex_;
    std::deque<std::function<void()>> tasks_;
    bool isRunning_{false};
};

/** Runs whatever reads or changes the sign-in entry, in the order sent. */
[[nodiscard]] OrderedTasks& autostartTasks() {
    static OrderedTasks tasks;
    return tasks;
}

/**
 * Have the owner save its database size limit, and remove an earlier one from the sign-in entry, which
 * would override it. Replies once both are done.
 */
void answerMaxDatabaseSize(const LineWriter& write, const Json& id, const Json& params) noexcept {
    try {
        const Json reply = run([&] { return query(monitoring::SET_MAX_DATABASE_SIZE_METHOD, params); });
        if (reply.contains("error")) return answer(write, id, [&] { return reply; });
        autostartTasks().add([=] {
            answer(write, id, [&] {
                try {
                    launch::removeAutostartSizeLimit();
                } catch (const std::runtime_error& error) {
                    throw HelperError(HelperErrorKind::AutostartFailed, "The limit was saved, but the one in the "
                        "sign-in entry, which overrides it, could not be removed: " + describe(error));
                }
                return reply;
            });
        });
    } catch (...) {
        answer(write, id, [failure = std::current_exception()]() -> Json { std::rethrow_exception(failure); });
    }
}

/** Parse one line; a discarded value when it is not JSON or is nested too deeply. */
[[nodiscard]] Json parse(std::string_view line) {
    bool isTooDeep = false;
    Json request = Json::parse(line, [&](int depth, Json::parse_event_t, Json&) {
        isTooDeep = isTooDeep || depth > MAX_DEPTH;
        return !isTooDeep;
    }, false);
    return isTooDeep ? Json(Json::value_t::discarded) : request;
}

/** The text field `name` of a request. */
[[nodiscard]] std::string requireText(const Json& request, const char* name) {
    const auto value = request.find(name);
    if (value == request.end() || !value->is_string()) {
        throw HelperError(HelperErrorKind::InvalidRequest,
            std::string("The request needs a `") + name + "`, which is text");
    }
    return value->get<std::string>();
}

[[noreturn]] void refuseStop() {
    throw HelperError(HelperErrorKind::StopNotAllowed, "The desktop app cannot stop Sentinel; `sentinel stop` does");
}

/** Carry out a request with a usable id, or start to. */
void dispatch(const Json& request, const LineWriter& write) {
    const Json& id = request.at("id");
    const std::string command = requireText(request, "command");
    if (command == "query") {
        const std::string method = requireText(request, "method");
        // The desktop app may start the owner but never stop it (ADR 0006).
        if (method == "stop") refuseStop();
        const Json params = request.contains("params") ? request.at("params") : Json::object();
        if (method == monitoring::SET_MAX_DATABASE_SIZE_METHOD) {
            std::thread([=] { answerMaxDatabaseSize(write, id, params); }).detach();
            return;
        }
        std::thread([=] { answer(write, id, [&] { return query(method, params); }); }).detach();
        return;
    }
    if (command == "start") {
        std::thread([=] { answer(write, id, startOwner); }).detach();
        return;
    }
    // Not on this thread, which a registered executable on an unresponsive network path would hold up, but
    // one after another, so that changes happen in the order sent.
    const auto addAutostart = [&](std::optional<launch::AutostartEntry> (*carryOut)()) {
        autostartTasks().add([=] { answer(write, id, [&] { return answerAutostart(carryOut); }); });
    };
    if (command == "autostartStatus") return addAutostart(launch::readAutostart);
    if (command == "autostartEnable") {
        return addAutostart([] { return std::optional(launch::enableAutostart()); });
    }
    if (command == "autostartDisable") {
        return addAutostart([] { launch::disableAutostart(); return launch::readAutostart(); });
    }
    if (command == "stop") refuseStop();
    throw HelperError(HelperErrorKind::UnknownCommand, "Unknown command: " + command);
}

}  // namespace

void handleRequest(std::string_view line, const LineWriter& write) noexcept {
    Json id;
    try {
        const Json request = parse(line);
        if (!request.is_object()) {
            throw HelperError(HelperErrorKind::InvalidRequest, "A request is one JSON object on one line");
        }
        const auto given = request.find("id");
        if (given == request.end() || !(given->is_string() || given->is_number_integer())) {
            throw HelperError(HelperErrorKind::InvalidRequest,
                "A request needs an `id`, which is text or a whole number");
        }
        id = *given;
        dispatch(request, write);
    } catch (...) {
        // Anything refused, and a thread that could not be created.
        answer(write, id, [failure = std::current_exception()]() -> Json { std::rethrow_exception(failure); });
    }
}

}  // namespace sentinel::desktop
