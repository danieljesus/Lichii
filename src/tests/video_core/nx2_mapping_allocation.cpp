// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdlib>
#include <new>

#include <catch2/catch_test_macros.hpp>

#include "common/assert.h"
#include "common/scope_exit.h"
#include "core/hle/service/nvdrv/devices/nx2_stub_device.h"

namespace {

thread_local bool refuse_large_allocations{};

} // namespace

void* operator new(size_t size) {
    if (!refuse_large_allocations || size < 8192) {
        if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
            return ptr;
        }
    }
    throw std::bad_alloc{};
}

LICHII_NO_INLINE void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

LICHII_NO_INLINE void operator delete(void* ptr, size_t) noexcept {
    std::free(ptr);
}

TEST_CASE("NX2 can remove mappings without allocating another mapping table", "[nx2_mapping]") {
    Service::Nvidia::Devices::Nx2GpuMemoryRegistry registry;
    constexpr u64 Page = 0x1000;
    for (u32 i = 1; i <= 256; ++i) {
        registry.MapAt(i, 0, i * 2 * Page, i * 4 * Page, 2 * Page);
    }
    unsigned calls{};
    registry.AddListener(&calls, {}, [&](u64, u64) { ++calls; });
    const auto unmap = [&] {
        SCOPE_EXIT { refuse_large_allocations = false; };
        refuse_large_allocations = true;
        registry.Unmap(3 * Page, 4 * Page);
    };
    REQUIRE_NOTHROW(unmap());
    CHECK(calls == 1);
    CHECK(registry.GpuAddressOf(1, 0) == 2 * Page);
    CHECK_FALSE(registry.GpuAddressOf(1, Page));
    CHECK_FALSE(registry.GpuAddressOf(2, 0));
    CHECK_FALSE(registry.GpuAddressOf(3, 0));
    CHECK(registry.GpuAddressOf(3, Page) == 7 * Page);
    CHECK(registry.GpuAddressOf(256, 0) == 512 * Page);
}
