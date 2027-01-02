// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Vector half-precision comparisons, fused multiply-add, negation, reciprocal estimates and steps
// against the software model the backends fall back to: result and FPSR for special values, random
// lanes and FPCR settings, in both the 64-bit and 128-bit forms.

#include <array>
#include <cstdint>
#include <optional>
#include <random>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/fp/fpsr.h"
#include "dynarmic/common/fp/op/FPCompare.h"
#include "dynarmic/common/fp/op/FPMulAdd.h"
#include "dynarmic/common/fp/op/FPRecipEstimate.h"
#include "dynarmic/common/fp/op/FPRecipStepFused.h"
#include "dynarmic/common/fp/op/FPRSqrtEstimate.h"
#include "dynarmic/common/fp/op/FPRSqrtStepFused.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

namespace {

using namespace Dynarmic;

constexpr u64 CodeStart = 0x1000;
constexpr u32 Svc0 = 0xD4000001;
constexpr u32 FpsrFlags = 0x0800'009F;

class VectorEnv final : public A64::UserCallbacks {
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

struct Result {
    A64::Vector v0;
    u32 fpsr;
};

class VectorRunner {
public:
    VectorRunner() {
        config.callbacks = &env;
        config.global_monitor = &monitor;
        config.enable_cycle_counting = false;
        config.fast_dispatch_table_bits = 8;
        jit.emplace(config);
        env.jit = &*jit;
    }

