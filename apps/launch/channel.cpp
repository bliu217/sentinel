#include "channel.h"

#include "sentinel/monitoring/client.h"

namespace sentinel::launch {

std::wstring monitoringChannel() { return monitoring::DEFAULT_CHANNEL; }

}  // namespace sentinel::launch
