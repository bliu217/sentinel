#include "sentinel/monitoring/client.h"

#include "protocol.h"

#include <windows.h>
#include <sddl.h>

#include <array>
#include <cstddef>
#include <thread>

namespace sentinel::monitoring {
namespace {

constexpr DWORD IO_TIMEOUT_MS = 2000;
constexpr auto ANSWER_TIMEOUT_MS = static_cast<DWORD>(detail::ANSWER_WAIT.count());
constexpr DWORD SERVER_COUNT = 4;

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
    DWORD timeout = IO_TIMEOUT_MS) {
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
        if (!completed && (GetLastError() != ERROR_IO_PENDING || !finishIo(pipe, operation, stop, transferred, timeout))) return false;
        if (transferred == 0) return false;
        position += transferred;
    }
    return true;
}

/** Write one length-prefixed message. */
[[nodiscard]] bool writeMessage(HANDLE pipe, std::string message, HANDLE stop = nullptr) {
    std::uint32_t size = static_cast<std::uint32_t>(message.size());
    return transfer(pipe, &size, sizeof(size), true, stop) && transfer(pipe, message.data(), size, true, stop);
}

/** Read a length prefix; zero when absent or interrupted. */
[[nodiscard]] std::uint32_t readSize(HANDLE pipe, HANDLE stop = nullptr, DWORD timeout = IO_TIMEOUT_MS) {
    std::uint32_t size{};
    return transfer(pipe, &size, sizeof(size), false, stop, timeout) ? size : 0;
}

/** Read a message body of `size` bytes; empty when interrupted. */
[[nodiscard]] std::string readBody(HANDLE pipe, std::uint32_t size, HANDLE stop = nullptr) {
    std::string message(size, '\0');
    if (!transfer(pipe, message.data(), size, false, stop)) return {};
    return message;
}

/**
 * Read one answer of at most `limit` bytes, waiting up to ANSWER_TIMEOUT_MS for it to begin;
 * empty when absent, oversized, or interrupted.
 */
[[nodiscard]] std::string readAnswer(HANDLE pipe, std::size_t limit) {
    const std::uint32_t size = readSize(pipe, nullptr, ANSWER_TIMEOUT_MS);
    return size == 0 || size > limit ? std::string{} : readBody(pipe, size);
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

/** No owner serves the channel, as opposed to one that could not be reached. */
class NoOwnerError : public ConnectionError {
public:
    NoOwnerError() : ConnectionError("Sentinel monitoring owner is unreachable") {}
};

/** A client's connection to the owner, whose process it has checked runs as this Windows user. */
struct Connection {
    Handle pipe;
    Handle process;
};

/** Connect to the owner of `channel` and open its process with `processAccess`. */
[[nodiscard]] Connection connect(const std::wstring& channel, DWORD processAccess) {
    const std::wstring name = L"\\\\.\\pipe\\" + getEndpoint(channel);
    const ULONGLONG deadline = GetTickCount64() + IO_TIMEOUT_MS;
    Handle pipe;
    ULONG processId{};
    do {
        pipe = Handle(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
            FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
        if (pipe.isValid()) {
            if (GetNamedPipeServerProcessId(pipe.get(), &processId)) break;
            // The owner closed this connection already, as one that is stopping does; look for it again.
            pipe = Handle();
            Sleep(10);
            continue;
        }
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND) throw NoOwnerError();
        if (error != ERROR_PIPE_BUSY) throw ConnectionError("Sentinel monitoring owner is unreachable");
        WaitNamedPipeW(name.c_str(), 50);
    } while (GetTickCount64() < deadline);
    if (!pipe.isValid()) throw ConnectionError("Sentinel monitoring owner connection timed out");
    Handle process(OpenProcess(processAccess, FALSE, processId));
    if (!process.isValid() || getUserSid(process.get()) != getUserSid()) {
        throw ConnectionError("Monitoring endpoint does not belong to the current Windows user");
    }
    return {std::move(pipe), std::move(process)};
}

/** Send one encoded request and read its answer. */
[[nodiscard]] Response exchange(HANDLE pipe, const std::string& request) {
    if (!writeMessage(pipe, request)) throw ConnectionError("Monitoring request timed out or disconnected");
    std::string response = readAnswer(pipe, detail::MAX_RESPONSE_BYTES);
    if (response.empty()) throw ConnectionError("Invalid or interrupted monitoring response");
    std::byte acknowledgement{};
    static_cast<void>(transfer(pipe, &acknowledgement, 1, true));
    try { return detail::decodeResponse(std::move(response)); }
    catch (const std::exception& error) { throw ConnectionError(std::string("Invalid monitoring response: ") + error.what()); }
}

}  // namespace

