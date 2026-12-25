#include "channel.h"

#include "sentinel/monitoring/client.h"

namespace sentinel::cli {

std::wstring monitoringChannel() { return monitoring::DEFAULT_CHANNEL; }

}  // namespace sentinel::cli
