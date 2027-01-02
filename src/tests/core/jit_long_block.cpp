// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "jit_codegen_test_env.h"

// NBA 2K26 has straight runs of tens of thousands of instructions, and the JIT compiles each as one
// block. A base register in such a block can have more uses than 16 bits count.
TEST_CASE("JIT: a value can have more than 65535 uses in a block", "[jit][long_block]") {
    constexpr u32 Loads = 66'000;
    constexpr u64 Base = 0x40;
    std::array<u64, 64> memory{};
    memory[Base / 8] = 5;
    memory[Base / 8 + 1] = 3;

    for (const bool options : {false, true}) {
        for (const bool fastmem : {false, true}) {
            CAPTURE(options, fastmem);
            JitTest::BlockEnv env;
            env.MemoryWrite(Base, 5, 8);
            env.MemoryWrite(Base + 8, 3, 8);
            for (u32 i = 0; i < Loads; ++i) {
                env.code.push_back(i % 2 == 0 ? 0xF9400002    // ldr x2, [x0]
                                              : 0xF9400402);  // ldr x2, [x0, #8]
                env.code.push_back(0x8B020021); // add x1, x1, x2
            }
            env.code.push_back(JitTest::Svc0);

            Dynarmic::A64::UserConfig config{};
            config.callbacks = &env;
            config.enable_cycle_counting = false;
            if (fastmem) {
                config.fastmem_pointer = reinterpret_cast<std::uintptr_t>(memory.data());
                config.fastmem_address_space_bits = 64;
            }
            if (options) {
                JitTest::EnableCodegenOptions(config);
            }
            Dynarmic::A64::Jit jit{config};
            env.jit = &jit;
            jit.SetRegister(0, Base);
            jit.Run();
            CHECK(jit.GetRegister(0) == Base);
            CHECK(jit.GetRegister(1) == u64{5 + 3} * (Loads / 2));
            CHECK(jit.GetPC() == env.code.size() * 4);
        }
    }
}