    Result Run(u32 instruction, A64::Vector a, A64::Vector b, A64::Vector c, u32 fpcr) {
        env.instruction = instruction;
        jit->InvalidateCacheRange(CodeStart, 4);
        std::array<A64::Vector, 32> vectors{};
        vectors[0] = c;
        vectors[1] = a;
        vectors[2] = b;
        vectors[3] = c;
        jit->SetVectors(vectors);
        jit->SetPC(CodeStart);
        jit->SetFpcr(fpcr);
        jit->SetFpsr(0);
        jit->Run();
        return {jit->GetVectors()[0], jit->GetFpsr() & FpsrFlags};
    }

private:
    VectorEnv env;
    ExclusiveMonitor monitor{1};
    A64::UserConfig config{};
    std::optional<A64::Jit> jit;
};

using Lanes = std::array<u16, 8>;

A64::Vector Pack(const Lanes& lanes) {
    const u64 lo = static_cast<u64>(lanes[0]) | (static_cast<u64>(lanes[1]) << 16) |
                   (static_cast<u64>(lanes[2]) << 32) | (static_cast<u64>(lanes[3]) << 48);
    const u64 hi = static_cast<u64>(lanes[4]) | (static_cast<u64>(lanes[5]) << 16) |
                   (static_cast<u64>(lanes[6]) << 32) | (static_cast<u64>(lanes[7]) << 48);
    return {lo, hi};
}

std::mt19937_64 rng{0x5ca1a7f16};

u64 Random() {
    return rng();
}

constexpr std::array<u16, 16> SpecialHalves{
    0x0000, 0x8000, 0x0001, 0x83FF, 0x03FF, 0x0400, 0x7BFF, 0xFBFF,
    0x7C00, 0xFC00, 0x7E00, 0x7D00, 0xFE01, 0x3C00, 0x3800, 0xBE00,
};

u16 RandomHalf() {
    const u64 r = Random();
    return (r & 3) == 0 ? SpecialHalves[(r >> 2) % SpecialHalves.size()]
                        : static_cast<u16>(r >> 8);
}

u32 RandomFpcr() {
    return static_cast<u32>(Random()) & 0x07C8'0000;
}

constexpr int RandomCases = 128;

template <typename Fn>
Result Expected(bool q, Fn fn, FP::FPCR fpcr) {
    FP::FPSR fpsr;
    Lanes lanes{};
    const size_t active = q ? 8 : 4;
    for (size_t i = 0; i < active; ++i) {
        lanes[i] = fn(i, fpsr);
    }
    return {Pack(lanes), fpsr.Value() & FpsrFlags};
}

struct Inputs {
    Lanes a{};
    Lanes b{};
    Lanes c{};
    u32 fpcr = 0;
};

void CheckComparisonAndFma(VectorRunner& runner, const Inputs& in) {
    const FP::FPCR fpcr{in.fpcr};
    const A64::Vector va = Pack(in.a);
    const A64::Vector vb = Pack(in.b);
    const A64::Vector vc = Pack(in.c);
    for (const bool q : {false, true}) {
        const u32 qbit = q ? 0x4000'0000u : 0;

        const Result equal = Expected(
            q,
            [&](size_t i, FP::FPSR& fpsr) -> u16 {
                return FP::FPCompareEQ(in.a[i], in.b[i], fpcr, fpsr) ? 0xFFFF : 0;
            },
            fpcr);
        Result result = runner.Run(0x0E40'2400 | qbit | (2u << 16) | (1u << 5), va, vb, vc, in.fpcr);
        REQUIRE(result.v0[0] == equal.v0[0]);
        REQUIRE(result.v0[1] == equal.v0[1]);
        REQUIRE(result.fpsr == equal.fpsr);

        const Result equal_zero = Expected(
            q,
            [&](size_t i, FP::FPSR& fpsr) -> u16 {
                return FP::FPCompareEQ(in.a[i], u16{0}, fpcr, fpsr) ? 0xFFFF : 0;
            },
            fpcr);
        result = runner.Run(0x0EF8'D800 | qbit | (1u << 5), va, vb, vc, in.fpcr);
        REQUIRE(result.v0[0] == equal_zero.v0[0]);
        REQUIRE(result.v0[1] == equal_zero.v0[1]);
        REQUIRE(result.fpsr == equal_zero.fpsr);

        const Result mla = Expected(
            q,
            [&](size_t i, FP::FPSR& fpsr) -> u16 {
                return FP::FPMulAdd<u16>(in.c[i], in.a[i], in.b[i], fpcr, fpsr);
            },
            fpcr);
        result = runner.Run(0x0E40'0C00 | qbit | (2u << 16) | (1u << 5), va, vb, vc, in.fpcr);
        REQUIRE(result.v0[0] == mla.v0[0]);
        REQUIRE(result.v0[1] == mla.v0[1]);
        REQUIRE(result.fpsr == mla.fpsr);

        const Result mls = Expected(
            q,
            [&](size_t i, FP::FPSR& fpsr) -> u16 {
                return FP::FPMulSub<u16>(in.c[i], in.a[i], in.b[i], fpcr, fpsr);
            },
            fpcr);
        result = runner.Run(0x0EC0'0C00 | qbit | (2u << 16) | (1u << 5), va, vb, vc, in.fpcr);
        REQUIRE(result.v0[0] == mls.v0[0]);
        REQUIRE(result.v0[1] == mls.v0[1]);
        REQUIRE(result.fpsr == mls.fpsr);
    }
}

void CheckEstimatesAndSteps(VectorRunner& runner, const Inputs& in) {
    const FP::FPCR fpcr{in.fpcr};
    const A64::Vector va = Pack(in.a);
    const A64::Vector vb = Pack(in.b);
    const A64::Vector vc = Pack(in.c);
    for (const bool q : {false, true}) {
        const u32 qbit = q ? 0x4000'0000u : 0;

        const Result recip = Expected(
            q,
            [&](size_t i, FP::FPSR& fpsr) -> u16 {
                return FP::FPRecipEstimate<u16>(in.a[i], fpcr, fpsr);
            },
            fpcr);
        Result result = runner.Run(0x0EF9'D800 | qbit | (1u << 5), va, vb, vc, in.fpcr);
        REQUIRE(result.v0[0] == recip.v0[0]);
        REQUIRE(result.v0[1] == recip.v0[1]);
        REQUIRE(result.fpsr == recip.fpsr);

        const Result recip_step = Expected(
            q,
            [&](size_t i, FP::FPSR& fpsr) -> u16 {
                return FP::FPRecipStepFused<u16>(in.a[i], in.b[i], fpcr, fpsr);
            },
            fpcr);
        result = runner.Run(0x0E40'3C00 | qbit | (2u << 16) | (1u << 5), va, vb, vc, in.fpcr);
        REQUIRE(result.v0[0] == recip_step.v0[0]);
        REQUIRE(result.v0[1] == recip_step.v0[1]);
        REQUIRE(result.fpsr == recip_step.fpsr);

        const Result rsqrt = Expected(
            q,
            [&](size_t i, FP::FPSR& fpsr) -> u16 {
                return FP::FPRSqrtEstimate<u16>(in.a[i], fpcr, fpsr);
            },
            fpcr);
        result = runner.Run(0x2EF9'D800 | qbit | (1u << 5), va, vb, vc, in.fpcr);
        REQUIRE(result.v0[0] == rsqrt.v0[0]);
        REQUIRE(result.v0[1] == rsqrt.v0[1]);
        REQUIRE(result.fpsr == rsqrt.fpsr);

        const Result rsqrt_step = Expected(
            q,
            [&](size_t i, FP::FPSR& fpsr) -> u16 {
                return FP::FPRSqrtStepFused<u16>(in.a[i], in.b[i], fpcr, fpsr);
            },
            fpcr);
        result = runner.Run(0x0EC0'3C00 | qbit | (2u << 16) | (1u << 5), va, vb, vc, in.fpcr);
        REQUIRE(result.v0[0] == rsqrt_step.v0[0]);
        REQUIRE(result.v0[1] == rsqrt_step.v0[1]);
        REQUIRE(result.fpsr == rsqrt_step.fpsr);
    }
}

} // Anonymous namespace

TEST_CASE("JIT: half-precision vector comparisons and multiply-add match the reference",
          "[jit][vector_fp16_ops][fp16]") {
    VectorRunner runner;
    constexpr int special_pairs = static_cast<int>(SpecialHalves.size() * SpecialHalves.size());
    for (int i = 0; i < special_pairs + RandomCases; ++i) {
        Inputs in;
        in.fpcr = RandomFpcr();
        if (i < special_pairs) {
            in.a.fill(SpecialHalves[i / SpecialHalves.size()]);
            in.b.fill(SpecialHalves[i % SpecialHalves.size()]);
            for (u16& lane : in.c) {
                lane = RandomHalf();
            }
        } else {
            for (size_t lane = 0; lane < in.a.size(); ++lane) {
                in.a[lane] = RandomHalf();
                in.b[lane] = RandomHalf();
                in.c[lane] = RandomHalf();
            }
        }
        INFO("a=0x" << std::hex << in.a[0] << " b=0x" << in.b[0] << " c=0x" << in.c[0]
                    << " fpcr=0x" << in.fpcr);
        CheckComparisonAndFma(runner, in);
    }
}

TEST_CASE("JIT: half-precision vector reciprocal estimates and steps match the reference",
          "[jit][vector_fp16_ops][fp16]") {
    VectorRunner runner;
    constexpr int special_pairs = static_cast<int>(SpecialHalves.size() * SpecialHalves.size());
    for (int i = 0; i < special_pairs + RandomCases; ++i) {
        Inputs in;
        in.fpcr = RandomFpcr();
        if (i < special_pairs) {
            in.a.fill(SpecialHalves[i / SpecialHalves.size()]);
            in.b.fill(SpecialHalves[i % SpecialHalves.size()]);
            for (u16& lane : in.c) {
                lane = RandomHalf();
            }
        } else {
            for (size_t lane = 0; lane < in.a.size(); ++lane) {
                in.a[lane] = RandomHalf();
                in.b[lane] = RandomHalf();
                in.c[lane] = RandomHalf();
            }
        }
        INFO("a=0x" << std::hex << in.a[0] << " b=0x" << in.b[0] << " fpcr=0x" << in.fpcr);
        CheckEstimatesAndSteps(runner, in);
    }
}
