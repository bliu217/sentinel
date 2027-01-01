#pragma once

#include <exception>
#include <string>
#include <string_view>

namespace sentinel::text {

/** Convert UTF-16 to UTF-8. Throws std::runtime_error for invalid UTF-16 such as unpaired surrogates. */
[[nodiscard]] std::string toUtf8(std::wstring_view value);

/** Convert UTF-8 to UTF-16. Throws std::runtime_error for invalid UTF-8. */
[[nodiscard]] std::wstring fromUtf8(std::string_view value);

/** Convert narrow text in the active ANSI code page, such as `main` arguments, to UTF-16. */
[[nodiscard]] std::wstring fromAnsiCodePage(std::string_view value);

/** An exception's message as UTF-8: one with a path or Windows's own text is in the ANSI code page. */
[[nodiscard]] std::string messageOf(const std::exception& error);

}  // namespace sentinel::text
