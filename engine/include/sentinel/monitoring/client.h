#pragma once

#include "sentinel/monitoring/monitor.h"

#include <nlohmann/json.hpp>

#include <future>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>

namespace sentinel::monitoring {

/** The protocol number of each request and response; bumped only by a breaking change. */
inline constexpr int PROTOCOL_VERSION = 2;

/** The channel of the user's own owner, which `sentinel start` runs and production clients reach. */
inline constexpr const wchar_t* DEFAULT_CHANNEL = L"default";

/** Transport errors are distinct from a reachable owner's Failed health or typed error. */
class ConnectionError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/**
 * Why a reachable owner refused a request. `Unrecognized` is a kind this client
 * predates; `ProtocolError::kindName` still carries the owner's name for it.
 */
enum class ErrorKind { Unrecognized, UnknownMethod, InvalidParams, Unavailable, TooLarge };

/**
 * Why an owner was `Unavailable`: `Timeout` when a query ran past its time limit, `Unreadable`
 * when history could not be opened or read. `Unrecognized` is a reason this client predates.
 */
enum class ErrorReason { Unrecognized, Timeout, Unreadable };

struct ProtocolError {
    ErrorKind kind{ErrorKind::Unrecognized};
    /** The kind exactly as the owner named it, including one this client does not recognize. */
    std::string kindName;
    std::string message;
    /** Set for some `Unavailable` errors. */
    std::optional<ErrorReason> reason;
};

/** A typed error reported by a reachable owner; never a transport failure. */
class RequestError : public std::runtime_error {
public:
    explicit RequestError(ProtocolError error);
    [[nodiscard]] const ProtocolError& error() const noexcept { return error_; }
private:
    ProtocolError error_;
};

/** One owner answer: exactly one of `result` and `error` is set. Unknown fields are ignored. */
struct Response {
    std::optional<nlohmann::json> result;
    std::optional<ProtocolError> error;
    /** The response exactly as the owner sent it. */
    std::string raw;
};

/** Same-user named-pipe client; neither starts nor stops the owner. One request per connection. */
class MonitoringClient {
public:
    explicit MonitoringClient(std::wstring channel = DEFAULT_CHANNEL);
    /**
     * Send any method. Throws `ConnectionError` only when the owner cannot be reached or
     * answers unreadably, and `std::invalid_argument` before connecting when the encoded
     * request exceeds the 64 KiB request limit. Every owner refusal is returned in `error`.
     */
    [[nodiscard]] Response request(const std::string& method,
        const nlohmann::json& params = nlohmann::json::object()) const;
    [[nodiscard]] std::future<Response> requestAsync(std::string method,
        nlohmann::json params = nlohmann::json::object()) const;
    /** The typed `status` method; throws `RequestError` if the owner refuses it. */
    [[nodiscard]] MonitoringStatus read() const;
    [[nodiscard]] std::future<MonitoringStatus> readAsync() const;
private:
    std::wstring channel_;
};

/** The owner's answer to one method: a result, or a typed refusal. */
using MethodAnswer = std::variant<nlohmann::json, ProtocolError>;

/**
 * Answers methods beyond `status`, such as history queries. Returns nothing for a method it
 * does not know, which the owner refuses as `UnknownMethod`. Called on a pipe thread.
 */
using MethodHandler = std::function<std::optional<MethodAnswer>(
    const std::string& method, const nlohmann::json& params)>;

/** Own one user-scoped endpoint until destruction; readers do not own monitoring. */
class MonitoringOwner {
public:
    explicit MonitoringOwner(std::function<MonitoringStatus()> read,
        std::wstring channel = DEFAULT_CHANNEL, MethodHandler methods = {});
    ~MonitoringOwner();
    MonitoringOwner(const MonitoringOwner&) = delete;
    MonitoringOwner& operator=(const MonitoringOwner&) = delete;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sentinel::monitoring
