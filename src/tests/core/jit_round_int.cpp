// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// FRINT* with the rounding mode the instruction names, or FPCR's for FRINTX/FRINTI. On x64 the
// half-precision ones, FRINTA and FRINTX (and every FRINT without SSE4.1) go through a C++
// fallback that is handed the mode and the exact flag.

#include <array>
#include <cstdint>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include "dynarmic/interface/A32/a32.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

namespace {

using namespace Dynarmic;

constexpr u64 CodeStart = 0x1000;
constexpr u32 Svc0 = 0xD4000001;
constexpr u32 FpcrRoundUp = 0x0040'0000;    // RMode = RP
constexpr u32 FpcrRoundDown = 0x0080'0000;  // RMode = RM
constexpr u32 Ixc = 0x10;

class RoundEnv final : public A64::UserCallbacks {
public:
    A64::Jit* jit = nullptr;
    u32 instruction = 0;

    std::optional<std::uint32_t> MemoryReadCode(u64 vaddr) override {
        return vaddr == CodeStart ? instruction : Svc0;
    }
    u64 MemoryRead(u64, size_t) override { return 0; }
    A64::Vector MemoryRead128(u64) override { return {}; }
    void MemoryWrite(u64, u64, size_t) override {}
    void MemoryWrite128(u64, A64::Vector) override {}
    void CallSVC(std::uint32_t) override { jit->HaltExecution(); }
    void ExceptionRaised(u64, A64::Exception) override {}
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return 0; }
    u64 GetCNTPCT() override { return 0; }
};

struct Rounded {
    u64 value;
    u32 fpsr;
};

/// Runs `instruction` (Vd = v0, Vn = v1) on `input` with `fpcr`.
Rounded Run(u32 instruction, u64 input, u32 fpcr) {
    RoundEnv env;
    env.instruction = instruction | (1u << 5);
    ExclusiveMonitor monitor{1};
    A64::UserConfig config{};
    config.callbacks = &env;
    config.global_monitor = &monitor;
    config.enable_cycle_counting = false;
    A64::Jit jit{config};
    env.jit = &jit;
    std::array<A64::Vector, 32> vectors{};
    vectors[1] = {input, 0};
    jit.SetVectors(vectors);
    jit.SetPC(CodeStart);
    jit.SetFpcr(fpcr);
    jit.SetFpsr(0);
    jit.Run();
    return {jit.GetVectors()[0][0], jit.GetFpsr() & 0x9F};
}

} // Anonymous namespace

// The arm64 backend has no half-precision FRINT yet: those cases run where it is the x64 backend's.
#if defined(__x86_64__) || defined(_M_X64)
constexpr bool RunHalves = true;
#else
constexpr bool RunHalves = false;
#endif

TEST_CASE("JIT: FRINT rounds with the mode the instruction names", "[jit][round_int]") {
    // FRINTA S and D: ties round away from zero whatever FPCR says. Only FRINTX reports Inexact.
    for (const auto& [instruction, input, expected] : std::array<std::array<u64, 3>, 4>{{
             {0x1E264000, 0x4020'0000, 0x4040'0000},                          // 2.5f -> 3
             {0x1E264000, 0xC020'0000, 0xC040'0000},                          // -2.5f -> -3
             {0x1E664000, 0x4004'0000'0000'0000, 0x4008'0000'0000'0000},      // 2.5 -> 3
             {0x1E664000, 0xC004'0000'0000'0000, 0xC008'0000'0000'0000},      // -2.5 -> -3
         }}) {
        const Rounded rounded = Run(static_cast<u32>(instruction), input, FpcrRoundDown);
        INFO("instruction 0x" << std::hex << instruction << " input 0x" << input);
        CHECK(rounded.value == expected);
        CHECK(rounded.fpsr == 0);
    }
    if (RunHalves) {
        // FRINTM H under FPCR's round up: 20.796875 goes down to 20.
        const Rounded down = Run(0x1EE54000, 0x4D33, FpcrRoundUp);
        CHECK(down.value == 0x4D00);
        CHECK(down.fpsr == 0);
        // FRINTA H: -2.5 to -3.
        CHECK(Run(0x1EE64000, 0xC100, FpcrRoundDown).value == 0xC200);
        // FRINTI H takes FPCR's mode: 2.5 down to 2, not inexact.
        const Rounded current = Run(0x1EE7C000, 0x4100, FpcrRoundDown);
        CHECK(current.value == 0x4000);
        CHECK(current.fpsr == 0);
    }
}

