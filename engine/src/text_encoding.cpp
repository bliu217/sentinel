#include "sentinel/text_encoding.h"

#include <windows.h>

#include <climits>
#include <stdexcept>

namespace sentinel::text {
namespace {

/**
 * Run a Win32 conversion twice: once to measure, once to fill.
 * `convert(output, capacity)` returns the converted length, or 0 on failure.
 */
template<class Output, class Input, class Convert>
[[nodiscard]] Output convertText(Input value, Convert convert, const char* error) {
    if (value.empty()) return {};
    if (value.size() > static_cast<std::size_t>(INT_MAX)) throw std::runtime_error("Text is too long to convert");
    const int length = convert(nullptr, 0);
    if (length == 0) throw std::runtime_error(error);
    Output result(static_cast<std::size_t>(length), typename Output::value_type{});
    if (convert(result.data(), length) == 0) throw std::runtime_error(error);
    return result;
}

[[nodiscard]] std::wstring convertToWide(UINT codePage, DWORD flags, std::string_view value, const char* error) {
    return convertText<std::wstring>(value, [&](wchar_t* output, int capacity) {
        return MultiByteToWideChar(codePage, flags, value.data(), static_cast<int>(value.size()), output, capacity);
    }, error);
}

}  // namespace

std::string toUtf8(std::wstring_view value) {
    return convertText<std::string>(value, [&](char* output, int capacity) {
        return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()),
            output, capacity, nullptr, nullptr);
    }, "Invalid UTF-16 text");
}

std::wstring fromUtf8(std::string_view value) {
    return convertToWide(CP_UTF8, MB_ERR_INVALID_CHARS, value, "Invalid UTF-8 text");
}

std::wstring fromAnsiCodePage(std::string_view value) {
    return convertToWide(CP_ACP, 0, value, "Invalid text in the active code page");
}

std::string messageOf(const std::exception& error) { return toUtf8(fromAnsiCodePage(error.what())); }

}  // namespace sentinel::text
