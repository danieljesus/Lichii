// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/fp/fpsr.h"
#include "dynarmic/common/fp/op/FPRecipEstimate.h"

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

namespace {

using namespace Dynarmic;

constexpr u64 RecipCodeStart = 0x1000;
constexpr u32 RecipSvc0 = 0xD4000001;

class RecipEnv final : public A64::UserCallbacks {
public:
    A64::Jit* jit = nullptr;
    u32 instruction = 0;

    std::optional<std::uint32_t> MemoryReadCode(u64 vaddr) override {
        return vaddr == RecipCodeStart ? instruction : RecipSvc0;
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

std::pair<A64::Vector, u32> RunRecip(A64::Jit& jit, A64::Vector input, u32 fpcr) {
    jit.SetVector(1, input);
    jit.SetVector(0, {0xAAAAAAAA'AAAAAAAAull, 0x55555555'55555555ull});
    jit.SetPC(RecipCodeStart);
    jit.SetFpcr(fpcr);
    jit.SetFpsr(0);
    jit.Run();
    return {jit.GetVector(0), jit.GetFpsr() & 0x9F};
}

} // Anonymous namespace

TEST_CASE("Reciprocal estimates preserve sign, exponent boundaries and sticky flags",
          "[jit_recip_estimate]") {
    using namespace Dynarmic::FP;
    const auto check = []<typename T>(T input, T expected, u32 fpcr = 0, u32 raised = 0) {
        CAPTURE(input, fpcr);
        FPSR status{0x10};
        CHECK(FPRecipEstimate(input, FPCR{fpcr}, status) == expected);
        CHECK(status.Value() == (0x10U | raised));
    };

    // -1, the smallest normal input, and the last input before a subnormal estimate.
    check(u16{0xbc00}, u16{0xbbfc});
    check(u16{0x0400}, u16{0x73fc});
    check(u16{0x73ff}, u16{0x0400});
    check(0xbf800000U, 0xbf7f8000U);
    check(0x00800000U, 0x7e7f8000U);
    check(0x7e7fffffU, 0x00800000U);
    check(u64{0xbff0000000000000}, u64{0xbfeff00000000000});
    check(u64{0x0010000000000000}, u64{0x7fcff00000000000});
    check(u64{0x7fcfffffffffffff}, u64{0x0010000000000000});

    // At the next exponent, flush-to-zero changes the result and sets UFC.
    check(0x7e800000U, 0x007fc000U);
    check(0x7e800000U, 0U, 1U << 24, 8);
    check(0x80000000U, 0xff800000U, 0, 2);
    check(0x7f800001U, 0x7fc00001U, 0, 1);
}

TEST_CASE("JIT: Scalar and vector FRECPE match software reference across all buckets and edges",
          "[jit_recip_estimate]") {
    using namespace Dynarmic::FP;
    constexpr u32 FrecpeS = 0x5EA1D820;  // FRECPE S0, S1
    constexpr u32 FrecpeD = 0x5EE1D820;  // FRECPE D0, D1
    constexpr u32 Frecpe4S = 0x4EA1D820; // FRECPE V0.4S, V1.4S
    constexpr u32 Frecpe2D = 0x4EE1D820; // FRECPE V0.2D, V1.2D
    constexpr u32 FpcrFZ = 1u << 24;
    constexpr u32 FpcrDN = 1u << 25;

    const auto make_jit = [](RecipEnv& env, ExclusiveMonitor& monitor, u32 insn) {
        env.instruction = insn;
        A64::UserConfig config{};
        config.callbacks = &env;
        config.global_monitor = &monitor;
        config.enable_cycle_counting = false;
        auto jit = std::make_unique<A64::Jit>(config);
        env.jit = jit.get();
        return jit;
    };

    // Scalar 32-bit: all 256 mantissa buckets across normal exponents + all boundary/edge cases.
    {
        RecipEnv env;
        ExclusiveMonitor monitor{1};
        auto jit = make_jit(env, monitor, FrecpeS);
        for (const u32 exp : {1u, 2u, 127u, 251u, 252u}) {
            for (u32 m = 0; m < 256; ++m) {
                const u32 sign = (m & 1u) << 31;
                const u32 low = (m * 127u) & 0x7FFFu;
                const u32 in = sign | (exp << 23) | (m << 15) | low;
                FPSR ref_fpsr{0};
                const u32 expected = FPRecipEstimate<u32>(in, FPCR{0}, ref_fpsr);
                const auto [out, fpsr] = RunRecip(*jit, {in, 0}, 0);
                REQUIRE(static_cast<u32>(out[0]) == expected);
                REQUIRE(fpsr == (ref_fpsr.Value() & 0x9F));
            }
        }
        const std::array<u32, 12> edges32{
            0x0000'0000u, 0x8000'0000u, 0x0000'0001u, 0x807F'FFFFu, 0x7E80'0000u, 0xFEFF'FFFFu,
            0x7F00'0000u, 0x7F7F'FFFFu, 0x7F80'0000u, 0xFF80'0000u, 0x7FC1'2345u, 0x7F81'2345u,
        };
        for (const u32 fpcr : {0u, 0x0040'0000u, 0x0080'0000u, 0x00C0'0000u, FpcrFZ, FpcrDN}) {
            for (const u32 in : edges32) {
                FPSR ref_fpsr{0};
                const u32 expected = FPRecipEstimate<u32>(in, FPCR{fpcr}, ref_fpsr);
                const auto [out, fpsr] = RunRecip(*jit, {in, 0}, fpcr);
                CAPTURE(in, fpcr);
                CHECK(static_cast<u32>(out[0]) == expected);
                CHECK(fpsr == (ref_fpsr.Value() & 0x9F));
            }
        }
    }

    // Scalar 64-bit: all 256 mantissa buckets across normal exponents + all boundary/edge cases.
    {
        RecipEnv env;
        ExclusiveMonitor monitor{1};
        auto jit = make_jit(env, monitor, FrecpeD);
        for (const u64 exp : {1ull, 2ull, 1023ull, 2043ull, 2044ull}) {
            for (u64 m = 0; m < 256; ++m) {
                const u64 sign = (m & 1ull) << 63;
                const u64 low = (m * 0x123456789ull) & ((1ull << 44) - 1);
                const u64 in = sign | (exp << 52) | (m << 44) | low;
                FPSR ref_fpsr{0};
                const u64 expected = FPRecipEstimate<u64>(in, FPCR{0}, ref_fpsr);
                const auto [out, fpsr] = RunRecip(*jit, {in, 0}, 0);
                REQUIRE(out[0] == expected);
                REQUIRE(fpsr == (ref_fpsr.Value() & 0x9F));
            }
        }
        const std::array<u64, 12> edges64{
            0x0000'0000'0000'0000ull, 0x8000'0000'0000'0000ull, 0x0000'0000'0000'0001ull,
            0x800F'FFFF'FFFF'FFFFull, 0x7FD0'0000'0000'0000ull, 0xFFDF'FFFF'FFFF'FFFFull,
            0x7FE0'0000'0000'0000ull, 0x7FEF'FFFF'FFFF'FFFFull, 0x7FF0'0000'0000'0000ull,
            0xFFF0'0000'0000'0000ull, 0x7FF8'1234'5678'9ABCull, 0x7FF0'1234'5678'9ABCull,
        };
        for (const u32 fpcr : {0u, 0x0040'0000u, 0x0080'0000u, 0x00C0'0000u, FpcrFZ, FpcrDN}) {
            for (const u64 in : edges64) {
                FPSR ref_fpsr{0};
                const u64 expected = FPRecipEstimate<u64>(in, FPCR{fpcr}, ref_fpsr);
                const auto [out, fpsr] = RunRecip(*jit, {in, 0}, fpcr);
                CAPTURE(in, fpcr);
                CHECK(out[0] == expected);
                CHECK(fpsr == (ref_fpsr.Value() & 0x9F));
            }
        }
    }

    // Vector 4S: all 256 buckets in 4-lane packs + mixed normal/edge vectors.
    {
        RecipEnv env;
        ExclusiveMonitor monitor{1};
        auto jit = make_jit(env, monitor, Frecpe4S);
        const auto check4s = [&](std::array<u32, 4> lanes, u32 fpcr) {
            FPSR ref_fpsr{0};
            std::array<u32, 4> exp_lanes{};
            for (size_t i = 0; i < 4; ++i) {
                exp_lanes[i] = FPRecipEstimate<u32>(lanes[i], FPCR{fpcr}, ref_fpsr);
            }
            const A64::Vector in{u64{lanes[0]} | (u64{lanes[1]} << 32),
                                 u64{lanes[2]} | (u64{lanes[3]} << 32)};
            const A64::Vector expected{u64{exp_lanes[0]} | (u64{exp_lanes[1]} << 32),
                                       u64{exp_lanes[2]} | (u64{exp_lanes[3]} << 32)};
            const auto [out, fpsr] = RunRecip(*jit, in, fpcr);
            REQUIRE(out == expected);
            REQUIRE(fpsr == (ref_fpsr.Value() & 0x9F));
        };
        for (u32 m = 0; m < 256; m += 4) {
            check4s({(1u << 23) | (m << 15) | 0x123u,
                     0x8000'0000u | (127u << 23) | ((m + 1) << 15) | 0x7FFFu,
                     (252u << 23) | ((m + 2) << 15) | 0x4567u,
                     0x8000'0000u | (64u << 23) | ((m + 3) << 15)},
                    0);
        }
        // Mixed normal + edge lane in each of the 4 lane positions.
        check4s({0x7E80'0000u, 0x3F80'0000u, 0xBF80'0000u, 0x4000'0000u}, FpcrFZ);
        check4s({0x3F80'0000u, 0x0000'0000u, 0xBF80'0000u, 0x4000'0000u}, 0);
        check4s({0x3F80'0000u, 0xBF80'0000u, 0x7F81'2345u, 0x4000'0000u}, FpcrDN);
        check4s({0x3F80'0000u, 0xBF80'0000u, 0x4000'0000u, 0xFF80'0000u}, 0x00C0'0000u);
    }

    // Vector 2D: all 256 buckets in 2-lane packs + mixed normal/edge vectors.
    {
        RecipEnv env;
        ExclusiveMonitor monitor{1};
        auto jit = make_jit(env, monitor, Frecpe2D);
        const auto check2d = [&](A64::Vector lanes, u32 fpcr) {
            FPSR ref_fpsr{0};
            const A64::Vector expected{FPRecipEstimate<u64>(lanes[0], FPCR{fpcr}, ref_fpsr),
                                       FPRecipEstimate<u64>(lanes[1], FPCR{fpcr}, ref_fpsr)};
            const auto [out, fpsr] = RunRecip(*jit, lanes, fpcr);
            REQUIRE(out == expected);
            REQUIRE(fpsr == (ref_fpsr.Value() & 0x9F));
        };
        for (u64 m = 0; m < 256; m += 2) {
            check2d({(1ull << 52) | (m << 44) | 0x123456789ull,
                     0x8000'0000'0000'0000ull | (2044ull << 52) | ((m + 1) << 44) | 0xFEDCBA987ull},
                    0);
        }
        check2d({0x7FD0'0000'0000'0000ull, 0x3FF0'0000'0000'0000ull}, FpcrFZ);
        check2d({0x3FF0'0000'0000'0000ull, 0x8000'0000'0000'0000ull}, 0);
        check2d({0xBFF0'0000'0000'0000ull, 0x7FF0'1234'5678'9ABCull}, FpcrDN);
    }
}
