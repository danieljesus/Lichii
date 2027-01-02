// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/fp/fpsr.h"
#include "dynarmic/common/fp/op/FPRSqrtEstimate.h"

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

constexpr u64 RsqrtCodeStart = 0x1000;
constexpr u32 RsqrtSvc0 = 0xD4000001;

class RsqrtEnv final : public A64::UserCallbacks {
public:
    A64::Jit* jit = nullptr;
    u32 instruction = 0;

    std::optional<std::uint32_t> MemoryReadCode(u64 vaddr) override {
        return vaddr == RsqrtCodeStart ? instruction : RsqrtSvc0;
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

std::pair<A64::Vector, u32> RunRsqrt(A64::Jit& jit, A64::Vector input, u32 fpcr) {
    jit.SetVector(1, input);
    jit.SetVector(0, {0xAAAAAAAA'AAAAAAAAull, 0x55555555'55555555ull});
    jit.SetPC(RsqrtCodeStart);
    jit.SetFpcr(fpcr);
    jit.SetFpsr(0);
    jit.Run();
    return {jit.GetVector(0), jit.GetFpsr() & 0x9F};
}

} // Anonymous namespace

TEST_CASE("Reciprocal square root estimates select the correct table range",
          "[jit_rsqrt_estimate]") {
    using namespace Dynarmic::FP;
    const auto check = []<typename T>(T input, T expected, u32 raised = 0, u32 fpcr = 0) {
        CAPTURE(input, fpcr);
        FPSR status{0x10};
        CHECK(FPRSqrtEstimate(input, FPCR{fpcr}, status) == expected);
        CHECK(status.Value() == (0x10U | raised));
    };

    // Exercise both exponent parities at 1.0 and 2.0, then the normal range limits.
    check(u16{0x3c00}, u16{0x3bfc});
    check(u16{0x4000}, u16{0x39a4});
    check(u16{0x0400}, u16{0x57fc});
    check(u16{0x7bff}, u16{0x1c00});
    check(0x3f800000U, 0x3f7f8000U);
    check(0x40000000U, 0x3f348000U);
    check(0x00800000U, 0x5eff8000U);
    check(0x7f7fffffU, 0x1f800000U);
    check(u64{0x3ff0000000000000}, u64{0x3feff00000000000});
    check(u64{0x4000000000000000}, u64{0x3fe6900000000000});
    check(u64{0x0010000000000000}, u64{0x5fdff00000000000});
    check(u64{0x7fefffffffffffff}, u64{0x1ff0000000000000});

    check(0xbf800000U, 0x7fc00000U, 1);
    check(0x80000000U, 0xff800000U, 2);
    check(0x7f800000U, 0U);
    check(0x7f800001U, 0x7fc00001U, 1);
    check(0x7fc01234U, 0x7fc00000U, 0, 1U << 25);
}

TEST_CASE("JIT: Scalar and vector FRSQRTE match software reference across all buckets and edges",
          "[jit_rsqrt_estimate]") {
    using namespace Dynarmic::FP;
    constexpr u32 FrsqrteS = 0x7EA1D820;  // FRSQRTE S0, S1
    constexpr u32 FrsqrteD = 0x7EE1D820;  // FRSQRTE D0, D1
    constexpr u32 Frsqrte4S = 0x6EA1D820; // FRSQRTE V0.4S, V1.4S
    constexpr u32 Frsqrte2D = 0x6EE1D820; // FRSQRTE V0.2D, V1.2D
    constexpr u32 FpcrFZ = 1u << 24;
    constexpr u32 FpcrDN = 1u << 25;

    const auto make_jit = [](RsqrtEnv& env, ExclusiveMonitor& monitor, u32 insn) {
        env.instruction = insn;
        A64::UserConfig config{};
        config.callbacks = &env;
        config.global_monitor = &monitor;
        config.enable_cycle_counting = false;
        auto jit = std::make_unique<A64::Jit>(config);
        env.jit = jit.get();
        return jit;
    };

    // Scalar 32-bit: all 512 (exp_parity x mantissa) buckets + edge/negative/zero/NaN/Inf cases.
    {
        RsqrtEnv env;
        ExclusiveMonitor monitor{1};
        auto jit = make_jit(env, monitor, FrsqrteS);
        for (const u32 exp : {1u, 2u, 127u, 128u, 253u, 254u}) {
            for (u32 m = 0; m < 256; ++m) {
                const u32 low = (m * 113u) & 0x7FFFu;
                const u32 in = (exp << 23) | (m << 15) | low;
                FPSR ref_fpsr{0};
                const u32 expected = FPRSqrtEstimate<u32>(in, FPCR{0}, ref_fpsr);
                const auto [out, fpsr] = RunRsqrt(*jit, {in, 0}, 0);
                REQUIRE(static_cast<u32>(out[0]) == expected);
                REQUIRE(fpsr == (ref_fpsr.Value() & 0x9F));
            }
        }
        const std::array<u32, 12> edges32{
            0x0000'0000u, 0x8000'0000u, 0x0000'0001u, 0x007F'FFFFu, 0x8000'0001u, 0xBF80'0000u,
            0xFF7F'FFFFu, 0x7F80'0000u, 0xFF80'0000u, 0x7FC1'2345u, 0x7F81'2345u, 0xFFC1'2345u,
        };
        for (const u32 fpcr : {0u, FpcrFZ, FpcrDN, FpcrFZ | FpcrDN}) {
            for (const u32 in : edges32) {
                FPSR ref_fpsr{0};
                const u32 expected = FPRSqrtEstimate<u32>(in, FPCR{fpcr}, ref_fpsr);
                const auto [out, fpsr] = RunRsqrt(*jit, {in, 0}, fpcr);
                CAPTURE(in, fpcr);
                CHECK(static_cast<u32>(out[0]) == expected);
                CHECK(fpsr == (ref_fpsr.Value() & 0x9F));
            }
        }
    }

    // Scalar 64-bit: all 512 (exp_parity x mantissa) buckets + edge cases.
    {
        RsqrtEnv env;
        ExclusiveMonitor monitor{1};
        auto jit = make_jit(env, monitor, FrsqrteD);
        for (const u64 exp : {1ull, 2ull, 1023ull, 1024ull, 2045ull, 2046ull}) {
            for (u64 m = 0; m < 256; ++m) {
                const u64 low = (m * 0x123456789ull) & ((1ull << 44) - 1);
                const u64 in = (exp << 52) | (m << 44) | low;
                FPSR ref_fpsr{0};
                const u64 expected = FPRSqrtEstimate<u64>(in, FPCR{0}, ref_fpsr);
                const auto [out, fpsr] = RunRsqrt(*jit, {in, 0}, 0);
                REQUIRE(out[0] == expected);
                REQUIRE(fpsr == (ref_fpsr.Value() & 0x9F));
            }
        }
        const std::array<u64, 12> edges64{
            0x0000'0000'0000'0000ull, 0x8000'0000'0000'0000ull, 0x0000'0000'0000'0001ull,
            0x000F'FFFF'FFFF'FFFFull, 0x8000'0000'0000'0001ull, 0xBFF0'0000'0000'0000ull,
            0xFFEF'FFFF'FFFF'FFFFull, 0x7FF0'0000'0000'0000ull, 0xFFF0'0000'0000'0000ull,
            0x7FF8'1234'5678'9ABCull, 0x7FF0'1234'5678'9ABCull, 0xFFF8'1234'5678'9ABCull,
        };
        for (const u32 fpcr : {0u, FpcrFZ, FpcrDN, FpcrFZ | FpcrDN}) {
            for (const u64 in : edges64) {
                FPSR ref_fpsr{0};
                const u64 expected = FPRSqrtEstimate<u64>(in, FPCR{fpcr}, ref_fpsr);
                const auto [out, fpsr] = RunRsqrt(*jit, {in, 0}, fpcr);
                CAPTURE(in, fpcr);
                CHECK(out[0] == expected);
                CHECK(fpsr == (ref_fpsr.Value() & 0x9F));
            }
        }
    }

    // Vector 4S: all 512 buckets across odd & even exponents + mixed normal/edge lanes.
    {
        RsqrtEnv env;
        ExclusiveMonitor monitor{1};
        auto jit = make_jit(env, monitor, Frsqrte4S);
        const auto check4s = [&](std::array<u32, 4> lanes, u32 fpcr) {
            FPSR ref_fpsr{0};
            std::array<u32, 4> exp_lanes{};
            for (size_t i = 0; i < 4; ++i) {
                exp_lanes[i] = FPRSqrtEstimate<u32>(lanes[i], FPCR{fpcr}, ref_fpsr);
            }
            const A64::Vector in{u64{lanes[0]} | (u64{lanes[1]} << 32),
                                 u64{lanes[2]} | (u64{lanes[3]} << 32)};
            const A64::Vector expected{u64{exp_lanes[0]} | (u64{exp_lanes[1]} << 32),
                                       u64{exp_lanes[2]} | (u64{exp_lanes[3]} << 32)};
            const auto [out, fpsr] = RunRsqrt(*jit, in, fpcr);
            REQUIRE(out == expected);
            REQUIRE(fpsr == (ref_fpsr.Value() & 0x9F));
        };
        for (u32 m = 0; m < 256; m += 2) {
            check4s({(1u << 23) | (m << 15) | 0x123u,
                     (2u << 23) | (m << 15) | 0x7FFFu,
                     (253u << 23) | ((m + 1) << 15) | 0x4567u,
                     (254u << 23) | ((m + 1) << 15)},
                    0);
        }
        check4s({0xBF80'0000u, 0x3F80'0000u, 0x4000'0000u, 0x3F80'0000u}, 0);
        check4s({0x3F80'0000u, 0x0000'0000u, 0x4000'0000u, 0x3F80'0000u}, 0);
        check4s({0x3F80'0000u, 0x4000'0000u, 0x0000'0001u, 0x3F80'0000u}, FpcrFZ);
        check4s({0x3F80'0000u, 0x4000'0000u, 0x3F80'0000u, 0x7F81'2345u}, FpcrDN);
    }

    // Vector 2D: all 512 buckets across odd & even exponents + mixed normal/edge lanes.
    {
        RsqrtEnv env;
        ExclusiveMonitor monitor{1};
        auto jit = make_jit(env, monitor, Frsqrte2D);
        const auto check2d = [&](A64::Vector lanes, u32 fpcr) {
            FPSR ref_fpsr{0};
            const A64::Vector expected{FPRSqrtEstimate<u64>(lanes[0], FPCR{fpcr}, ref_fpsr),
                                       FPRSqrtEstimate<u64>(lanes[1], FPCR{fpcr}, ref_fpsr)};
            const auto [out, fpsr] = RunRsqrt(*jit, lanes, fpcr);
            REQUIRE(out == expected);
            REQUIRE(fpsr == (ref_fpsr.Value() & 0x9F));
        };
        for (u64 m = 0; m < 256; ++m) {
            check2d({(1ull << 52) | (m << 44) | 0x123456789ull,
                     (2046ull << 52) | (m << 44) | 0xFEDCBA987ull},
                    0);
        }
        check2d({0xBFF0'0000'0000'0000ull, 0x3FF0'0000'0000'0000ull}, 0);
        check2d({0x3FF0'0000'0000'0000ull, 0x0000'0000'0000'0001ull}, FpcrFZ);
        check2d({0x3FF0'0000'0000'0000ull, 0x7FF0'1234'5678'9ABCull}, FpcrDN);
    }
}
