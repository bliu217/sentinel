#include "sentinel/text_encoding.h"

#include <stdexcept>
#include <string>

#include <gtest/gtest.h>

using sentinel::text::fromAnsiCodePage;
using sentinel::text::fromUtf8;
using sentinel::text::toUtf8;

TEST(TextEncoding, RoundTripsNonAsciiText) {
    const std::wstring wide{L'C', L'a', L'f', static_cast<wchar_t>(0x00E9), L' ', static_cast<wchar_t>(0x6F22),
        static_cast<wchar_t>(0x5B57), L' ', static_cast<wchar_t>(0xD83D), static_cast<wchar_t>(0xDE00)};
    const std::string utf8 = toUtf8(wide);
    EXPECT_EQ(utf8, "Caf\xC3\xA9 \xE6\xBC\xA2\xE5\xAD\x97 \xF0\x9F\x98\x80");
    EXPECT_EQ(fromUtf8(utf8), wide);
}

TEST(TextEncoding, EmptyTextConvertsToEmptyText) {
    EXPECT_TRUE(toUtf8(L"").empty());
    EXPECT_TRUE(fromUtf8("").empty());
    EXPECT_TRUE(fromAnsiCodePage("").empty());
}

TEST(TextEncoding, RejectsInvalidInput) {
    const std::wstring unpairedSurrogate(1, static_cast<wchar_t>(0xD800));
    EXPECT_THROW((void)toUtf8(unpairedSurrogate), std::runtime_error);
    EXPECT_THROW((void)fromUtf8("\xC3\x28"), std::runtime_error);
    EXPECT_THROW((void)fromUtf8("\xFF"), std::runtime_error);
}

TEST(TextEncoding, ConvertsAsciiArgumentsFromTheActiveCodePage) {
    EXPECT_EQ(fromAnsiCodePage("Cursor.exe"), L"Cursor.exe");
}
