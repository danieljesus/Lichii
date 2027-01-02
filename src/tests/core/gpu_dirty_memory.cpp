// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <functional>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/gpu_dirty_memory_manager.h"

TEST_CASE("GPUDirtyMemoryManager reports collected writes until they are gathered",
          "[core][gpu_dirty_memory]") {
    Core::GPUDirtyMemoryManager manager;
    manager.Collect(0x10040, 0x10);
    manager.Collect(0x20000, 0x40);

    REQUIRE(manager.Overlaps(0x10040, 1));
    REQUIRE(manager.Overlaps(0x10000, 0x1000));
    REQUIRE(manager.Overlaps(0x20000, 4));
    REQUIRE_FALSE(manager.Overlaps(0x10000, 0x40));
    REQUIRE_FALSE(manager.Overlaps(0x10080, 0x40));
    REQUIRE_FALSE(manager.Overlaps(0x30000, 0x1000));

    std::vector<std::pair<PAddr, size_t>> gathered;
    std::function<void(PAddr, size_t)> callback = [&](PAddr address, size_t size) {
        gathered.emplace_back(address, size);
    };
    manager.Gather(callback);

    REQUIRE(gathered.size() == 2);
    REQUIRE_FALSE(manager.Overlaps(0x10000, 0x1000));
    REQUIRE_FALSE(manager.Overlaps(0x20000, 4));
}

TEST_CASE("GPUDirtyMemoryManager handles multi-slot alternating and cross-page writes",
          "[core][gpu_dirty_memory]") {
    Core::GPUDirtyMemoryManager manager;
    REQUIRE_FALSE(manager.MayHavePending());

    // Alternating writes across 12 distinct 2 KiB pages (exceeds the 8 inline slots so eviction
    // into back_buffer is exercised alongside in-slot merges).
    for (u64 i = 0; i < 12; ++i) {
        manager.Collect(0x100000 + i * 0x800 + 0x40, 8);
    }
    // Cross-2KiB-page and cross-64B-line write.
    manager.Collect(0x2007F0, 0x30);

    REQUIRE(manager.MayHavePending());
    for (u64 i = 0; i < 12; ++i) {
        REQUIRE(manager.Overlaps(0x100000 + i * 0x800 + 0x40, 8));
    }
    REQUIRE(manager.Overlaps(0x2007F0, 0x10));
    REQUIRE(manager.Overlaps(0x200800, 0x20));

    size_t pending_count = 0;
    manager.ForEachPending([&](PAddr, size_t) { ++pending_count; });
    REQUIRE(pending_count >= 14);

    std::vector<std::pair<PAddr, size_t>> gathered;
    manager.Gather([&](PAddr addr, size_t size) { gathered.emplace_back(addr, size); });
    REQUIRE(gathered.size() >= 14);
    REQUIRE_FALSE(manager.MayHavePending());
    REQUIRE_FALSE(manager.Overlaps(0x100000, 12 * 0x800));
    REQUIRE_FALSE(manager.Overlaps(0x2007F0, 0x30));
}
