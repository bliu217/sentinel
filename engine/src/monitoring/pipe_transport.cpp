#include "sentinel/monitoring/client.h"

#include "closing_notice.h"
#include "protocol.h"

#include <windows.h>
#include <psapi.h>
#include <sddl.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <thread>

namespace sentinel::monitoring {
namespace {

constexpr DWORD IO_TIMEOUT_MS = 2000;
constexpr auto ANSWER_TIMEOUT_MS = static_cast<DWORD>(detail::ANSWER_WAIT.count());
constexpr DWORD SERVER_COUNT = 4;
// The longest `stop` waits for processes Windows is ending, which are gone within milliseconds.
constexpr DWORD ENDING_WAIT_MS = 1000;

/** The moment by which an operation of several steps gives up; by default it never does. */
class Deadline {
public:
    Deadline() = default;
    explicit Deadline(std::chrono::milliseconds timeout)
        : tick_(GetTickCount64() + static_cast<ULONGLONG>(timeout.count())) {}
    /** How long one step may wait: `limit`, or the time left when that is less. */
    [[nodiscard]] DWORD within(DWORD limit) const {
        if (!tick_) return limit;
        const ULONGLONG now = GetTickCount64();
        return now < *tick_ ? static_cast<DWORD>(std::min<ULONGLONG>(limit, *tick_ - now)) : 0;
    }
private:
    std::optional<ULONGLONG> tick_;
};

class Handle {
public:
    explicit Handle(HANDLE value = nullptr) noexcept : value_(value) {}
    ~Handle() { if (isValid()) CloseHandle(value_); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) {
            if (isValid()) CloseHandle(value_);
            value_ = std::exchange(other.value_, nullptr);
        }
        return *this;
    }
    [[nodiscard]] HANDLE get() const noexcept { return value_; }
    [[nodiscard]] bool isValid() const noexcept { return value_ && value_ != INVALID_HANDLE_VALUE; }
private:
    HANDLE value_;
};

struct LocalDeleter {
    void operator()(void* value) const noexcept { if (value) LocalFree(value); }
};
using LocalMemory = std::unique_ptr<void, LocalDeleter>;

[[nodiscard]] std::wstring getUserSid(HANDLE process = GetCurrentProcess()) {
    HANDLE rawToken{};
    if (!OpenProcessToken(process, TOKEN_QUERY, &rawToken)) {
        throw ConnectionError("Cannot read current Windows user token");
    }
    const Handle token(rawToken);
    DWORD size{};
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
    std::vector<std::byte> buffer(size);
    if (!GetTokenInformation(token.get(), TokenUser, buffer.data(), size, &size)) {
        throw ConnectionError("Cannot read current Windows user SID");
    }
    LPWSTR text{};
    if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &text)) {
        throw ConnectionError("Cannot format current Windows user SID");
    }
    const LocalMemory memory(text);
    return text;
}

[[nodiscard]] std::wstring getEndpoint(const std::wstring& channel) {
    if (channel.empty() || channel.size() > 80 || channel.find_first_not_of(
            L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::wstring::npos) {
        throw std::invalid_argument("Invalid monitoring channel");
    }
    return L"Sentinel-" + getUserSid() + L"-" + channel;
}

[[nodiscard]] Handle createEvent() {
    Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event.isValid()) throw ConnectionError("Cannot create pipe I/O event");
    return event;
}

[[nodiscard]] bool finishIo(HANDLE pipe, OVERLAPPED& operation, HANDLE stop, DWORD& transferred, DWORD timeout) {
    const HANDLE events[]{operation.hEvent, stop};
    const DWORD result = WaitForMultipleObjects(stop ? 2 : 1, events, FALSE, timeout);
    if (result == WAIT_OBJECT_0 && GetOverlappedResult(pipe, &operation, &transferred, FALSE)) return true;
    CancelIoEx(pipe, &operation);
    // The OVERLAPPED and buffer must remain alive until cancellation completes.
    GetOverlappedResult(pipe, &operation, &transferred, TRUE);
    return false;
}

[[nodiscard]] bool transfer(HANDLE pipe, void* data, DWORD size, bool isWrite, HANDLE stop = nullptr,
    DWORD timeout = IO_TIMEOUT_MS, const Deadline& deadline = {}) {
    const Handle event = createEvent();
    DWORD position = 0;
    while (position < size) {
        ResetEvent(event.get());
        OVERLAPPED operation{};
        operation.hEvent = event.get();
        DWORD transferred{};
        std::byte* buffer = static_cast<std::byte*>(data) + position;
        const BOOL completed = isWrite ? WriteFile(pipe, buffer, size - position, &transferred, &operation) :
            ReadFile(pipe, buffer, size - position, &transferred, &operation);
        if (!completed && (GetLastError() != ERROR_IO_PENDING ||
                !finishIo(pipe, operation, stop, transferred, deadline.within(timeout)))) return false;
        if (transferred == 0) return false;
        position += transferred;
    }
    return true;
}

