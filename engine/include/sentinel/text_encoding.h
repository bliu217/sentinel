#pragma once

#include <string>
#include <string_view>

namespace sentinel::text {

/** Convert UTF-16 to UTF-8. Throws std::runtime_error for invalid UTF-16 such as unpaired surrogates. */
[[nodiscard]] std::string toUtf8(std::wstring_view value);

/** Convert UTF-8 to UTF-16. Throws std::runtime_error for invalid UTF-8. */
[[nodiscard]] std::wstring fromUtf8(std::string_view value);

/** Convert narrow text in the active ANSI code page, such as `main` arguments, to UTF-16. */
[[nodiscard]] std::wstring fromAnsiCodePage(std::string_view value);

}  // namespace sentinel::text
