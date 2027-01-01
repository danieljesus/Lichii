// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#ifdef ARCHITECTURE_x86_64
#include "video_core/macro_turing_jit.h"

namespace {
std::array<u32, 3> Instruction(u32 immediate, bool end, bool fifo = false, u32 operation = 0) {
    std::array<u32, 3> bits{};
    const auto field = [&](u32 offset, u32 count, u32 value) {
        for (u32 bit = 0; bit < count; ++bit) {
            bits[(offset + bit) / 32] |= ((value >> bit) & 1) << ((offset + bit) % 32);
        }
    };
    field(0, 1, end);
    field(10, 5, operation);
    for (u32 lane = 0; lane < 2; ++lane) {
        field(15 + lane * 36, 5, 24);
        field(20 + lane * 36, 5, 24);
        field(25 + lane * 36, 5, 24);
    }
    field(30, 16, immediate);
    if (fifo) {
        field(82, 3, 5);
        field(85, 4, 3);
    }
    return {bits[2], bits[1], bits[0]};
}
} // namespace

TEST_CASE("Owned native macro FIFOs preserve loads across DMA appends and repeated calls",
          "[video_core][native_macro]") {
    std::vector<u32> code;
    for (const auto instruction : {Instruction(0x158, false, true), Instruction(0x200, true, true),
                                   Instruction(0x201, false, true)}) {
        code.insert(code.end(), instruction.begin(), instruction.end());
    }
    Tegra::TuringMacroJit jit;
    jit.Prepare(code, 1);
    std::array<u32, 0xc00> ram{};
    std::vector<u32> parameters;
    std::vector<u32> reference;
    for (u32 invocation = 0; invocation < 1000; ++invocation) {
        const u32 count = 2 + invocation % 127;
        parameters.push_back(count);
        reference.assign(parameters.begin(), parameters.end());
        const auto run = [&](std::vector<u32>& input) {
            std::vector<std::pair<u32, u32>> writes;
            const auto result = jit.Execute(
                0, input, ram, [](u32) { return 0U; },
                [&](u32 method, u32 value) {
                    writes.emplace_back(method, value);
                    if (method == 0x158) {
                        for (u32 word = 0; word < value; ++word) {
                            input.push_back(invocation * 256 + word);
                        }
                    }
                    return true;
                });
            CHECK(result.success);
            CHECK(result.consumed == 3);
            return writes;
        };
        const auto expected = run(reference);
        const auto actual = run(parameters);
        REQUIRE(actual.size() == 3);
        CHECK(actual == expected);
        CHECK(parameters == reference);
        CHECK(actual[1] == std::pair<u32, u32>{0x200, invocation * 256});
        CHECK(actual[2] == std::pair<u32, u32>{0x201, invocation * 256 + 1});
        parameters.clear();
    }
}

TEST_CASE("Native macro emit effects refresh the FIFO only after a reported change",
          "[video_core][native_macro]") {
    using Emit = Tegra::TuringMacroJit::EmitResult;
    std::vector<u32> code;
    for (const auto instruction : {
             Instruction(0x200, false, true), Instruction(0x157, false, true),
             Instruction(0x158, false, true), Instruction(0x201, false, true),
             Instruction(0xe00, true, true), Instruction(0x202, false, true)}) {
        code.insert(code.end(), instruction.begin(), instruction.end());
    }
    Tegra::TuringMacroJit jit;
    jit.Prepare(code, 1);
    std::array<u32, 0xc00> ram{};
    std::vector<u32> parameters{5, 6, 7};
    const auto capacity_before = parameters.capacity();
    std::vector<std::pair<u32, u32>> writes;
    const auto result = jit.Execute(
        0, parameters, ram, [](u32) { return 0U; },
        [&](u32 method, u32 value) {
            writes.emplace_back(method, value);
            if (method == 0x158) {
                parameters.reserve(parameters.capacity() + 1);
                parameters.insert(parameters.end(), {8, 9, 10});
                return Emit::FifoChanged;
            }
            if (method == 0xe00) {
                return Emit::Rejected;
            }
            return Emit::Accepted;
        });
    CHECK(parameters.capacity() > capacity_before);
    CHECK_FALSE(result.success);
    CHECK(result.consumed == 5);
    CHECK(result.error == "unsupported emitted method");
    CHECK(writes == std::vector<std::pair<u32, u32>>{{0x200, 5}, {0x157, 6}, {0x158, 7},
                                                     {0x201, 8}, {0xe00, 9}});
}

TEST_CASE("Native macro diagnostic distinguishes the entry from the failing PC",
          "[video_core][native_macro]") {
    std::vector<u32> code;
    for (const auto instruction : {Instruction(6, false, false, 24), Instruction(0, false, true),
                                   Instruction(0, false)}) {
        code.insert(code.end(), instruction.begin(), instruction.end());
    }
    Tegra::TuringMacroJit jit;
    jit.Prepare(code, 1);
    jit.Prepare(code, 1, true);
    std::array<u32, 0xc00> ram{};
    std::vector<u32> parameters;
    const auto read = [](u32) { return 0U; };
    const auto emit = [](u32, u32) { return true; };
    u32 last_pc{};

    const auto check = [&](u32 start, u32 fault, u32 last, std::string_view error) {
        const auto result = jit.Execute(start, parameters, ram, read, emit, &last_pc);
        CHECK_FALSE(result.success);
        CHECK(result.pc == fault);
        CHECK(last_pc == last);
        CHECK(result.error == error);
    };
    check(0, 6, 0, "instruction outside uploaded RAM");
    check(1, 1, 1, "parameter FIFO underflow");
    check(2, 3, 2, "instruction outside uploaded RAM");
    check(3, 3, ~0U, "instruction outside uploaded RAM");
    CHECK(jit.Execute(0, parameters, ram, read, emit).pc == 0);
}

