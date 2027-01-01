#pragma once

#include "sentinel/monitoring/monitor.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <future>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>

namespace sentinel::monitoring {

/** The protocol number of each request and response; bumped only by a breaking change. */
inline constexpr int PROTOCOL_VERSION = 2;

/** The channel of the user's own owner, which `sentinel start` runs and production clients reach. */
inline constexpr const wchar_t* DEFAULT_CHANNEL = L"default";

/** The owner's method that saves the database size limit, as `maxDatabaseSizeMiB`. */
inline constexpr const char* SET_MAX_DATABASE_SIZE_METHOD = "setMaxDatabaseSize";

/** Transport errors are distinct from a reachable owner's Failed health or typed error. */
class ConnectionError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/** No owner serves the channel, as opposed to one that could not be reached. `cmake --install` looks for this message. */
class NoOwnerError : public ConnectionError {
public:
    NoOwnerError() : ConnectionError("Sentinel monitoring owner is unreachable") {}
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

/** What became of the owner that `MonitoringClient::stopOwner` asked to stop. */
enum class StopOutcome {
    /** No owner was running, so there was nothing to stop. */
    NotRunning,
    /** The owner's process has exited, so its executable can be replaced. */
    Exited,
    /** The owner is stopping but its process had not exited within the time allowed. */
    StillRunning
};

/** Same-user named-pipe client; it never starts the owner. One request per connection. */
class MonitoringClient {
public:
    explicit MonitoringClient(std::wstring channel = DEFAULT_CHANNEL);
    /**
     * Send any method. Throws `ConnectionError` only when the owner cannot be reached or
     * answers unreadably, as `NoOwnerError` when none is running, and `std::invalid_argument` before connecting when the encoded
     * request exceeds the 64 KiB request limit. Every owner refusal is returned in `error`.
     */
    [[nodiscard]] Response request(const std::string& method,
        const nlohmann::json& params = nlohmann::json::object()) const;
    [[nodiscard]] std::future<Response> requestAsync(std::string method,
        nlohmann::json params = nlohmann::json::object()) const;
    /** The typed `status` method; throws `RequestError` if the owner refuses it. */
    [[nodiscard]] MonitoringStatus read() const;
    [[nodiscard]] std::future<MonitoringStatus> readAsync() const;
    /**
     * Ask the owner to stop cleanly and wait for its process to exit, and for that of any earlier
     * owner still closing, all within `timeout`; none is ended by force. Throws `ConnectionError` when an owner is running but cannot be asked, and
     * `RequestError` when it refuses, such as `UnknownMethod` from an owner older than this method.
     */
    [[nodiscard]] StopOutcome stopOwner(std::chrono::milliseconds timeout) const;
    /**
     * Whether the owner answering `status` is the process `processId`, rather than another owner
     * that already served the channel. False when none answers or it refuses.
     */
    [[nodiscard]] bool isOwnerAnswering(unsigned long processId) const;
private:
    std::wstring channel_;
};

/** An owner could not be created because this Windows user already has one on the channel. */
class OwnerAlreadyRunningError : public std::runtime_error {
public:
    OwnerAlreadyRunningError() : std::runtime_error("Sentinel monitoring owner is already running") {}
};

/** The owner's answer to one method: a result, or a typed refusal. */
using MethodAnswer = std::variant<nlohmann::json, ProtocolError>;

/**
 * Answers methods beyond `status`, such as history queries. Returns nothing for a method it
 * does not know, which the owner refuses as `UnknownMethod`. Called on a pipe thread.
 */
using MethodHandler = std::function<std::optional<MethodAnswer>(
    const std::string& method, const nlohmann::json& params)>;

/**
 * The right to be the one owner on `channel`, which ends with this or with the `MonitoringOwner` it is given to.
 * It lets an owner prepare, such as by reading what an earlier one may have changed until it ended, before any
 * client reaches it. The constructor throws `OwnerAlreadyRunningError` when the channel already has an owner.
 */
class OwnershipClaim {
public:
    explicit OwnershipClaim(const std::wstring& channel);
    ~OwnershipClaim();
    OwnershipClaim(OwnershipClaim&&) noexcept;
    OwnershipClaim& operator=(OwnershipClaim&&) noexcept;
private:
    friend class MonitoringOwner;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/**
 * Own one user-scoped endpoint until destruction; readers do not own monitoring. `requestStop` is
 * called on a pipe thread each time a client's `stop` has been answered, and must return without
 * waiting for the stop; without it, `stop` is refused as `UnknownMethod`. Given a channel instead of a claim
 * to one, the constructor claims it, and throws as `OwnershipClaim` does.
 */
class MonitoringOwner {
public:
    explicit MonitoringOwner(std::function<MonitoringStatus()> read,
        std::wstring channel = DEFAULT_CHANNEL, MethodHandler methods = {},
        std::function<void()> requestStop = {});
    MonitoringOwner(std::function<MonitoringStatus()> read, OwnershipClaim claim, MethodHandler methods = {},
        std::function<void()> requestStop = {});
    ~MonitoringOwner();
    MonitoringOwner(const MonitoringOwner&) = delete;
    MonitoringOwner& operator=(const MonitoringOwner&) = delete;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sentinel::monitoring