TEST_CASE("JIT: FRINTX rounds with FPCR's mode and reports inexact", "[jit][round_int]") {
    // FRINTX S and D under round down: 2.5 to 2, inexact.
    const Rounded single = Run(0x1E274000, 0x4020'0000, FpcrRoundDown);
    CHECK(single.value == 0x4000'0000);
    CHECK(single.fpsr == Ixc);
    const Rounded twice = Run(0x1E674000, 0x4004'0000'0000'0000, FpcrRoundDown);
    CHECK(twice.value == 0x4000'0000'0000'0000);
    CHECK(twice.fpsr == Ixc);
    if (RunHalves) {
        // FRINTX H under round down: 2.5 to 2, inexact.
        const Rounded half = Run(0x1EE74000, 0x4100, FpcrRoundDown);
        CHECK(half.value == 0x4000);
        CHECK(half.fpsr == Ixc);
    }
    // An integer stays exact.
    CHECK(Run(0x1E674000, 0x4000'0000'0000'0000, FpcrRoundDown).fpsr == 0);
}

TEST_CASE("JIT: FRINTA edge cases preserve IEEE-754 bits and FPSR", "[jit][round_int]") {
    constexpr u32 FrintaS = 0x1E264000;
    constexpr u32 FrintaD = 0x1E664000;
    constexpr u32 FpcrDN = 1u << 25;
    constexpr u32 FpcrFZ = 1u << 24;
    constexpr u32 Ioc = 0x01;
    constexpr u32 Idc = 0x80;

    for (const u32 rmode : {0u, FpcrRoundUp, FpcrRoundDown, 0x00C0'0000u}) {
        // Single-precision edge cases: +/-0, +/-0.49999997, +/-0.5, +/-1.5, +/-(2^23-0.5), +/-2^23, +/-FLT_MAX, +/-Inf, subnormals.
        for (const auto& [input, expected] : std::array<std::pair<u64, u64>, 16>{{
                 {0x0000'0000u, 0x0000'0000u}, // +0.0
                 {0x8000'0000u, 0x8000'0000u}, // -0.0
                 {0x0000'0001u, 0x0000'0000u}, // +min subnormal
                 {0x8000'0001u, 0x8000'0000u}, // -min subnormal
                 {0x3EFF'FFFFu, 0x0000'0000u}, // +nextafter(0.5f, 0)
                 {0xBEFF'FFFFu, 0x8000'0000u}, // -nextafter(0.5f, 0)
                 {0x3F00'0000u, 0x3F80'0000u}, // +0.5f -> +1.0f
                 {0xBF00'0000u, 0xBF80'0000u}, // -0.5f -> -1.0f
                 {0x3FC0'0000u, 0x4000'0000u}, // +1.5f -> +2.0f
                 {0xBFC0'0000u, 0xC000'0000u}, // -1.5f -> -2.0f
                 {0x4AFF'FFFFu, 0x4B00'0000u}, // +(2^23 - 0.5f) -> +2^23
                 {0xCAFF'FFFFu, 0xCB00'0000u}, // -(2^23 - 0.5f) -> -2^23
                 {0x4B00'0000u, 0x4B00'0000u}, // +2^23 -> +2^23
                 {0x7F7F'FFFFu, 0x7F7F'FFFFu}, // +FLT_MAX
                 {0x7F80'0000u, 0x7F80'0000u}, // +Inf
                 {0xFF80'0000u, 0xFF80'0000u}, // -Inf
             }}) {
            const Rounded r = Run(FrintaS, input, rmode);
            INFO("f32 rmode=0x" << std::hex << rmode << " in=0x" << input);
            CHECK(r.value == expected);
            CHECK(r.fpsr == 0);
        }

        // Double-precision edge cases.
        for (const auto& [input, expected] : std::array<std::pair<u64, u64>, 16>{{
                 {0x0000'0000'0000'0000ull, 0x0000'0000'0000'0000ull}, // +0.0
                 {0x8000'0000'0000'0000ull, 0x8000'0000'0000'0000ull}, // -0.0
                 {0x0000'0000'0000'0001ull, 0x0000'0000'0000'0000ull}, // +min subnormal
                 {0x8000'0000'0000'0001ull, 0x8000'0000'0000'0000ull}, // -min subnormal
                 {0x3FDF'FFFF'FFFF'FFFFull, 0x0000'0000'0000'0000ull}, // +nextafter(0.5, 0)
                 {0xBFDF'FFFF'FFFF'FFFFull, 0x8000'0000'0000'0000ull}, // -nextafter(0.5, 0)
                 {0x3FE0'0000'0000'0000ull, 0x3FF0'0000'0000'0000ull}, // +0.5 -> +1.0
                 {0xBFE0'0000'0000'0000ull, 0xBFF0'0000'0000'0000ull}, // -0.5 -> -1.0
                 {0x3FF8'0000'0000'0000ull, 0x4000'0000'0000'0000ull}, // +1.5 -> +2.0
                 {0xBFF8'0000'0000'0000ull, 0xC000'0000'0000'0000ull}, // -1.5 -> -2.0
                 {0x432F'FFFF'FFFF'FFFFull, 0x4330'0000'0000'0000ull}, // +(2^52 - 0.5) -> +2^52
                 {0xC32F'FFFF'FFFF'FFFFull, 0xC330'0000'0000'0000ull}, // -(2^52 - 0.5) -> -2^52
                 {0x4330'0000'0000'0000ull, 0x4330'0000'0000'0000ull}, // +2^52 -> +2^52
                 {0x7FEF'FFFF'FFFF'FFFFull, 0x7FEF'FFFF'FFFF'FFFFull}, // +DBL_MAX
                 {0x7FF0'0000'0000'0000ull, 0x7FF0'0000'0000'0000ull}, // +Inf
                 {0xFFF0'0000'0000'0000ull, 0xFFF0'0000'0000'0000ull}, // -Inf
             }}) {
            const Rounded r = Run(FrintaD, input, rmode);
            INFO("f64 rmode=0x" << std::hex << rmode << " in=0x" << input);
            CHECK(r.value == expected);
            CHECK(r.fpsr == 0);
        }
    }

    // NaNs with DN=0 and DN=1, plus FZ=1 on subnormals.
    CHECK(Run(FrintaS, 0x7FC1'2345u, 0).value == 0x7FC1'2345u);
    CHECK(Run(FrintaS, 0x7FC1'2345u, 0).fpsr == 0);
    CHECK(Run(FrintaS, 0x7F81'2345u, 0).value == 0x7FC1'2345u);
    CHECK((Run(FrintaS, 0x7F81'2345u, 0).fpsr & Ioc) == Ioc);
    CHECK(Run(FrintaS, 0x7FC1'2345u, FpcrDN).value == 0x7FC0'0000u);
    CHECK(Run(FrintaS, 0x7F81'2345u, FpcrDN).value == 0x7FC0'0000u);
    CHECK((Run(FrintaS, 0x7F81'2345u, FpcrDN).fpsr & Ioc) == Ioc);

    CHECK(Run(FrintaD, 0x7FF8'1234'5678'9ABCu, 0).value == 0x7FF8'1234'5678'9ABCu);
    CHECK(Run(FrintaD, 0x7FF8'1234'5678'9ABCu, 0).fpsr == 0);
    CHECK(Run(FrintaD, 0x7FF0'1234'5678'9ABCu, 0).value == 0x7FF8'1234'5678'9ABCu);
    CHECK((Run(FrintaD, 0x7FF0'1234'5678'9ABCu, 0).fpsr & Ioc) == Ioc);
    CHECK(Run(FrintaD, 0x7FF8'1234'5678'9ABCu, FpcrDN).value == 0x7FF8'0000'0000'0000ull);
    CHECK(Run(FrintaD, 0x7FF0'1234'5678'9ABCu, FpcrDN).value == 0x7FF8'0000'0000'0000ull);
    CHECK((Run(FrintaD, 0x7FF0'1234'5678'9ABCu, FpcrDN).fpsr & Ioc) == Ioc);

    {
        const Rounded r = Run(FrintaS, 0x8000'0001u, FpcrFZ);
        CHECK(r.value == 0x8000'0000u);
        CHECK((r.fpsr & Idc) == Idc);
    }
    {
        const Rounded r = Run(FrintaD, 0x8000'0000'0000'0001ull, FpcrFZ);
        CHECK(r.value == 0x8000'0000'0000'0000ull);
        CHECK((r.fpsr & Idc) == Idc);
    }
}

TEST_CASE("JIT: Vector FRINTA 4S and 2D match IEEE-754 bits and FPSR", "[jit][round_int]") {
    constexpr u32 Frinta4S = 0x6E218800; // FRINTA V0.4S, Vn.4S
    constexpr u32 Frinta2D = 0x6E618800; // FRINTA V0.2D, Vn.2D
    constexpr u32 FpcrDN = 1u << 25;
    constexpr u32 FpcrFZ = 1u << 24;
    constexpr u32 Ioc = 0x01;
    constexpr u32 Idc = 0x80;

    const auto run_vec = [](u32 instruction, A64::Vector input, u32 fpcr) {
        RoundEnv env;
        env.instruction = instruction | (1u << 5);
        ExclusiveMonitor monitor{1};
        A64::UserConfig config{};
        config.callbacks = &env;
        config.global_monitor = &monitor;
        config.enable_cycle_counting = false;
        A64::Jit jit{config};
        env.jit = &jit;
        std::array<A64::Vector, 32> vectors{};
        vectors[1] = input;
        jit.SetVectors(vectors);
        jit.SetPC(CodeStart);
        jit.SetFpcr(fpcr);
        jit.SetFpsr(0);
        jit.Run();
        return std::pair<A64::Vector, u32>{jit.GetVectors()[0], jit.GetFpsr() & 0x9F};
    };

    const auto pack4s = [](u32 a, u32 b, u32 c, u32 d) -> A64::Vector {
        return {u64{a} | (u64{b} << 32), u64{c} | (u64{d} << 32)};
    };

    for (const u32 rmode : {0u, FpcrRoundUp, FpcrRoundDown, 0x00C0'0000u}) {
        // 4S normal/edge mixes including +/-0, +/-subnormal, +/-0.49999997, +/-0.5, +/-1.5, +/-2^23, +/-Inf
        for (const auto& [in, exp] : std::array<std::pair<A64::Vector, A64::Vector>, 4>{{
                 {pack4s(0x0000'0000u, 0x8000'0000u, 0x0000'0001u, 0x8000'0001u),
                  pack4s(0x0000'0000u, 0x8000'0000u, 0x0000'0000u, 0x8000'0000u)},
                 {pack4s(0x3EFF'FFFFu, 0xBEFF'FFFFu, 0x3F00'0000u, 0xBF00'0000u),
                  pack4s(0x0000'0000u, 0x8000'0000u, 0x3F80'0000u, 0xBF80'0000u)},
                 {pack4s(0x3FC0'0000u, 0xBFC0'0000u, 0x4AFF'FFFFu, 0xCAFF'FFFFu),
                  pack4s(0x4000'0000u, 0xC000'0000u, 0x4B00'0000u, 0xCB00'0000u)},
                 {pack4s(0x4B00'0000u, 0x7F7F'FFFFu, 0x7F80'0000u, 0xFF80'0000u),
                  pack4s(0x4B00'0000u, 0x7F7F'FFFFu, 0x7F80'0000u, 0xFF80'0000u)},
             }}) {
            const auto [out, fpsr] = run_vec(Frinta4S, in, rmode);
            INFO("4S rmode=0x" << std::hex << rmode);
            CHECK(out == exp);
            CHECK(fpsr == 0);
        }

        // 2D edge mixes
        for (const auto& [in, exp] : std::array<std::pair<A64::Vector, A64::Vector>, 6>{{
                 {{0x0000'0000'0000'0000ull, 0x8000'0000'0000'0000ull},
                  {0x0000'0000'0000'0000ull, 0x8000'0000'0000'0000ull}},
                 {{0x0000'0000'0000'0001ull, 0x8000'0000'0000'0001ull},
                  {0x0000'0000'0000'0000ull, 0x8000'0000'0000'0000ull}},
                 {{0x3FDF'FFFF'FFFF'FFFFull, 0xBFDF'FFFF'FFFF'FFFFull},
                  {0x0000'0000'0000'0000ull, 0x8000'0000'0000'0000ull}},
                 {{0x3FE0'0000'0000'0000ull, 0xBFE0'0000'0000'0000ull},
                  {0x3FF0'0000'0000'0000ull, 0xBFF0'0000'0000'0000ull}},
                 {{0x432F'FFFF'FFFF'FFFFull, 0xC32F'FFFF'FFFF'FFFFull},
                  {0x4330'0000'0000'0000ull, 0xC330'0000'0000'0000ull}},
                 {{0x7FEF'FFFF'FFFF'FFFFull, 0xFFF0'0000'0000'0000ull},
                  {0x7FEF'FFFF'FFFF'FFFFull, 0xFFF0'0000'0000'0000ull}},
             }}) {
            const auto [out, fpsr] = run_vec(Frinta2D, in, rmode);
            INFO("2D rmode=0x" << std::hex << rmode);
            CHECK(out == exp);
            CHECK(fpsr == 0);
        }
    }

    // NaN preservation (DN=0), DefaultNaN (DN=1), SNaN IOC, and FZ=1 subnormals.
    {
        const auto [out, fpsr] =
            run_vec(Frinta4S, pack4s(0x7FC1'2345u, 0x7F81'2345u, 0xBF00'0000u, 0xFF80'0000u), 0);
        CHECK(out == pack4s(0x7FC1'2345u, 0x7FC1'2345u, 0xBF80'0000u, 0xFF80'0000u));
        CHECK((fpsr & Ioc) == Ioc);
    }
    {
        const auto [out, fpsr] = run_vec(
            Frinta4S, pack4s(0x7FC1'2345u, 0x7F81'2345u, 0x3F00'0000u, 0x8000'0001u),
            FpcrDN | FpcrFZ);
        CHECK(out == pack4s(0x7FC0'0000u, 0x7FC0'0000u, 0x3F80'0000u, 0x8000'0000u));
        CHECK((fpsr & (Ioc | Idc)) == (Ioc | Idc));
    }
    {
        const auto [out, fpsr] =
            run_vec(Frinta2D, {0x7FF8'1234'5678'9ABCu, 0x7FF0'1234'5678'9ABCu}, 0);
        CHECK(out == A64::Vector{0x7FF8'1234'5678'9ABCu, 0x7FF8'1234'5678'9ABCu});
        CHECK((fpsr & Ioc) == Ioc);
    }
    {
        const auto [out, fpsr] =
            run_vec(Frinta2D, {0x7FF8'1234'5678'9ABCu, 0x8000'0000'0000'0001ull}, FpcrDN | FpcrFZ);
        CHECK(out == A64::Vector{0x7FF8'0000'0000'0000ull, 0x8000'0000'0000'0000ull});
        CHECK((fpsr & (Ioc | Idc)) == Idc);
    }
}

TEST_CASE("JIT: GetFirstRegisters and SetFirstRegisters round-trip X0..X7", "[jit][round_int]") {
    RoundEnv env;
    env.instruction = Svc0;
    ExclusiveMonitor monitor{1};
    A64::UserConfig config{};
    config.callbacks = &env;
    config.global_monitor = &monitor;
    A64::Jit jit{config};
    env.jit = &jit;

    const std::array<u64, 8> expected{0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    jit.SetRegister(8, 0xDEAD'BEEF'CAFE'BABEull);
    jit.SetFirstRegisters(expected);
    std::array<u64, 8> actual{};
    jit.GetFirstRegisters(actual);
    CHECK(actual == expected);
    for (size_t i = 0; i < 8; ++i) {
        CHECK(jit.GetRegister(i) == expected[i]);
    }
    CHECK(jit.GetRegister(8) == 0xDEAD'BEEF'CAFE'BABEull);
}

TEST_CASE("JIT: A32 VRINTA.F32 records FPSCR.IDC on subnormal lanes even when FPSCR.FZ is clear",
          "[jit][round_int]") {
    struct A32RoundEnv final : A32::UserCallbacks {
        u32 instruction{};
        A32::Jit* jit{};

        u64 MemoryRead(A32::VAddr vaddr, size_t) override {
            if (vaddr == 0x1000) {
                return instruction;
            }
            if (vaddr == 0x1004) {
                return 0xEF00'0000u; // SVC #0
            }
            return 0;
        }
        void MemoryWrite(A32::VAddr, u64, size_t) override {}
        void CallSVC(u32) override {
            jit->HaltExecution();
        }
        void ExceptionRaised(A32::VAddr, A32::Exception) override {
            jit->HaltExecution();
        }
        void AddTicks(u64) override {}
        u64 GetTicksRemaining() override {
            return 1000;
        }
    };

    A32RoundEnv env;
    env.instruction = 0xF3BA'0542u; // VRINTA.F32 Q0, Q1
    ExclusiveMonitor monitor{1};
    A32::UserConfig config{};
    config.arch_version = A32::ArchVersion::v8;
    config.callbacks = &env;
    config.global_monitor = &monitor;
    config.enable_cycle_counting = false;
    A32::Jit jit{config};
    env.jit = &jit;

    jit.Regs()[15] = 0x1000;
    jit.SetCpsr(0x0000'0010u); // User mode, ARM
    jit.SetFpscr(0);           // Guest FPSCR.FZ == 0 (ASIMD standard value forces FZ == 1)
    jit.ExtRegs()[4] = 0x8000'0001u; // Q1.S0 = -subnormal
    jit.ExtRegs()[5] = 0x3F00'0000u; // Q1.S1 = +0.5 -> +1.0
    jit.ExtRegs()[6] = 0xBF00'0000u; // Q1.S2 = -0.5 -> -1.0
    jit.ExtRegs()[7] = 0x0000'0000u; // Q1.S3 = +0.0
    jit.Run();

    CHECK(jit.ExtRegs()[0] == 0x8000'0000u);
    CHECK(jit.ExtRegs()[1] == 0x3F80'0000u);
    CHECK(jit.ExtRegs()[2] == 0xBF80'0000u);
    CHECK(jit.ExtRegs()[3] == 0x0000'0000u);
    CHECK((jit.Fpscr() & 0x80u) == 0x80u);
}
