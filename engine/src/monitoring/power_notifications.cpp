#include "runtime_inputs.h"

#include <windows.h>
#include <powrprof.h>

#include <cstdint>
#include <map>
#include <mutex>
#include <system_error>

namespace sentinel::monitoring::detail {

/**
 * One registration. Windows calls back with its key, never its address, so a callback that
 * Windows has already started cannot reach a registration that has ended.
 */
struct PowerRegistration {
    std::uintptr_t key{};
    HPOWERNOTIFY handle{};
};

namespace {

/** The handler of a registration, guarded so ending it waits for a call already running. */
struct PowerListener {
    std::mutex mutex;
    PowerHandler handler;
};

/** Live listeners by registration key. Its lifetime is the process's, so callbacks can always reach it. */
struct PowerListeners {
    std::mutex mutex;
    std::uintptr_t nextKey{1};
    std::map<std::uintptr_t, std::shared_ptr<PowerListener>> byKey;
};

PowerListeners& listeners() {
    static PowerListeners* const value = new PowerListeners;  // Never destroyed: callbacks may outlive statics.
    return *value;
}

std::shared_ptr<PowerListener> findListener(std::uintptr_t key) {
    PowerListeners& all = listeners();
    const std::lock_guard lock(all.mutex);
    const auto found = all.byKey.find(key);
    return found == all.byKey.end() ? nullptr : found->second;
}

ULONG CALLBACK onPowerNotification(PVOID context, ULONG type, PVOID) {
    // Windows sends PBT_APMRESUMEAUTOMATIC on every resume; PBT_APMRESUMESUSPEND may follow it
    // when a user is present, so it is not a second resume.
    if (type != PBT_APMSUSPEND && type != PBT_APMRESUMEAUTOMATIC) return ERROR_SUCCESS;
    const std::shared_ptr<PowerListener> listener = findListener(reinterpret_cast<std::uintptr_t>(context));
    if (!listener) return ERROR_SUCCESS;
    const std::lock_guard lock(listener->mutex);
    if (listener->handler) listener->handler(type == PBT_APMSUSPEND ? PowerEvent::Suspend : PowerEvent::Resume);
    return ERROR_SUCCESS;
}

}  // namespace

void EndPowerRegistration::operator()(PowerRegistration* registration) const noexcept {
    if (registration->handle) PowerUnregisterSuspendResumeNotification(registration->handle);
    std::shared_ptr<PowerListener> listener;
    {
        PowerListeners& all = listeners();
        const std::lock_guard lock(all.mutex);
        const auto found = all.byKey.find(registration->key);
        if (found != all.byKey.end()) {
            listener = std::move(found->second);
            all.byKey.erase(found);
        }
    }
    if (listener) {
        // Waits for a handler call already running; any later callback finds no listener.
        const std::lock_guard lock(listener->mutex);
        listener->handler = nullptr;
    }
    delete registration;
}

PowerSubscription subscribeToWindowsPower(PowerHandler handler) {
    auto listener = std::make_shared<PowerListener>();
    listener->handler = std::move(handler);
    PowerSubscription registration(new PowerRegistration);
    {
        PowerListeners& all = listeners();
        const std::lock_guard lock(all.mutex);
        registration->key = all.nextKey++;
        all.byKey.emplace(registration->key, std::move(listener));
    }
    DEVICE_NOTIFY_SUBSCRIBE_PARAMETERS parameters{};
    parameters.Callback = onPowerNotification;
    parameters.Context = reinterpret_cast<PVOID>(registration->key);
    const DWORD result = PowerRegisterSuspendResumeNotification(DEVICE_NOTIFY_CALLBACK, &parameters,
        &registration->handle);
    if (result != ERROR_SUCCESS) {
        throw std::system_error(static_cast<int>(result), std::system_category(),
            "PowerRegisterSuspendResumeNotification");
    }
    return registration;
}

std::chrono::steady_clock::time_point awakeTimeNow() noexcept {
    ULONGLONG hundredNanoseconds = 0;
    QueryUnbiasedInterruptTime(&hundredNanoseconds);
    return std::chrono::steady_clock::time_point{std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<ULONGLONG, std::ratio<1, 10'000'000>>{hundredNanoseconds})};
}

}  // namespace sentinel::monitoring::detail
