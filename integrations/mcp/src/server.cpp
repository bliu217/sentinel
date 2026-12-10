#include "sentinel/mcp/server.h"

#include "tool_results.h"
#include "tools.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <future>
#include <mutex>
#include <set>
#include <vector>

namespace sentinel::mcp {
namespace {

using Json = nlohmann::json;

/** The MCP revision the adapter prefers, and the older one it also speaks when a client asks. */
constexpr const char* PREFERRED_VERSION = "2025-11-25";
constexpr const char* OLDER_VERSION = "2025-06-18";

/** The adapter version in `serverInfo`: the CMake project version. */
constexpr const char* SERVER_VERSION = SENTINEL_VERSION;

constexpr const char* INSTRUCTIONS =
    "Sentinel records this Windows machine's CPU, memory, process groups, anomalies and monitoring "
    "gaps, one tick per second. Call `status` first: its `nowUtc` anchors relative times such as "
    "\"the last hour\", and its health says whether monitoring is running. Before reading missing "
    "ticks as an idle machine, check `gaps`: a gap is time Sentinel saved nothing, not time the "
    "machine was idle. A Suspension gap is the machine asleep or hibernating; it is never lag.";

/** JSON-RPC error codes. */
constexpr int PARSE_ERROR = -32700;
constexpr int INVALID_REQUEST = -32600;
constexpr int METHOD_NOT_FOUND = -32601;
constexpr int INVALID_PARAMS = -32602;

[[nodiscard]] Json initializeResult(const Json& params) {
    const auto requested = params.find("protocolVersion");
    const bool wantsOlder = requested != params.end() && *requested == OLDER_VERSION;
    return {{"protocolVersion", wantsOlder ? OLDER_VERSION : PREFERRED_VERSION},
        {"capabilities", {{"tools", Json::object()}}},
        {"serverInfo", {{"name", "sentinel"}, {"title", "Sentinel"}, {"version", SERVER_VERSION}}},
        {"instructions", INSTRUCTIONS}};
}

[[nodiscard]] Json toolList() {
    Json definitions = Json::array();
    for (const detail::Tool& tool : detail::tools()) definitions.push_back(tool.definition);
    return {{"tools", std::move(definitions)}};
}

}  // namespace

struct Server::Impl {
    monitoring::MonitoringClient client;
    UtcClock clock;
    LineWriter write;
    /** One writer: lines never interleave. */
    std::mutex writing;
    /** Guards the calls below. */
    std::mutex calling;
    /** Calls in flight and finished calls not yet forgotten; destruction waits for them. */
    std::vector<std::future<void>> calls;
    /** The request ids, as JSON text, of calls in flight, and of those among them cancelled. */
    std::set<std::string> inFlight;
    std::set<std::string> cancelled;

    Impl(monitoring::MonitoringClient owner, UtcClock utcClock, LineWriter writer)
        : client(std::move(owner)), clock(std::move(utcClock)), write(std::move(writer)) {}
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    ~Impl() {
        // Wait for every call before the members they use are destroyed.
        std::vector<std::future<void>> remaining;
        {
            const std::lock_guard lock(calling);
            remaining.swap(calls);
        }
        remaining.clear();
    }

