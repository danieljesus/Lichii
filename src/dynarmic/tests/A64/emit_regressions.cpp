// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Emitter regressions found by tools/jitbench/fuzz: each instruction compiled in a normal block
// (Run) must give the result single-stepping gives, without the emitter throwing.

#include <bit>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <oaknut/oaknut.hpp>

#include "./testenv.h"
#include "common/uint128.h"
#include "common/x64/rdtsc.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/interface/optimization_flags.h"

using namespace Dynarmic;
using namespace oaknut::util;

namespace {

class HaltOnSvcEnv final : public A64TestEnv {
public:
    A64::Jit* jit = nullptr;
    bool svc = false;
    void CallSVC(std::uint32_t) override {
        svc = true;
        jit->HaltExecution();
    }
};

template<typename Gen>
Vector RunV0(bool step, Gen&& gen) {
    HaltOnSvcEnv env;
    oaknut::VectorCodeGenerator code{env.code_mem, nullptr};
    gen(code);
    code.SVC(0);
    A64::UserConfig config{};
    config.callbacks = &env;
    config.enable_cycle_counting = false;
    A64::Jit jit{config};
    env.jit = &jit;
    jit.SetPC(0);
    jit.SetVector(0, {0x0123456789ABCDEF, 0xFEDCBA9876543210});
    jit.SetVector(1, {0x1122334455667788, 0x99AABBCCDDEEFF00});
    if (step) {
        while (!env.svc) jit.Step();
    } else {
        jit.Run();
    }
    return jit.GetVector(0);
}

}  // namespace

TEST_CASE("A64: SM4E table address", "[a64][emit_regressions]") {
    // The S-box was addressed as an absolute disp32 memory operand: Xbyak error 15 ("can't use
    // 64bit disp") whenever the host image sits above 4 GiB (PIE, Windows).
    const auto gen = [](auto& code) { code.SM4E(V0.S4(), V1.S4()); };
    REQUIRE(RunV0(false, gen) == RunV0(true, gen));
}

