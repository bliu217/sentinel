#pragma once

#include <windows.h>

#include <optional>
#include <string>

/** The environment variable `name`, which a test sets for the processes it starts, or nothing when it is unset. */
[[nodiscard]] inline std::optional<std::wstring> readTestEnvironment(const wchar_t* name) {
    // The first call reports the size the value needs, including its terminator.
    const DWORD required = GetEnvironmentVariableW(name, nullptr, 0);
    if (required == 0) return std::nullopt;
    std::wstring value(required, L'\0');
    value.resize(GetEnvironmentVariableW(name, value.data(), required));
    return value;
}