/** Write one length-prefixed message. */
[[nodiscard]] bool writeMessage(HANDLE pipe, std::string message, HANDLE stop = nullptr,
    const Deadline& deadline = {}) {
    std::uint32_t size = static_cast<std::uint32_t>(message.size());
    return transfer(pipe, &size, sizeof(size), true, stop, IO_TIMEOUT_MS, deadline) &&
        transfer(pipe, message.data(), size, true, stop, IO_TIMEOUT_MS, deadline);
}

/** Read a length prefix; zero when absent or interrupted. */
[[nodiscard]] std::uint32_t readSize(HANDLE pipe, HANDLE stop = nullptr, DWORD timeout = IO_TIMEOUT_MS,
    const Deadline& deadline = {}) {
    std::uint32_t size{};
    return transfer(pipe, &size, sizeof(size), false, stop, timeout, deadline) ? size : 0;
}

/** Read a message body of `size` bytes; empty when interrupted. */
[[nodiscard]] std::string readBody(HANDLE pipe, std::uint32_t size, HANDLE stop = nullptr,
    const Deadline& deadline = {}) {
    std::string message(size, '\0');
    if (!transfer(pipe, message.data(), size, false, stop, IO_TIMEOUT_MS, deadline)) return {};
    return message;
}

/**
 * Read one answer of at most `limit` bytes, waiting up to ANSWER_TIMEOUT_MS for it to begin and
 * giving up at `deadline`; empty when absent, oversized, or interrupted.
 */
[[nodiscard]] std::string readAnswer(HANDLE pipe, std::size_t limit, const Deadline& deadline) {
    const std::uint32_t size = readSize(pipe, nullptr, ANSWER_TIMEOUT_MS, deadline);
    return size == 0 || size > limit ? std::string{} : readBody(pipe, size, nullptr, deadline);
}

[[nodiscard]] bool acceptClient(HANDLE pipe, HANDLE stop) {
    const Handle event = createEvent();
    OVERLAPPED operation{};
    operation.hEvent = event.get();
    if (ConnectNamedPipe(pipe, &operation)) return true;
    const DWORD error = GetLastError();
    if (error == ERROR_PIPE_CONNECTED) return true;
    if (error != ERROR_IO_PENDING) return false;
    const HANDLE events[]{event.get(), stop};
    const DWORD result = WaitForMultipleObjects(2, events, FALSE, INFINITE);
    DWORD transferred{};
    if (result == WAIT_OBJECT_0 && GetOverlappedResult(pipe, &operation, &transferred, FALSE)) return true;
    CancelIoEx(pipe, &operation);
    GetOverlappedResult(pipe, &operation, &transferred, TRUE);
    return false;
}

/** The owner closed the connection before it was used, as one that is stopping or has gone does. */
class DroppedConnectionError : public ConnectionError {
public:
    DroppedConnectionError() : ConnectionError("Sentinel monitoring owner closed the connection") {}
};

[[nodiscard]] bool belongsToCurrentUser(HANDLE process) {
    try { return getUserSid(process) == getUserSid(); }
    catch (const ConnectionError&) { return false; }
}

/** A client's connection to the owner, whose process it has checked runs as this Windows user. */
struct Connection {
    Handle pipe;
    Handle process;
};

/** Connect to the owner of `channel` by `deadline` and open its process with `processAccess`. */
[[nodiscard]] Connection connect(const std::wstring& channel, DWORD processAccess, const Deadline& deadline) {
    const std::wstring name = L"\\\\.\\pipe\\" + getEndpoint(channel);
    Handle pipe;
    do {
        pipe = Handle(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
        if (pipe.isValid()) break;
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) throw NoOwnerError();
        if (error != ERROR_PIPE_BUSY) throw ConnectionError("Cannot connect to the Sentinel monitoring owner");
        WaitNamedPipeW(name.c_str(), 50);
    } while (deadline.within(1) > 0);
    if (!pipe.isValid()) throw ConnectionError("Sentinel monitoring owner connection timed out");
    ULONG processId{};
    const bool hasProcessId = GetNamedPipeServerProcessId(pipe.get(), &processId);
    Handle process(hasProcessId ? OpenProcess(processAccess, FALSE, processId) : nullptr);
    const bool isSameUser = process.isValid() && belongsToCurrentUser(process.get());
    // While the owner still holds its end, the process opened above is the owner's. Once it does not,
    // the checks say nothing about whose owner it was.
    if (!PeekNamedPipe(pipe.get(), nullptr, 0, nullptr, nullptr, nullptr)) throw DroppedConnectionError();
    if (!isSameUser) throw ConnectionError("Monitoring endpoint does not belong to the current Windows user");
    return {std::move(pipe), std::move(process)};
}

