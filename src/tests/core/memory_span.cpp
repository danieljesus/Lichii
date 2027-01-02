// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include "common/page_table.h"
#include "common/scope_exit.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"

TEST_CASE("Memory spans need every page backed by one linear host range", "[core]") {
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    Kernel::KProcess process{system.Kernel()};
    SCOPE_EXIT { system.Kernel().UnregisterKernelObject(&process); };
    auto& table = process.GetPageTable().GetImpl();
    table.Resize(20, 12);
    u8* const backing = system.DeviceMemory().buffer.BackingBasePointer();
    const auto map = [&](u64 page, u16 block, u8* host) {
        table.entries.GetAndFault(page).Store(false, Common::PageType::Memory, block,
                                              reinterpret_cast<uintptr_t>(host) - (page << 12));
    };
    auto& memory = process.GetMemory();
    memory.SetCurrentPageTable(process);

    // Pages 4-5 are one mapping and page 6 another: a span ending on the boundary is one range.
    map(4, 1, backing + 0x10000);
    map(5, 1, backing + 0x11000);
    map(6, 2, backing + 0x40000);
    REQUIRE(memory.GetSpan(0x4000, 0x2000) == backing + 0x10000);
    REQUIRE(memory.GetSpan(0x4800, 0x1800) == backing + 0x10800);
    REQUIRE(memory.GetSpan(0x4000, 0x2001) == nullptr);

    // Pages 8 and 10 keep the block id of one mapping while page 9 was remapped elsewhere.
    map(8, 3, backing + 0x20000);
    map(9, 4, backing + 0x50000);
    map(10, 3, backing + 0x22000);
    REQUIRE(memory.GetSpan(0x8000, 0x2001) == nullptr);
    REQUIRE(memory.GetSpan(0x8000, 0x1000) == backing + 0x20000);

    // Ids are no proof either way: one linear range under different ids is still a span.
    map(12, Common::PageTable::PageEntryData::INVALID_BLOCK_ID, backing + 0x30000);
    map(13, 5, backing + 0x31000);
    REQUIRE(memory.GetSpan(0xC000, 0x2000) == backing + 0x30000);

    // The address-space end is exclusive, even when the requested range is empty.
    const u64 end = u64{1} << table.GetAddressSpaceBits();
    REQUIRE(memory.GetSpan(end, 0) == nullptr);
    REQUIRE(memory.GetSpan(end, 1) == nullptr);
    // A zero-length lookup inside a mapped page retains the old behavior.
    REQUIRE(memory.GetSpan(0xC000, 0) == backing + 0x30000);
}

TEST_CASE("Memory reads the last pages of the address space", "[core]") {
    ScopedSystemTestContext context;
    Core::System system;
    system.Initialize();
    Kernel::KProcess process{system.Kernel()};
    SCOPE_EXIT {
        system.Kernel().UnregisterKernelObject(&process);
    };
    auto& table = process.GetPageTable().GetImpl();
    // The table fills whole host pages, so that what is after its last entry isn't its own.
    table.Resize(27, 12);
    u8* const backing = system.DeviceMemory().buffer.BackingBasePointer();
    for (u64 page = 0x7ffe; page < 0x8000; ++page) {
        table.entries.GetAndFault(page).Store(false, Common::PageType::Memory, 1,
                                              reinterpret_cast<uintptr_t>(backing) -
                                                  (0x7ffeULL << 12));
    }
    std::fill_n(backing, 0x1000, u8{1});
    std::fill_n(backing + 0x1000, 0x1000, u8{2});
    auto& memory = process.GetMemory();
    memory.SetCurrentPageTable(process);

    // Both pages, up to the end
    std::vector<u8> both(0x2000);
    CHECK(memory.ReadBlock(0x7ffe000, both.data(), both.size()));
    CHECK(both.front() == 1);
    CHECK(both.back() == 2);
    // Two bytes on two pages
    std::array<u8, 2> across{};
    CHECK(memory.ReadBlock(0x7ffefff, across.data(), across.size()));
    CHECK(across == std::array<u8, 2>{1, 2});
    // Nothing is past the end
    CHECK_FALSE(memory.ReadBlock(0x7fff000, both.data(), both.size()));
}
