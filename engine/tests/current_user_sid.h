#pragma once

#include <windows.h>
#include <sddl.h>

#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

/** The SID of the user running the tests, which is part of every owner endpoint's name. */
[[nodiscard]] inline std::wstring currentUserSid() {
    struct HandleCloser {
        void operator()(HANDLE handle) const noexcept { CloseHandle(handle); }
    };
    struct LocalFreer {
        void operator()(wchar_t* memory) const noexcept { LocalFree(memory); }
    };
    HANDLE opened{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &opened)) throw std::runtime_error("No token");
    const std::unique_ptr<void, HandleCloser> token(opened);
    DWORD size{};
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
    std::vector<std::byte> user(size);
    LPWSTR converted{};
    if (!GetTokenInformation(token.get(), TokenUser, user.data(), size, &size) ||
            !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid, &converted)) {
        throw std::runtime_error("No user SID");
    }
    const std::unique_ptr<wchar_t, LocalFreer> text(converted);
    return text.get();
}