/** Send one encoded request and read its answer, giving up at `deadline`. */
[[nodiscard]] Response exchange(HANDLE pipe, const std::string& request, const Deadline& deadline = {}) {
    if (!writeMessage(pipe, request, nullptr, deadline)) {
        throw ConnectionError("Monitoring request timed out or disconnected");
    }
    std::string response = readAnswer(pipe, detail::MAX_RESPONSE_BYTES, deadline);
    if (response.empty()) throw ConnectionError("Invalid or interrupted monitoring response");
    std::byte acknowledgement{};
    static_cast<void>(transfer(pipe, &acknowledgement, 1, true, nullptr, IO_TIMEOUT_MS, deadline));
    try { return detail::decodeResponse(std::move(response)); }
    catch (const std::exception& error) { throw ConnectionError(std::string("Invalid monitoring response: ") + error.what()); }
}

/** Security attributes that grant access to this Windows user alone. */
class SameUserSecurity {
public:
    SameUserSecurity() {
        const std::wstring policy = L"D:P(A;;GA;;;" + getUserSid() + L")";
        PSECURITY_DESCRIPTOR rawDescriptor{};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(policy.c_str(), SDDL_REVISION_1,
                &rawDescriptor, nullptr)) throw ConnectionError("Cannot construct same-user pipe policy");
        descriptor_ = LocalMemory(rawDescriptor);
        attributes_ = {sizeof(SECURITY_ATTRIBUTES), rawDescriptor, FALSE};
    }
    [[nodiscard]] SECURITY_ATTRIBUTES* get() noexcept { return &attributes_; }
private:
    LocalMemory descriptor_;
    SECURITY_ATTRIBUTES attributes_{};
};

/** The name of one process's closing notice; naming the process keeps a new owner's apart from an old one's. */
[[nodiscard]] std::wstring getClosingNoticeName(const std::wstring& endpoint, DWORD processId) {
    return L"Global\\" + endpoint + L"-closing-" + std::to_wstring(processId);
}

[[nodiscard]] std::vector<DWORD> listProcessIds() {
    std::vector<DWORD> ids(1024);
    while (true) {
        DWORD bytes{};
        const DWORD capacity = static_cast<DWORD>(ids.size() * sizeof(DWORD));
        if (!K32EnumProcesses(ids.data(), capacity, &bytes)) throw ConnectionError("Cannot list processes");
        if (bytes < capacity) {
            ids.resize(bytes / sizeof(DWORD));
            return ids;
        }
        ids.resize(ids.size() * 2);
    }
}

/** Processes that may still be a channel's owner although its endpoint is gone. */
struct ClosingProcesses {
    /** Owners of the channel that have published their closing notice. */
    std::vector<Handle> owners;
    /**
     * Processes Windows is already ending. It removes a process's notice and pipe a few milliseconds
     * before the process counts as exited, so one of these may be an owner; nothing says which.
     */
    std::vector<Handle> ending;
};

[[nodiscard]] ClosingProcesses findClosingProcesses(const std::wstring& channel) {
    const std::wstring endpoint = getEndpoint(channel);
    ClosingProcesses found;
    for (const DWORD id : listProcessIds()) {
        // Opened before its notice is looked up, so its id cannot pass to another process in between.
        Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, id));
        const bool isRefused = !process.isValid() && GetLastError() == ERROR_ACCESS_DENIED;
        const bool hasNotice = Handle(OpenEventW(SYNCHRONIZE, FALSE,
            getClosingNoticeName(endpoint, id).c_str())).isValid();
        if (!process.isValid()) {
            // Otherwise it has exited, whether or not another `stop` still has its notice open.
            if (hasNotice && isRefused) throw ConnectionError("Cannot wait for the monitoring owner that is closing");
            continue;
        }
        DWORD exitCode{};
        if (hasNotice) found.owners.push_back(std::move(process));
        else if (GetExitCodeProcess(process.get(), &exitCode) && exitCode != STILL_ACTIVE) {
            found.ending.push_back(std::move(process));
        }
    }
    return found;
}

