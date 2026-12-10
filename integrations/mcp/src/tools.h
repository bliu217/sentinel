#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace sentinel::mcp::detail {

/** Tool arguments the adapter refuses as malformed: a JSON-RPC error, never a tool result. */
class InvalidArguments : public std::invalid_argument {
public:
    using std::invalid_argument::invalid_argument;
};

/** One MCP tool: a thin translation of the owner method of the same name. */
struct Tool {
    /** The `tools/list` entry: name, title, description, input schema and annotations. */
    nlohmann::json definition;
    /** The owner's params for these arguments; throws `InvalidArguments` when they are malformed. */
    std::function<nlohmann::json(const nlohmann::json& arguments)> ownerParams;
    /**
     * Adds the adapter's own fields to the owner's result, or converts the owner times the generic
     * `…UtcMs` conversion cannot recognize, after that conversion.
     */
    std::function<void(nlohmann::json& result, std::chrono::system_clock::time_point now)> addAdapterFields;
    /** How to ask this tool for a smaller result; empty for the general advice. */
    std::string narrowingAdvice;

    /** The tool's name, which is also the owner method it calls. */
    [[nodiscard]] std::string name() const { return definition.at("name"); }
};

/** Every tool the adapter offers, in `tools/list` order. */
[[nodiscard]] const std::vector<Tool>& tools();

}  // namespace sentinel::mcp::detail