    void send(const Json& message) {
        const std::string line = message.dump(-1, ' ', false, Json::error_handler_t::replace);
        const std::lock_guard lock(writing);
        write(line);
    }
    void reply(const Json& id, Json result) {
        send({{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}});
    }
    void fail(const Json& id, int code, std::string message) {
        send({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", std::move(message)}}}});
    }

    void receive(std::string_view line) {
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.find_first_not_of(" \t") == std::string_view::npos) return;
        const Json message = Json::parse(line, nullptr, false);
        if (message.is_discarded()) return fail(nullptr, PARSE_ERROR, "Parse error");
        if (!message.is_object()) return fail(nullptr, INVALID_REQUEST, "Invalid request");
        const auto method = message.find("method");
        // A response from the client: the adapter sends no requests, so there is nothing to match.
        if (method == message.end()) return;
        const auto id = message.find("id");
        const bool hasValidId = id != message.end() && (id->is_string() || id->is_number_integer());
        if (!method->is_string() || (id != message.end() && !hasValidId)) {
            return fail(hasValidId ? *id : Json(nullptr), INVALID_REQUEST, "Invalid request");
        }
        const auto params = message.find("params");
        const Json noParams = Json::object();
        const Json& values = params != message.end() && params->is_object() ? *params : noParams;
        const std::string& name = method->get_ref<const std::string&>();
        if (id == message.end()) {
            // Unknown notifications are ignored.
            if (name == "notifications/cancelled") cancel(values);
            return;
        }
        // Ids are unique among requests in flight; a reused one would make a reply or a cancel ambiguous.
        std::string idKey = id->dump();
        if (isInFlight(idKey)) {
            return fail(*id, INVALID_REQUEST, "Request id " + idKey + " is already used by a call in flight");
        }
        if (name == "initialize") return reply(*id, initializeResult(values));
        if (name == "ping") return reply(*id, Json::object());
        if (name == "tools/list") return reply(*id, toolList());
        if (name == "tools/call") return callTool(*id, std::move(idKey), values);
        fail(*id, METHOD_NOT_FOUND, "Method not found: " + name);
    }

    /** Whether a call with this id, as JSON text, has not yet finished. */
    [[nodiscard]] bool isInFlight(const std::string& idKey) {
        const std::lock_guard lock(calling);
        return inFlight.contains(idKey);
    }

    /** Check the call's syntax now; run it as its own owner request and reply when it answers. */
    void callTool(const Json& id, std::string idKey, const Json& params) {
        const auto name = params.find("name");
        if (name == params.end() || !name->is_string()) {
            return fail(id, INVALID_PARAMS, "tools/call needs a tool name");
        }
        const std::string& toolName = name->get_ref<const std::string&>();
        const auto& all = detail::tools();
        const auto tool = std::find_if(all.begin(), all.end(),
            [&](const detail::Tool& item) { return item.name() == toolName; });
        if (tool == all.end()) return fail(id, INVALID_PARAMS, "Unknown tool: " + toolName);
        const auto arguments = params.find("arguments");
        const bool hasArguments = arguments != params.end() && !arguments->is_null();
        if (hasArguments && !arguments->is_object()) {
            return fail(id, INVALID_PARAMS, "Tool arguments must be a JSON object");
        }
        Json ownerParams;
        try {
            ownerParams = tool->ownerParams(hasArguments ? *arguments : Json::object());
        } catch (const detail::InvalidArguments& error) {
            return fail(id, INVALID_PARAMS, error.what());
        }
        const std::lock_guard lock(calling);
        // Forget calls that have finished, so a long session does not accumulate them.
        std::erase_if(calls, [](const std::future<void>& call) {
            return call.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        });
        inFlight.insert(idKey);
        calls.push_back(std::async(std::launch::async,
                [this, id, idKey = std::move(idKey), &call = *tool, request = std::move(ownerParams)] {
            Json result = detail::runTool(client, call, request, clock);
            {
                const std::lock_guard finished(calling);
                inFlight.erase(idKey);
                if (cancelled.erase(idKey) > 0) return;
            }
            reply(id, std::move(result));
        }));
    }

    /** Drop the reply of a call still in flight; a finished or unknown call is ignored. */
    void cancel(const Json& params) {
        const auto requestId = params.find("requestId");
        if (requestId == params.end()) return;
        std::string idKey = requestId->dump();
        const std::lock_guard lock(calling);
        if (inFlight.contains(idKey)) cancelled.insert(std::move(idKey));
    }
};

Server::Server(monitoring::MonitoringClient client, UtcClock clock, LineWriter write)
    : impl_(std::make_unique<Impl>(std::move(client), std::move(clock), std::move(write))) {}

Server::~Server() = default;

void Server::receive(std::string_view line) { impl_->receive(line); }

}  // namespace sentinel::mcp