TEST_CASE("Native macro ExecuteRawPrepared zeroes live-in registers and matches Execute",
          "[video_core][native_macro]") {
    const auto make_inst = [](u32 op0, u32 dst0, u32 src0a, u32 src0b, u32 imm0, u32 op1,
                              u32 dst1, u32 src1a, u32 src1b, u32 imm1, u32 pred_mode,
                              u32 pred_reg, u32 m0_src, u32 e0_src, bool end) {
        std::array<u32, 3> bits{};
        const auto field = [&](u32 offset, u32 count, u32 value) {
            for (u32 bit = 0; bit < count; ++bit) {
                bits[(offset + bit) / 32] |= ((value >> bit) & 1) << ((offset + bit) % 32);
            }
        };
        field(0, 1, end);
        field(1, 4, pred_mode);
        field(5, 5, pred_reg);
        field(10, 5, op0);
        field(15, 5, dst0);
        field(20, 5, src0a);
        field(25, 5, src0b);
        field(30, 16, imm0);
        field(46, 5, op1);
        field(51, 5, dst1);
        field(56, 5, src1a);
        field(61, 5, src1b);
        field(66, 16, imm1);
        field(82, 3, m0_src);
        field(85, 4, e0_src);
        return std::array<u32, 3>{bits[2], bits[1], bits[0]};
    };
    // PC 0: r1 = r2 + 5 (r2 is uninitialized -> must read 0!), r3 = 3 (loop counter)
    // PC 1: loop: r1 = r1 + r3, r3 = r3 - 1 (via sub: op=2)
    // PC 2: predicate r3 != 0 (mode=3? Let's use mode=1 UUUU / branch_ne op=25 with offset -1)
    // Actually op=25 is BNE (imm = target delta). Let's test:
    // PC 0: r1 = r2 + 7 (ADD=0, dst=1, srcA=2, srcB=25(imm), imm=7), r3 = 3 (ADD=0, dst=3, srcA=24(zero), srcB=25(imm), imm=3)
    // PC 1: r1 = r1 + r3 (ADD=0, dst=1, srcA=1, srcB=3), r3 = r3 - 1 (SUB=2, dst=3, srcA=3, srcB=25(imm), imm=1)
    // PC 2: emit method 0x200 (imm0=0x200, m0=4(ALU0?), wait: m0=5(Imm0), e0=0(ALU0) -> emit r1), BNE r3 != 0 to PC 1 (op1=26? Wait: branch is op=24 B, or predicate mode!)
    // Use pred_mode=3 (FFUU) with pred_reg=24 (zero) for a false predicate fallthrough, and end on PC 3.
    std::vector<u32> code;
    const auto push = [&](const std::array<u32, 3>& inst) {
        code.insert(code.end(), inst.begin(), inst.end());
    };
    // PC 0: pred_mode=0 (UUUU): r1 = r2 + 7 (r2 live-in -> must be zeroed), r3 = r4 + 10 (r4 live-in -> must be zeroed)
    push(make_inst(0, 1, 2, 25, 7, 0, 3, 4, 25, 10, 0, 24, 0, 0, false));
    // PC 1: pred_mode=0 (UUUU): r5 = r1 + r3 (17), imm1=0x200, emit method=imm1(6) value=alu0(1)
    push(make_inst(0, 5, 1, 3, 0, 0, 24, 24, 24, 0x200, 0, 24, 6, 1, false));
    // PC 2: pred_mode=2 (FFFF) with pred_reg=24 (0 -> mask_false=0, always skipped fallthrough), tries to clobber r5=99, end=true
    push(make_inst(0, 5, 24, 25, 99, 0, 24, 24, 24, 0x202, 2, 24, 6, 1, true));
    // PC 3: pred_mode=0 (UUUU) delay slot of end: alu0 = r5 + 1 (18), emit method=imm1(6) value=alu0(1)
    push(make_inst(0, 24, 5, 25, 1, 0, 24, 24, 24, 0x201, 0, 24, 6, 1, false));

    Tegra::TuringMacroJit jit;
    jit.Prepare(code, 1);
    std::array<u32, 0xc00> ram{};
    std::vector<u32> params{};
    std::vector<std::pair<u32, u32>> ref_writes;
    const auto ref = jit.Execute(
        0, params, ram, [](u32) { return 0U; },
        [&](u32 method, u32 value) {
            ref_writes.emplace_back(method, value);
            return true;
        });
    REQUIRE(ref.success);
    REQUIRE(ref_writes == std::vector<std::pair<u32, u32>>{{0x200, 17}, {0x201, 18}});

    Tegra::TuringMacroJit::State persistent{};
    persistent.regs.fill(0xdeadbeefU);
    persistent.dram = ram.data();
    struct Ctx {
        std::vector<std::pair<u32, u32>> writes;
    } ctx;
    persistent.user = &ctx;
    persistent.read = [](Tegra::TuringMacroJit::State*, u32) -> u32 { return 0U; };
    persistent.emit = [](Tegra::TuringMacroJit::State* st, u32 method, u32 value) -> bool {
        static_cast<Ctx*>(st->user)->writes.emplace_back(method, value);
        return true;
    };
    for (int run = 0; run < 4; ++run) {
        ctx.writes.clear();
        // Dirty every register between calls to prove live-in zeroing works on persistent State.
        persistent.regs.fill(0x12345678U + static_cast<u32>(run));
        const auto res = jit.ExecuteRawPrepared(persistent, 0, std::span<const u32>{params});
        REQUIRE(res.success);
        CHECK(ctx.writes == ref_writes);
    }
}
#endif
