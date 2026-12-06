// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string>

#include <catch2/catch_test_macros.hpp>

#include "common/string_util.h"

namespace {
const std::string ReplacementUTF8 = "\xEF\xBF\xBD";
const std::u16string ReplacementUTF16 = u"\uFFFD";
} // namespace

TEST_CASE("UTF-8 and UTF-16 text converts both ways", "[common][string_util]") {
    CHECK(Common::UTF16ToUTF8(u"amiibo \u00e9\u4e2d\U0001F600") ==
          "amiibo \xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80");
    CHECK(Common::UTF8ToUTF16("amiibo \xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80") ==
          u"amiibo \u00e9\u4e2d\U0001F600");
    CHECK(Common::UTF16ToUTF8(u"").empty());
    CHECK(Common::UTF8ToUTF16("").empty());
}

TEST_CASE("Text that is not UTF-8 converts to a replacement character instead of throwing",
          "[common][string_util]") {
    // 0xFF never appears in UTF-8: every library reports it as an error, and an error gives the
    // replacement for the whole text.
    std::u16string result;
    CHECK_NOTHROW(result = Common::UTF8ToUTF16("a\xFF"));
    CHECK(result == ReplacementUTF16);
}

TEST_CASE("Lone surrogates and text cut short do not throw", "[common][string_util]") {
    // How strict a library is with surrogates varies: a lone one is either an error (the
    // replacement) or converted as it is, the encoding of the surrogate's own value. Text cut
    // short at its end converts to the replacement (libc++) or to what comes before the cut
    // (libstdc++).
    std::string utf8;
    CHECK_NOTHROW(utf8 = Common::UTF16ToUTF8(std::u16string{char16_t{0xD800}, u'a'}));
    CHECK((utf8 == ReplacementUTF8 || utf8 == "\xED\xA0\x80" "a"));
    CHECK_NOTHROW(utf8 = Common::UTF16ToUTF8(std::u16string{u'a', char16_t{0xDC00}}));
    CHECK((utf8 == ReplacementUTF8 || utf8 == "a" "\xED\xB0\x80"));
    CHECK_NOTHROW(utf8 = Common::UTF16ToUTF8(std::u16string{u'a', char16_t{0xD800}}));
    CHECK((utf8 == ReplacementUTF8 || utf8 == "a" || utf8 == "a" "\xED\xA0\x80"));

    std::u16string utf16;
    CHECK_NOTHROW(utf16 = Common::UTF8ToUTF16("\xED\xA0\x80"));
    CHECK((utf16 == ReplacementUTF16 || utf16 == std::u16string{char16_t{0xD800}}));
    CHECK_NOTHROW(utf16 = Common::UTF8ToUTF16("a\xE4\xB8"));
    CHECK((utf16 == ReplacementUTF16 || utf16 == u"a"));
}