[[nodiscard]] bool waitForExit(const Handle& process, DWORD timeout) {
    return WaitForSingleObject(process.get(), timeout) == WAIT_OBJECT_0;
}

/** Connect to the owner that is to stop, looking again when it drops the connection; empty when there is none. */
[[nodiscard]] std::optional<Connection> connectToStop(const std::wstring& channel, const Deadline& deadline) {
    while (true) {
        try {
            // The process is opened before it is asked to stop, so the wait is on it even if its id is reused.
            return connect(channel, PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, deadline);
        } catch (const NoOwnerError&) {
            return std::nullopt;
        } catch (const DroppedConnectionError&) {
            if (deadline.within(1) == 0) throw;
            Sleep(10);
        }
    }
}

}  // namespace

struct OwnershipClaim::Impl {
    std::wstring endpoint;
    Handle ownership;

    explicit Impl(const std::wstring& channel) : endpoint(getEndpoint(channel)) {
        SameUserSecurity security;
        ownership = Handle(CreateMutexW(security.get(), FALSE, (L"Global\\" + endpoint).c_str()));
        const DWORD ownershipError = GetLastError();
        if (!ownership.isValid()) throw ConnectionError("Cannot acquire monitoring ownership");
        if (ownershipError == ERROR_ALREADY_EXISTS) throw OwnerAlreadyRunningError();
    }
};

OwnershipClaim::OwnershipClaim(const std::wstring& channel) : impl_(std::make_unique<Impl>(channel)) {}
OwnershipClaim::~OwnershipClaim() = default;
OwnershipClaim::OwnershipClaim(OwnershipClaim&&) noexcept = default;
OwnershipClaim& OwnershipClaim::operator=(OwnershipClaim&&) noexcept = default;

struct MonitoringOwner::Impl {
    std::function<MonitoringStatus()> read;
    MethodHandler methods;
    std::function<void()> requestStop;
    OwnershipClaim claim;
    Handle stop{createEvent()};
    std::array<Handle, SERVER_COUNT> pipes;
    std::vector<std::jthread> servers;

