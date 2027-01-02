// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "dynarmic/interface/A32/a32.h"
#include "dynarmic/tests/A32/testenv.h"

using namespace Dynarmic;

namespace {

struct LongBlockEnv final : ArmTestEnv {
    A32::Jit* jit{};
    u32 memory_reads{};

    u64 MemoryRead(u32, std::size_t) override {
        ++memory_reads;
        return 7;
    }

    void CallSVC(u32) override {
        jit->HaltExecution();
    }
};

}  // namespace

TEST_CASE("arm: a long block can branch to its page-table fallbacks", "[arm][A32][long_block]") {
    constexpr u32 loads = 70'000;
    LongBlockEnv env;
    for (u32 i = 0; i < loads; ++i) {
        env.code_mem.push_back(0xe5921000);  // ldr r1, [r2]
        env.code_mem.push_back(0xe0833001);  // add r3, r3, r1
    }
    env.code_mem.push_back(0xef000000);  // svc #0

    const auto page_table =
        std::make_unique<std::array<std::uint8_t*, A32::UserConfig::NUM_PAGE_TABLE_ENTRIES>>();
    A32::UserConfig config{};
    config.callbacks = &env;
    config.page_table = page_table.get();
    config.check_halt_on_memory_access = true;
    config.enable_cycle_counting = false;
    A32::Jit jit{config};
    env.jit = &jit;
    jit.SetCpsr(0x000001d0);  // User-mode
    jit.Regs()[2] = 0x1000'0000;
    jit.Run();
    REQUIRE(env.memory_reads == loads);
    REQUIRE(jit.Regs()[3] == loads * 7);
}