TEST_CASE("A64: UCVTF of 64 bits to a single keeps every other register", "[a64][emit_regressions]") {
    // Without AVX-512 the sign of the value picks one of two paths. With no free register, a value
    // was moved to the stack on one path only, and read back from there after both.
    constexpr int live = 20;  // More than x64 has registers
    const u64 value = GENERATE(u64{0}, u64{0x1'2345'6789}, u64{0x7FFF'FFFF'FFFF'FFFF},
                               u64{0x8000'0000'0000'0000}, u64{0x8000'0123'4567'89AB},
                               ~u64{0});
    // How the emulator's cores keep values off the stack
    const bool spare_registers = GENERATE(false, true);
    CAPTURE(value, spare_registers);

    HaltOnSvcEnv env;
    oaknut::VectorCodeGenerator code{env.code_mem, nullptr};
    for (int i = 0; i < live; ++i) {
        code.ADD(oaknut::XReg{i}, oaknut::XReg{i}, i + 1);
    }
    code.UCVTF(S0, X30);
    for (int i = 0; i < live; ++i) {
        code.ADD(oaknut::XReg{i}, oaknut::XReg{i}, 0x100);
    }
    code.SVC(0);
    A64::UserConfig config{};
    config.callbacks = &env;
    config.enable_cycle_counting = false;
    config.spill_to_free_gpr = spare_registers;
    config.scratch_copy_to_free_reg = spare_registers;
    A64::Jit jit{config};
    env.jit = &jit;
    jit.SetPC(0);
    for (int i = 0; i < live; ++i) {
        jit.SetRegister(i, u64(i) << 32);
    }
    jit.SetRegister(30, value);
    jit.Run();

    CHECK(jit.GetVector(0) == Vector{std::bit_cast<u32>(static_cast<float>(value)), 0});
    CHECK(jit.GetRegister(30) == value);
    for (int i = 0; i < live; ++i) {
        CAPTURE(i);
        CHECK(jit.GetRegister(i) == (u64(i) << 32) + i + 1 + 0x100);
    }
}

TEST_CASE("A64: inline CNTPCT applies live clock changes to compiled code",
          "[a64][inline_cntpct]") {
    constexpr u64 callback_ticks = 0x12345678'9abcdef0;
    struct CounterEnv final : A64TestEnv {
        A64::Jit* jit{};
        u64 last_read{};
        unsigned reads{};
        void CallSVC(u32) override { jit->HaltExecution(); }
        u64 GetCNTPCT() override {
            ++reads;
            return last_read = callback_ticks;
        }
    } env, second_env;

    oaknut::VectorCodeGenerator code{env.code_mem, nullptr};
    oaknut::Label read;
    code.BL(read);
    code.SVC(0);
    code.l(read);
    code.ADD(X4, X2, X3);
    code.ADD(V4.D2(), V2.D2(), V3.D2());
    code.dw(0xd53be021);  // MRS X1, CNTPCT_EL0
    code.ADD(X5, X4, X3);
    code.ADD(V5.D2(), V4.D2(), V3.D2());
    code.RET();

    std::atomic<u64> factor{};
    std::atomic<u32> mode{};
    A64::UserConfig config{};
    config.callbacks = &env;
    config.wall_clock_cntpct = true;
    config.enable_cycle_counting = false;
    config.inline_cntpct_factor = &factor;
    config.inline_cntpct_mode = &mode;
    config.inline_cntpct_last = &env.last_read;
    config.inline_cntpct_spin_ticks = 52;
    config.omit_block_frame = config.host_call_return = config.compact_block_exits = true;
    const bool shared = GENERATE(false, true);
    if (shared) {
        config.shared_code_cache = A64::MakeSharedCodeCache();
    }
    A64::Jit jit{config};
    env.jit = &jit;
    std::optional<A64::Jit> second_jit;
    if (shared) {
        second_env.code_mem = env.code_mem;
        config.callbacks = &second_env;
        config.inline_cntpct_last = &second_env.last_read;
        second_jit.emplace(config);
        second_env.jit = &*second_jit;
    }

    const auto run = [](CounterEnv& active) {
        auto& runner = *active.jit;
        runner.SetPC(0);
        runner.SetRegister(2, 100);
        runner.SetRegister(3, 200);
        runner.SetVector(2, {10, 20});
        runner.SetVector(3, {30, 40});
        runner.Run();
        CHECK(runner.GetRegister(5) == 500);
        CHECK(runner.GetVector(5) == Vector{70, 100});
        CHECK(runner.GetRegister(1) == active.last_read);
        return runner.GetRegister(1);
    };

    for (const auto guest_hz : {19'200'000, 31'250'000}) {
        const u64 scale = Common::GetFixedPoint64Factor(guest_hz, 3'000'000'000);
        factor.store(scale, std::memory_order_relaxed);
        mode.store(0, std::memory_order_relaxed);
        const u64 before = Common::MultiplyHigh(Common::X64::FencedRDTSC(), scale);
        const u64 ticks = run(env);
        const u64 after = Common::MultiplyHigh(Common::X64::FencedRDTSC(), scale);
        CHECK(ticks >= before);
        CHECK(ticks <= after);
        if (shared) {
            const u64 second_ticks = run(second_env);
            CHECK(second_ticks >= ticks);
            CHECK(env.last_read == ticks);
            CHECK(second_env.reads == env.reads);
        }

        const unsigned old_reads = env.reads;
        mode.store(1, std::memory_order_relaxed);
        CHECK(run(env) == callback_ticks);
        CHECK(env.reads == old_reads + 1);
        if (shared) {
            CHECK(run(second_env) == callback_ticks);
            CHECK(second_env.reads == old_reads + 1);
            CHECK(env.reads == old_reads + 1);
        }
    }
    CHECK(env.reads == 2);
}

TEST_CASE("A64: LSE atomics retry an exclusive store that fails with a halt pending",
          "[a64][emit_regressions]") {
    // Another core stores 9 over the 7 the atomic read, failing its exclusive store, and halts
    // the Jit (BreakLoop). As with the exclusive loop the atomic replaced, it must not retire
    // with the stale 7: Run returns at the atomic with no register changed, and it runs again.
    // X3 checks that the write before the atomic reached the JIT state.
    struct CompetingStoreEnv final : A64TestEnv {
        A64::Jit* jit{};
        bool svc{};
        bool fail_next{};
        void CallSVC(u32) override {
            svc = true;
            jit->HaltExecution();
        }
        bool Compete(u64 vaddr, size_t size) {
            MemoryWrite(vaddr, 9, size);
            jit->HaltExecution(HaltReason::UserDefined2);
            fail_next = false;
            return false;
        }
        bool MemoryWriteExclusive32(u64 vaddr, u32 value, u32 expected) override {
            return fail_next ? Compete(vaddr, 4) : A64TestEnv::MemoryWriteExclusive32(vaddr, value, expected);
        }
        bool MemoryWriteExclusive64(u64 vaddr, u64 value, u64 expected) override {
            return fail_next ? Compete(vaddr, 8) : A64TestEnv::MemoryWriteExclusive64(vaddr, value, expected);
        }
    };
    struct Atomic {
        const char* name;
        u32 encoding;  // Rs = 1, Rt = 2, Rn = 0
        u64 x1, x2;
        size_t result_reg;
        u64 result, memory;
    };
    const auto atomic = GENERATE(
        Atomic{"LDADD W1, W2, [X0]", 0xb8210002, 42, 0x55, 2, 9, 51},
        Atomic{"SWP W1, W2, [X0]", 0xb8218002, 42, 0x55, 2, 9, 42},
        Atomic{"CAS W1, W2, [X0]", 0x88a17c02, 7, 42, 1, 9, 9},
        Atomic{"LDADD X1, X2, [X0]", 0xf8210002, 42, 0x55, 2, 9, 51},
        Atomic{"SWP X1, X2, [X0]", 0xf8218002, 42, 0x55, 2, 9, 42},
        Atomic{"CAS X1, X2, [X0]", 0xc8a17c02, 7, 42, 1, 9, 9});
    // The fastmem variant's address is outside its 4 KiB window, so the atomic takes the stub.
    const bool fastmem = GENERATE(false, true);
    const bool check_halt = GENERATE(false, true);
    const bool use_monitor = GENERATE(false, true);
    const bool host_frames = GENERATE(false, true);
    CAPTURE(atomic.name, fastmem, check_halt, use_monitor, host_frames);
    const size_t size = (atomic.encoding >> 30) == 3 ? 8 : 4;

    CompetingStoreEnv env;
    env.code_mem = {
        0x94000002,  // BL +8
        0xd4000001,  // SVC #0
        0x91000463,  // ADD X3, X3, #1
        atomic.encoding,
        0xd28000a3,  // MOV X3, #5
        0xd65f03c0,  // RET
    };
    ExclusiveMonitor monitor{1};
    A64::UserConfig config{};
    config.callbacks = &env;
    config.enable_cycle_counting = false;
    config.fastmem_exclusive_access = false;
    config.check_halt_on_memory_access = check_halt;
    config.processor_id = 0;
    if (use_monitor) {
        config.global_monitor = &monitor;
    }
    std::vector<u8> fastmem_window(4096);
    if (fastmem) {
        config.fastmem_pointer = reinterpret_cast<uintptr_t>(fastmem_window.data());
        config.fastmem_address_space_bits = 12;
        config.silently_mirror_fastmem = false;
        config.fastmem_exclusive_access = true;
        config.unsafe_optimizations = true;
        config.optimizations |= OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
    }
    config.omit_block_frame = config.host_call_return = config.compact_block_exits = host_frames;
    A64::Jit jit{config};
    env.jit = &jit;

    constexpr u64 address = 0x1000;
    env.MemoryWrite(address, 7, size);
    jit.SetPC(0);
    jit.SetRegister(0, address);
    jit.SetRegister(1, atomic.x1);
    jit.SetRegister(2, atomic.x2);
    jit.SetRegister(3, 100);
    env.fail_next = true;

    CHECK(Has(jit.Run(), HaltReason::UserDefined2));
    CHECK(!env.svc);
    CHECK(jit.GetPC() == 12);
    CHECK(jit.GetRegister(1) == atomic.x1);
    CHECK(jit.GetRegister(2) == atomic.x2);
    CHECK(jit.GetRegister(3) == 101);
    CHECK(jit.GetRegister(30) == 4);
    CHECK(env.MemoryRead(address, size) == 9);

    for (int runs = 0; !env.svc && runs < 4; ++runs) {
        jit.Run();
    }
    REQUIRE(env.svc);
    CHECK(jit.GetRegister(atomic.result_reg) == atomic.result);
    CHECK(jit.GetRegister(3) == 5);
    CHECK(env.MemoryRead(address, size) == atomic.memory);
}

TEST_CASE("A64: FRINTA keeps every other vector register", "[a64][emit_regressions]") {
    // A NaN skips the rounding. With no free register, a value was moved to the stack on the other
    // path only, and read back from there after both.
    constexpr int live = 24;  // More than the x64 JIT can use
    struct Case {
        bool is_double;
        u64 input;
        u64 result;
    };
    const Case c = GENERATE(Case{false, 0x40200000, 0x40400000},  // 2.5 to 3
                            Case{false, 0x7FC12345, 0x7FC12345},  // Quiet NaN
                            Case{false, 0xFF812345, 0xFFC12345},  // Signaling NaN
                            Case{true, 0x4004000000000000, 0x4008000000000000},
                            Case{true, 0x7FF8123456789ABC, 0x7FF8123456789ABC},
                            Case{true, 0xFFF0123456789ABC, 0xFFF8123456789ABC});
    const bool default_nan = GENERATE(false, true);
    // How the emulator's cores keep values off the stack
    const bool spare_registers = GENERATE(false, true);
    CAPTURE(c.is_double, c.input, default_nan, spare_registers);

    HaltOnSvcEnv env;
    oaknut::VectorCodeGenerator code{env.code_mem, nullptr};
    for (int i = 0; i < live; ++i) {
        code.ADD(oaknut::QReg{i}.D2(), oaknut::QReg{i}.D2(), V31.D2());
    }
    if (c.is_double) {
        code.FRINTA(D29, D30);
    } else {
        code.FRINTA(S29, S30);
    }
    for (int i = 0; i < live; ++i) {
        code.ADD(oaknut::QReg{i}.D2(), oaknut::QReg{i}.D2(), V31.D2());
    }
    code.SVC(0);
    A64::UserConfig config{};
    config.callbacks = &env;
    config.enable_cycle_counting = false;
    config.spill_to_free_gpr = spare_registers;
    config.scratch_copy_to_free_reg = spare_registers;
    A64::Jit jit{config};
    env.jit = &jit;
    jit.SetPC(0);
    jit.SetFpcr(default_nan ? 1u << 25 : 0);
    for (int i = 0; i < live; ++i) {
        jit.SetVector(i, {u64(i) << 32, ~u64(i)});
    }
    jit.SetVector(30, {c.input, 0});
    jit.SetVector(31, {3, 5});
    jit.Run();

    const bool is_nan = (c.input & ~(u64{1} << (c.is_double ? 63 : 31))) > (c.is_double ? 0x7FF0000000000000 : 0x7F800000);
    const u64 nan = c.is_double ? 0x7FF8000000000000 : 0x7FC00000;
    CHECK(jit.GetVector(29) == Vector{is_nan && default_nan ? nan : c.result, 0});
    for (int i = 0; i < live; ++i) {
        CAPTURE(i);
        CHECK(jit.GetVector(i) == Vector{(u64(i) << 32) + 6, ~u64(i) + 10});
    }
}
