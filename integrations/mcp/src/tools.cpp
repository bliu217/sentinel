#include "tools.h"

#include "utc_time.h"

namespace sentinel::mcp::detail {
namespace {

using Json = nlohmann::json;

/** Read-only and closed-world: a client may run every tool in parallel without confirmation. */
[[nodiscard]] Json readOnlyAnnotations() { return {{"readOnlyHint", true}, {"openWorldHint", false}}; }

[[nodiscard]] Tool statusTool() {
    return {
        .definition = {
            {"name", "status"},
            {"title", "Sentinel status"},
            {"description",
                "Sentinel's current state on this Windows machine. Returns `nowUtc`, the current UTC time, to "
                "anchor relative ranges such as \"the last hour\"; monitoring health (`Operating`, "
                "`Recovering` or `Failed`) with each source's availability and recent failures; the latest "
                "saved tick, with system CPU and memory and the selected process groups; recent diagnostics; "
                "and anomaly episodes still in progress. Times are RFC 3339 UTC. A process group's CPU covers "
                "only its `measuredProcessCount` of `processCount` members. Call this first."},
            {"inputSchema", {{"type", "object"}, {"additionalProperties", false}}},
            {"annotations", readOnlyAnnotations()}},
        .ownerParams = [](const Json& arguments) {
            if (!arguments.empty()) throw InvalidArguments("status takes no arguments");
            return Json::object();
        },
        .addAdapterFields = [](Json& result, std::chrono::system_clock::time_point now) {
            result["nowUtc"] = formatUtc(now);
        }};
}

}  // namespace

const std::vector<Tool>& tools() {
    static const std::vector<Tool> all{statusTool()};
    return all;
}

}  // namespace sentinel::mcp::detail
