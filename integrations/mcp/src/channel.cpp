#include "channel.h"

#include "sentinel/monitoring/client.h"

namespace sentinel::mcp {

std::wstring monitoringChannel() { return monitoring::DEFAULT_CHANNEL; }

}  // namespace sentinel::mcp
