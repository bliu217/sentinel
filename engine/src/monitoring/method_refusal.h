#pragma once

#include "sentinel/monitoring/client.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <set>
#include <string>
#include <utility>

/** How the owner's methods refuse a request from anywhere within them. */

namespace sentinel::monitoring {

/** A refusal is returned, never thrown past `answer`. */
struct Refusal {
    ProtocolError error;
};

[[noreturn]] inline void throwRefusal(ProtocolError error) { throw Refusal{std::move(error)}; }

[[noreturn]] inline void refuseParams(const std::string& message) {
    throwRefusal({ErrorKind::InvalidParams, {}, message, std::nullopt});
}

/** Accept only the named parameters, so a misspelt one is refused rather than ignored. */
inline void requireKnownParams(const nlohmann::json& params, const std::set<std::string>& known) {
    for (const auto& [name, value] : params.items()) {
        if (!known.contains(name)) refuseParams("Unknown parameter: " + name);
    }
}

}  // namespace sentinel::monitoring
