#pragma once

#include <string>

namespace sentinel::monitoring::detail {

/**
 * Tells `MonitoringClient::stopOwner` that this process is still closing after its owner has given
 * up the endpoint, by which time a new owner may already serve the channel. Declare it after the
 * `MonitoringOwner`, so the notice is published just before the endpoint goes. It is one same-user
 * named event per process, which Windows removes when the process exits.
 */
class ClosingNotice {
public:
    explicit ClosingNotice(std::wstring channel);
    ~ClosingNotice();
    ClosingNotice(const ClosingNotice&) = delete;
    ClosingNotice& operator=(const ClosingNotice&) = delete;
private:
    std::wstring channel_;
};

}  // namespace sentinel::monitoring::detail
