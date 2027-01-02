// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <bit>
#include <limits>

#include <catch2/catch_test_macros.hpp>

#include "common/page_table.h"

TEST_CASE("Page table block ids do not wrap", "[common]") {
    using Entry = Common::PageTable::PageEntryData;

    REQUIRE(Entry::BlockIdForMapping(0) == 0);
    REQUIRE(Entry::BlockIdForMapping(65534) == 65534);
    REQUIRE(Entry::BlockIdForMapping(65535) == Entry::INVALID_BLOCK_ID);
    REQUIRE(Entry::BlockIdForMapping(65536) == Entry::INVALID_BLOCK_ID);
    REQUIRE(Entry::BlockIdForMapping((std::numeric_limits<u64>::max)()) ==
            Entry::INVALID_BLOCK_ID);
}

// The ARM64 emitter and the x64 emitter for A32 guests sign extend an entry this way.
TEST_CASE("Page table sign bit is the top bit of a packed pointer", "[common]") {
    using PageTable = Common::PageTable;
    PageTable::PageEntryData entry;
    const u64 pointer = 0xFFFF'FF80'1234'5000ULL;
    entry.Store(false, Common::PageType::Memory, 7, static_cast<uintptr_t>(pointer));

    const u64 raw = std::bit_cast<u64>(entry.Raw());
    const u64 shift = 63 - PageTable::SIGN_BIT;
    const u64 sign_extended =
        static_cast<u64>(static_cast<s64>((raw & PageTable::ATTRIBUTE_MASK) << shift) >> shift);

    REQUIRE(entry.Pointer() == pointer);
    REQUIRE(sign_extended == pointer);
}