    Impl(std::function<MonitoringStatus()> reader, OwnershipClaim owned, MethodHandler handler,
        std::function<void()> stopRequester)
        : read(std::move(reader)), methods(std::move(handler)), requestStop(std::move(stopRequester)),
          claim(std::move(owned)) {
        const std::wstring& endpoint = claim.impl_->endpoint;
        SameUserSecurity security;
        for (DWORD index = 0; index < SERVER_COUNT; ++index) {
            pipes[index] = Handle(CreateNamedPipeW((L"\\\\.\\pipe\\" + endpoint).c_str(),
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (index == 0 ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                SERVER_COUNT, 64 * 1024, 0, IO_TIMEOUT_MS, security.get()));
            if (!pipes[index].isValid()) throw ConnectionError("Cannot create same-user monitoring pipe");
        }
        try {
            for (const Handle& pipe : pipes) servers.emplace_back([this, handle = pipe.get()] { serve(handle); });
        } catch (...) {
            SetEvent(stop.get());
            servers.clear();
            throw;
        }
    }

    ~Impl() { SetEvent(stop.get()); servers.clear(); }

    void serve(HANDLE pipe) {
        while (WaitForSingleObject(stop.get(), 0) == WAIT_TIMEOUT) {
            detail::Answer answer;
            try {
                if (!acceptClient(pipe, stop.get())) {
                    DisconnectNamedPipe(pipe);
                    continue;
                }
                const std::uint32_t size = readSize(pipe, stop.get());
                if (size > detail::MAX_REQUEST_BYTES) {
                    // Refused from its length prefix alone; the oversized body is never read.
                    answer.response = detail::refuseOversizedRequest();
                } else if (size > 0) {
                    const std::string request = readBody(pipe, size, stop.get());
                    if (!request.empty()) {
                        answer = detail::answerRequest(request, read, static_cast<bool>(requestStop), methods);
                    }
                }
                if (!answer.response.empty() && writeMessage(pipe, answer.response, stop.get())) {
                    // Wait until the client has read everything; disconnecting discards unread data.
                    std::byte acknowledgement{};
                    static_cast<void>(transfer(pipe, &acknowledgement, 1, false, stop.get()));
                }
            } catch (const std::exception&) {
                // A disconnected/broken reader must not stop collection or other readers.
            }
            DisconnectNamedPipe(pipe);
            // Only now, with the answer delivered or its client gone, may the owner begin to stop.
            if (answer.isStopAccepted) requestStop();
        }
    }
};

MonitoringOwner::MonitoringOwner(std::function<MonitoringStatus()> read, std::wstring channel,
    MethodHandler methods, std::function<void()> requestStop)
    : MonitoringOwner(std::move(read), OwnershipClaim(channel), std::move(methods), std::move(requestStop)) {}
MonitoringOwner::MonitoringOwner(std::function<MonitoringStatus()> read, OwnershipClaim claim,
    MethodHandler methods, std::function<void()> requestStop)
    : impl_(std::make_unique<Impl>(std::move(read), std::move(claim), std::move(methods), std::move(requestStop))) {}
MonitoringOwner::~MonitoringOwner() = default;

detail::ClosingNotice::ClosingNotice(std::wstring channel) : channel_(std::move(channel)) {}

detail::ClosingNotice::~ClosingNotice() {
    try {
        SameUserSecurity security;
        // Never closed: the notice lasts until Windows ends this process. Without one, which takes a
        // system out of resources, the stop itself is still clean and nothing more can be done.
        static_cast<void>(CreateEventW(security.get(), TRUE, FALSE,
            getClosingNoticeName(getEndpoint(channel_), GetCurrentProcessId()).c_str()));
    } catch (const std::exception&) {}
}

MonitoringClient::MonitoringClient(std::wstring channel) : channel_(std::move(channel)) {}

RequestError::RequestError(ProtocolError error)
    : std::runtime_error(error.message), error_(std::move(error)) {}

Response MonitoringClient::request(const std::string& method, const nlohmann::json& params) const {
    const std::string request = detail::encodeRequest(method, params);
    if (request.size() > detail::MAX_REQUEST_BYTES) throw std::invalid_argument("Request parameters are too large");
    return exchange(connect(channel_, PROCESS_QUERY_LIMITED_INFORMATION,
        Deadline(std::chrono::milliseconds(IO_TIMEOUT_MS))).pipe.get(), request);
}

bool MonitoringClient::isOwnerAnswering(unsigned long processId) const {
    try {
        const Connection owner = connect(channel_, PROCESS_QUERY_LIMITED_INFORMATION,
            Deadline(std::chrono::milliseconds(IO_TIMEOUT_MS)));
        return GetProcessId(owner.process.get()) == processId &&
            exchange(owner.pipe.get(), detail::encodeRequest("status", nlohmann::json::object())).result.has_value();
    } catch (const ConnectionError&) {
        return false;
    }
}

StopOutcome MonitoringClient::stopOwner(std::chrono::milliseconds timeout) const {
    const Deadline deadline(timeout);
    std::optional<Connection> owner = connectToStop(channel_, deadline);
    if (owner) {
        try {
            Response response = exchange(owner->pipe.get(), detail::encodeRequest("stop", nlohmann::json::object()), deadline);
            if (response.error) throw RequestError(std::move(*response.error));
        } catch (const ConnectionError&) {
            // An owner that is already stopping, for Ctrl+C or another client, drops new requests.
            if (!waitForExit(owner->process, deadline.within(INFINITE))) throw;
        }
    }
    // An owner gives up its endpoint before its process exits, and a new one may have taken its place.
    ClosingProcesses closing = findClosingProcesses(channel_);
    if (owner) closing.owners.push_back(std::move(owner->process));
    for (const Handle& process : closing.owners) {
        if (!waitForExit(process, deadline.within(INFINITE))) return StopOutcome::StillRunning;
    }
    // Most likely none of these was the owner, so one that Windows cannot end is no failure to stop it.
    const Deadline endingDeadline(std::chrono::milliseconds(deadline.within(ENDING_WAIT_MS)));
    for (const Handle& process : closing.ending) static_cast<void>(waitForExit(process, endingDeadline.within(INFINITE)));
    return closing.owners.empty() ? StopOutcome::NotRunning : StopOutcome::Exited;
}

std::future<Response> MonitoringClient::requestAsync(std::string method, nlohmann::json params) const {
    return std::async(std::launch::async, [client = *this, method = std::move(method), params = std::move(params)] {
        return client.request(method, params);
    });
}

MonitoringStatus MonitoringClient::read() const {
    Response response = request("status");
    if (response.error) throw RequestError(std::move(*response.error));
    try { return detail::decodeStatus(*response.result); }
    catch (const std::exception& error) { throw ConnectionError(std::string("Invalid monitoring status: ") + error.what()); }
}

std::future<MonitoringStatus> MonitoringClient::readAsync() const {
    return std::async(std::launch::async, [client = *this] { return client.read(); });
}

}  // namespace sentinel::monitoring
