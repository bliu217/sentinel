#include "sentinel/text_encoding.h"

#include <windows.h>

#include <climits>
#include <stdexcept>

namespace sentinel::text {
namespace {

[[nodiscard]] int checkedLength(std::size_t size) {
    if (size > static_cast<std::size_t>(INT_MAX)) throw std::runtime_error("Text is too long to convert");
    return static_cast<int>(size);
}

[[nodiscard]] std::wstring toWide(UINT codePage, DWORD flags, std::string_view value, const char* error) {
    if (value.empty()) return {};
    const int inputLength = checkedLength(value.size());
    const int length = MultiByteToWideChar(codePage, flags, value.data(), inputLength, nullptr, 0);
    if (length == 0) throw std::runtime_error(error);
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    if (MultiByteToWideChar(codePage, flags, value.data(), inputLength, result.data(), length) == 0) {
        throw std::runtime_error(error);
    }
    return result;
}

}  // namespace

std::string toUtf8(std::wstring_view value) {
    if (value.empty()) return {};
    constexpr const char* INVALID_UTF16 = "Invalid UTF-16 text";
    const int inputLength = checkedLength(value.size());
    const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), inputLength,
        nullptr, 0, nullptr, nullptr);
    if (length == 0) throw std::runtime_error(INVALID_UTF16);
    std::string result(static_cast<std::size_t>(length), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), inputLength,
            result.data(), length, nullptr, nullptr) == 0) {
        throw std::runtime_error(INVALID_UTF16);
    }
    return result;
}

std::wstring fromUtf8(std::string_view value) {
    return toWide(CP_UTF8, MB_ERR_INVALID_CHARS, value, "Invalid UTF-8 text");
}

std::wstring fromAnsiCodePage(std::string_view value) {
    return toWide(CP_ACP, 0, value, "Invalid text in the active code page");
}

}  // namespace sentinel::text
