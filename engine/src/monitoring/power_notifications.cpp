#include "runtime_inputs.h"

#include <windows.h>
#include <powrprof.h>

#include <memory>
#include <system_error>

namespace sentinel::monitoring::detail {
namespace {

/** One registration; it lives on the heap so its address stays valid as the callback context. */
struct PowerRegistration {
    PowerHandler handler;
    DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS parameters{};
    HPOWERNOTIFY handle{};
};

ULONG CALLBACK onPowerNotification(PVOID context, ULONG type, PVOID) {
    const auto* registration = static_cast<const PowerRegistration*>(context);
    // Windows sends PBT_APMRESUMEAUTOMATIC on every resume; PBT_APMRESUMESUSPEND may follow it
    // when a user is present, so it is not a second resume.
    if (type == PBT_APMSUSPEND) {
        registration->handler(PowerEvent::Suspend);
    } else if (type == PBT_APMRESUMEAUTOMATIC) {
        registration->handler(PowerEvent::Resume);
    }
    return ERROR_SUCCESS;
}

}  // namespace

PowerSubscription subscribeToWindowsPower(PowerHandler handler) {
    auto registration = std::make_unique<PowerRegistration>();
    registration->handler = std::move(handler);
    registration->parameters.Callback = onPowerNotification;
    registration->parameters.Context = registration.get();
    const DWORD result = PowerRegisterSuspendResumeNotification(DEVICE_NOTIFY_CALLBACK,
        &registration->parameters, &registration->handle);
    if (result != ERROR_SUCCESS) {
        throw std::system_error(static_cast<int>(result), std::system_category(),
            "PowerRegisterSuspendResumeNotification");
    }
    return PowerSubscription(registration.release(), [](void* value) {
        auto* ended = static_cast<PowerRegistration*>(value);
        PowerUnregisterSuspendResumeNotification(ended->handle);
        delete ended;
    });
}

}  // namespace sentinel::monitoring::detail