struct MonitoringOwner::Impl {
    std::function<MonitoringStatus()> read;
    MethodHandler methods;
    std::function<void()> requestStop;
    Handle ownership;
    Handle stop{createEvent()};
    std::array<Handle, SERVER_COUNT> pipes;
    std::vector<std::jthread> servers;

    Impl(std::function<MonitoringStatus()> reader, const std::wstring& channel, MethodHandler handler,
        std::function<void()> stopRequester)
        : read(std::move(reader)), methods(std::move(handler)), requestStop(std::move(stopRequester)) {
        const std::wstring endpoint = getEndpoint(channel);
        const std::wstring policy = L"D:P(A;;GA;;;" + getUserSid() + L")";
        PSECURITY_DESCRIPTOR rawDescriptor{};
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(policy.c_str(), SDDL_REVISION_1,
                &rawDescriptor, nullptr)) throw ConnectionError("Cannot construct same-user pipe policy");
        const LocalMemory descriptor(rawDescriptor);
        SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), rawDescriptor, FALSE};
        ownership = Handle(CreateMutexW(&security, FALSE, (L"Global\\" + endpoint).c_str()));
        const DWORD ownershipError = GetLastError();
        if (!ownership.isValid()) throw ConnectionError("Cannot acquire monitoring ownership");
        if (ownershipError == ERROR_ALREADY_EXISTS) throw std::runtime_error("Sentinel monitoring owner is already running");
        for (DWORD index = 0; index < SERVER_COUNT; ++index) {
            pipes[index] = Handle(CreateNamedPipeW((L"\\\\.\\pipe\\" + endpoint).c_str(),
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (index == 0 ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                SERVER_COUNT, 64 * 1024, 0, IO_TIMEOUT_MS, &security));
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
    : impl_(std::make_unique<Impl>(std::move(read), channel, std::move(methods), std::move(requestStop))) {}
MonitoringOwner::~MonitoringOwner() = default;

MonitoringClient::MonitoringClient(std::wstring channel) : channel_(std::move(channel)) {}

RequestError::RequestError(ProtocolError error)
    : std::runtime_error(error.message), error_(std::move(error)) {}

Response MonitoringClient::request(const std::string& method, const nlohmann::json& params) const {
    const std::string request = detail::encodeRequest(method, params);
    if (request.size() > detail::MAX_REQUEST_BYTES) throw std::invalid_argument("Request parameters are too large");
    return exchange(connect(channel_, PROCESS_QUERY_LIMITED_INFORMATION).pipe.get(), request);
}

StopOutcome MonitoringClient::stopOwner(std::chrono::milliseconds timeout) const try {
    const ULONGLONG deadline = GetTickCount64() + static_cast<ULONGLONG>(timeout.count());
    // The process is opened before it is asked to stop, so the wait is on it even if its id is reused.
    const Connection owner = connect(channel_, PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE);
    const auto hasExited = [&] {
        const ULONGLONG now = GetTickCount64();
        const DWORD remaining = now < deadline ? static_cast<DWORD>(deadline - now) : 0;
        return WaitForSingleObject(owner.process.get(), remaining) == WAIT_OBJECT_0;
    };
    try {
        Response response = exchange(owner.pipe.get(), detail::encodeRequest("stop", nlohmann::json::object()));
        if (response.error) throw RequestError(std::move(*response.error));
    } catch (const ConnectionError&) {
        // An owner that is already stopping, for Ctrl+C or another client, drops new requests.
        if (hasExited()) return StopOutcome::Exited;
        throw;
    }
    return hasExited() ? StopOutcome::Exited : StopOutcome::StillRunning;
} catch (const NoOwnerError&) {
    return StopOutcome::NotRunning;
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
