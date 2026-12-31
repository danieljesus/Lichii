// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The x86-64 code generation options ArmDynarmic64 turns on (register allocation, zero-extends,
// address folding, block layout, host flags, host call/ret) must not change what guest code
// computes: every program runs with the options off and on and must end in the same state.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#if defined(__linux__) && defined(ARCHITECTURE_x86_64) && !defined(_M_ARM64EC)
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
extern char** environ;
#endif

#include "common/common_types.h"

// dynarmic's internal headers are written for dynarmic's own warning flags. This test pulls them
// into a target built with the project's -Werror=shadow, which they do not pass on GCC.
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#endif
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opcodes.h"
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

// Prefer the project's arch macro (covers MSVC _M_X64). Exclude ARM64EC, which also defines _M_X64.
#if defined(ARCHITECTURE_x86_64) && !defined(_M_ARM64EC)
#include "jit_codegen_test_env.h"

namespace {

using namespace Dynarmic;
using Vector = A64::Vector;

using JitTest::EnableCodegenOptions;
using JitTest::Svc0;

struct State {
    std::array<u64, 31> regs;
    std::array<Vector, 32> vecs;
    u64 sp;
    u64 pc;
    u32 nzcv;
    u32 fpsr;
    std::map<u64, u8> memory;
    bool operator==(const State&) const = default;
};

/// FPSR without the cumulative exception bits: host callbacks run under the guest's MXCSR and
/// can leave flags in it (a hash map insert sets IXC) with either setting.
State Capture(A64::Jit& jit, std::map<u64, u8> memory) {
    return State{jit.GetRegisters(), jit.GetVectors(), jit.GetSP(), jit.GetPC(), jit.GetPstate() & 0xF000'0000,
                 jit.GetFpsr() & ~u32{0x9F}, std::move(memory)};
}

class RandomBlockEnv final : public JitTest::BlockEnv {
public:
    bool MemoryWriteExclusive8(u64 vaddr, u8 value, u8) override { return Write(vaddr, value, 1); }
    bool MemoryWriteExclusive16(u64 vaddr, u16 value, u16) override { return Write(vaddr, value, 2); }
    bool MemoryWriteExclusive32(u64 vaddr, u32 value, u32) override { return Write(vaddr, value, 4); }
    bool MemoryWriteExclusive64(u64 vaddr, u64 value, u64) override { return Write(vaddr, value, 8); }
    bool MemoryWriteExclusive128(u64 vaddr, Vector value, Vector) override {
        MemoryWrite128(vaddr, value);
        return true;
    }

private:
    bool Write(u64 vaddr, u64 value, size_t size) {
        MemoryWrite(vaddr, value, size);
        return true;
    }
};

TEST_CASE("64-bit adds and subtracts preserve results and NZCV with constants",
          "[jit_codegen_options][arith_imm]") {
    constexpr u64 sign = u64{1} << 63;
    constexpr u64 operands[] = {0, 1, 127, 128, 4095, 4095 << 12, 0x7fff'ffff, 0x8000'0000,
                                0xffff'ffff'7fff'ffff, 0xffff'ffff'8000'0000, ~u64{0}};
    constexpr u64 inputs[] = {0, 1, sign - 1, sign, sign + 1, ~u64{0}};
    for (const bool options : {false, true}) {
        RandomBlockEnv env;
        ExclusiveMonitor monitor{1};
        A64::UserConfig cfg{};
        cfg.callbacks = &env;
        cfg.global_monitor = &monitor;
        cfg.enable_cycle_counting = false;
        if (options) {
            EnableCodegenOptions(cfg);
        }
        A64::Jit jit{cfg};
        env.jit = &jit;
        for (const bool sub : {false, true}) {
            for (const u64 rhs : operands) {
                env.code_start += 0x100;
                const u32 op = sub ? 0xf1000020U : 0xb1000020U;
                if (rhs <= 4095) {
                    // ADDS/SUBS X0, X1, #imm12
                    env.code = {op | (u32(rhs) << 10), Svc0};
                } else if (rhs == (4095 << 12)) {
                    env.code = {op | (1U << 22) | (4095U << 10), Svc0};
                } else {
                    // MOVZ/MOVK X2, then ADDS/SUBS X0, X1, X2 for wider constants.
                    env.code.clear();
                    for (u32 i = 0; i < 4; ++i) {
                        const u32 part = u32(rhs >> (16 * i)) & 0xffff;
                        const u32 mov = i == 0 ? 0xd2800002U : 0xf2800002U;
                        env.code.push_back(mov | (i << 21) | (part << 5));
                    }
                    env.code.push_back(sub ? 0xeb020020U : 0xab020020U);
                    env.code.push_back(Svc0);
                }
                for (const u64 lhs : inputs) {
                    CAPTURE(options, sub, lhs, rhs);
                    jit.SetPC(env.code_start);
                    jit.SetRegister(1, lhs);
                    jit.SetPstate(0xf0000000);
                    jit.Run();
                    const u64 result = sub ? lhs - rhs : lhs + rhs;
                    const bool carry = sub ? lhs >= rhs : result < lhs;
                    const u64 diff = lhs ^ rhs;
                    const bool overflow = ((sub ? diff : ~diff) & (lhs ^ result) & sign) != 0;
                    const u32 flags = (u32(result >> 63) << 3) | (u32(result == 0) << 2) |
                                      (u32(carry) << 1) | u32(overflow);
                    REQUIRE(jit.GetRegister(0) == result);
                    REQUIRE(jit.GetRegister(1) == lhs);
                    REQUIRE((jit.GetPstate() >> 28) == flags);
                }
            }
        }
    }
}

/// One A64 encoding class from the decoder table: fixed bits and the bits that may vary.
struct Encoding {
    u32 bits = 0;
    u32 mask = 0;
};

TEST_CASE("Single-precision arithmetic keeps unused lanes clear after scalar writes",
          "[jit_codegen_options][scalar_upper]") {
    for (const bool elide : {false, true}) {
        RandomBlockEnv env;
        ExclusiveMonitor monitor{1};
        A64::UserConfig cfg{};
        cfg.callbacks = &env;
        cfg.global_monitor = &monitor;
        cfg.enable_cycle_counting = false;
        EnableCodegenOptions(cfg);
        cfg.elide_redundant_zext = elide;
        A64::Jit jit{cfg};
        env.jit = &jit;
        constexpr u32 ops[] = {0x1e202800U, 0x1e203800U, 0x1e200800U, 0x1e201800U};
        for (size_t index = 0; index < 4; ++index) {
            const u32 op = ops[index];
            for (const bool clean_rhs : {false, true}) {
                env.code_start += 0x100;
                // FADD S0,S1,S1 and FADD S3,S2,S2. Use S3 or the original S2 as RHS.
                env.code = {0x1e212820U, 0x1e222843U, op | (clean_rhs ? 3U : 2U) << 16, Svc0};
                for (const bool dn : {false, true}) {
                    for (const bool nan : {false, true}) {
                        CAPTURE(elide, op, clean_rhs, dn, nan);
                        const u32 a = nan ? 0x7fc01234U : 0x3f800000U;
                        const u32 b = nan ? 0xff800123U : 0x3f800000U;
                        const Vector lhs{0xaaaaaaaa00000000ULL | a, ~u64{0}};
                        const Vector rhs{0xbbbbbbbb00000000ULL | b, ~u64{0}};
                        jit.SetPC(env.code_start);
                        jit.SetFpcr(u32(dn) << 25);
                        jit.SetFpsr(0);
                        jit.SetVector(1, lhs);
                        jit.SetVector(2, rhs);
                        jit.Run();
                        const u32 payload = dn ? 0x7fc00000U : (clean_rhs ? a : 0xffc00123U);
                        const u32 finite[] = {clean_rhs ? 0x40800000U : 0x40400000U,
                                              clean_rhs ? 0U : 0x3f800000U,
                                              clean_rhs ? 0x40800000U : 0x40000000U,
                                              clean_rhs ? 0x3f800000U : 0x40000000U};
                        CHECK(jit.GetVector(0)[0] == (nan ? payload : finite[index]));
                        CHECK(jit.GetVector(0)[1] == 0);
                        CHECK(jit.GetVector(1) == lhs);
                        CHECK(jit.GetVector(2) == rhs);
                        CHECK((jit.GetFpsr() & 1) == u32(nan));
                    }
                }
            }
        }
    }
}

std::vector<Encoding> TestableEncodings() {
    const std::vector<std::tuple<std::string, const char*>> list{
#define INST(fn, name, bitstring) {#fn, bitstring},
#include "dynarmic/frontend/A64/decoder/a64.inc"
#undef INST
    };
    // System instructions read or write host-side state; the translator asserts on some
    // encodings of the complex FP ops; the SM4 S-box needs the table in the low 2 GiB with
    // either setting.
    const std::vector<std::string> excluded{
        "UnallocatedEncoding", "SVC", "BRK", "MSR_reg", "MSR_imm", "MRS", "SYS",
        "FCADD_vec", "FCMLA_vec", "FCMLA_elt", "SM4E", "SM4EKEY",
    };
    std::vector<Encoding> result;
    for (const auto& [fn, bitstring] : list) {
        if (std::find(excluded.begin(), excluded.end(), fn) != excluded.end()) {
            continue;
        }
        Encoding encoding;
        for (size_t i = 0; i < 32; ++i) {
            const u32 bit = 1u << (31 - i);
            if (bitstring[i] == '0' || bitstring[i] == '1') {
                encoding.mask |= bit;
                encoding.bits |= bitstring[i] == '1' ? bit : 0;
            }
        }
        result.push_back(encoding);
    }
    return result;
}

TEST_CASE("Scalar square root and rounding ignore signaling NaNs outside lane zero",
          "[jit_codegen_options][scalar_nan]") {
    RandomBlockEnv env;
    ExclusiveMonitor monitor{1};
    A64::UserConfig cfg{};
    cfg.callbacks = &env;
    cfg.global_monitor = &monitor;
    cfg.enable_cycle_counting = false;
    A64::Jit jit{cfg};
    env.jit = &jit;
    for (const bool wide : {false, true}) {
        const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
        const u64 snan = wide ? 0x7ff0000000000001ULL : 0x7f800001ULL;
        const u64 quiet = wide ? 1ULL << 51 : 1ULL << 22;
        for (const bool round : {false, true}) {
            env.code_start += 0x100;
            // FSQRT or FRINTZ, S1,S0 or D1,D0.
            env.code = {(round ? 0x1e25c001U : 0x1e21c001U) | (u32(wide) << 22), Svc0};
            for (const bool low_nan : {false, true}) {
                for (const bool high_nan : {false, true}) {
                    CAPTURE(wide, round, low_nan, high_nan);
                    const u64 high = high_nan ? snan : 0;
                    const u64 low = (low_nan ? snan : one) | (wide ? 0 : high << 32);
                    jit.SetVector(0, Vector{low, high});
                    jit.SetVector(1, Vector{~u64{0}, ~u64{0}});
                    jit.SetPC(env.code_start);
                    jit.SetFpcr(0);
                    jit.SetFpsr(0);
                    jit.Run();
                    CHECK((jit.GetFpsr() & 1) == u32(low_nan));
                    CHECK(jit.GetVector(1)[0] == (low_nan ? (snan | quiet) : one));
                    CHECK(jit.GetVector(1)[1] == 0);
                    CHECK(jit.GetVector(0)[0] == low);
                    CHECK(jit.GetVector(0)[1] == high);
                }
            }
        }
    }
}

bool ShouldTest(u32 instruction, u64 pc, bool is_last) {
    const A64::LocationDescriptor location{pc, {}};
    IR::Block block{location};
    if (!A64::TranslateSingleInstruction(block, location, instruction) && !is_last) {
        return false;
    }
    return std::none_of(block.instructions.begin(), block.instructions.end(), [](const IR::Inst& inst) {
        switch (inst.GetOpcode()) {
        case IR::Opcode::A64ExceptionRaised:
        case IR::Opcode::A64CallSupervisor:
        case IR::Opcode::A64DataCacheOperationRaised:
        case IR::Opcode::A64InstructionCacheOperationRaised:
        case IR::Opcode::A64GetCNTPCT:
            return true;
        default:
            return false;
        }
    });
}

TEST_CASE("Integer selects after floating-point compares respect unordered inputs",
          "[jit_codegen_options][fp_integer_select]") {
    // Adjacent ARM conditions are inverses. Select the even condition, then invert for odd.
    const auto passes = [](u32 nzcv, u32 cond) {
        const bool n = nzcv & 8;
        const bool z = nzcv & 4;
        const bool c = nzcv & 2;
        const bool v = nzcv & 1;
        const bool tests[] = {z, c, n, v, c && !z, n == v, !z && (n == v)};
        return tests[cond / 2] != bool(cond & 1);
    };
    for (const bool reuse : {false, true}) {
        for (const bool overwrite : {false, true}) {
            RandomBlockEnv env;
            ExclusiveMonitor monitor{1};
            A64::UserConfig cfg{};
            cfg.callbacks = &env;
            cfg.global_monitor = &monitor;
            cfg.enable_cycle_counting = false;
            EnableCodegenOptions(cfg);
            cfg.reuse_host_flags = reuse;
            cfg.omit_block_frame = false;
            A64::Jit jit{cfg};
            env.jit = &jit;
            for (u32 wide : {0U, 1U}) {
                for (u32 signaling : {0U, 1U}) {
                    for (u32 cond = 0; cond < 14; ++cond) {
                        const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
                        const u64 sign = wide ? 1ULL << 63 : 1ULL << 31;
                        const u64 inf = wide ? 0x7ff0000000000000ULL : 0x7f800000ULL;
                        const u64 qnan = inf | (wide ? 1ULL << 51 : 1ULL << 22);
                        // FCMP(E) followed by CSET or CSEL. A second FCMP
                        // overwrites NZCV, or a CSET reads it again.
                        const u32 select = wide ? 0x9a830042U : 0x1a830042U;
                        const u32 set = wide ? 0x9a9f07e2U : 0x1a9f07e2U;
                        struct Pair {
                            u64 a, b;
                            u32 flags;
                        };
                        const Pair inputs[] = {
                            {one, one, 6},      {0, sign, 6},         {one, 0, 2},
                            {0, one, 8},        {one | sign, one, 8}, {inf, one, 2},
                            {inf | sign, 0, 8}, {inf, inf, 6},        {one, qnan, 3},
                            {qnan, one, 3},     {inf | 1, one, 3},    {one, inf | 1, 3},
                            {qnan, inf | 1, 3}};
                        for (const bool cset : {false, true}) {
                            env.code_start += 0x100;
                            env.code = {0x1e212000U | (wide << 22) | (signaling << 4),
                                        cset ? set | ((cond ^ 1U) << 12) : select | (cond << 12),
                                        overwrite ? 0x1e242080U : 0x9a9f17e5U, Svc0};
                            for (const auto [a, b, nzcv] : inputs) {
                                CAPTURE(reuse, overwrite, wide, signaling, cond, cset, a, b);
                                constexpr u64 yes = 0xdeadbeef01234567ULL;
                                constexpr u64 no = 0xcafebabe89abcdefULL;
                                jit.SetPC(env.code_start);
                                jit.SetPstate(0xf0000000);
                                jit.SetFpsr(0);
                                jit.SetRegister(2, yes);
                                jit.SetRegister(3, no);
                                jit.SetVector(0, Vector{a, ~u64{0}});
                                jit.SetVector(1, Vector{b, ~u64{0}});
                                jit.SetVector(4, Vector{0, 0});
                                jit.Run();
                                const bool pass = passes(nzcv, cond);
                                const u64 expected = cset ? u64(pass) : (pass ? yes : no);
                                REQUIRE(jit.GetRegister(2) == (wide ? expected : u32(expected)));
                                REQUIRE(jit.GetRegister(3) == no);
                                if (!overwrite) {
                                    REQUIRE(jit.GetRegister(5) == u64(nzcv == 6));
                                }
                                REQUIRE((jit.GetPstate() >> 28) == (overwrite ? 6U : nzcv));
                                const bool invalid =
                                    (signaling && nzcv == 3) || a == (inf | 1) || b == (inf | 1);
                                CHECK((jit.GetFpsr() & 1) == u32(invalid));
                                CHECK(jit.GetVector(0)[1] == ~u64{0});
                                CHECK(jit.GetVector(1)[1] == ~u64{0});
                            }
                        }
                    }
                }
            }
        }
    }
}

/// A branch back into the block would loop forever without a cycle counter.
bool BranchesIntoBlock(u32 inst, u64 pc, u64 start, u64 end) {
    const auto target = [&](u32 imm, int bits) {
        return pc + u64(s64(s32(imm << (32 - bits)) >> (32 - bits)) * 4);
    };
    u64 to;
    if ((inst & 0x7C00'0000) == 0x1400'0000) {
        to = target(inst & 0x03FF'FFFF, 26);
    } else if ((inst & 0xFF00'0010) == 0x5400'0000 || (inst & 0x7E00'0000) == 0x3400'0000) {
        to = target((inst >> 5) & 0x7FFFF, 19);
    } else if ((inst & 0x7E00'0000) == 0x3600'0000) {
        to = target((inst >> 5) & 0x3FFF, 14);
    } else {
        return false;
    }
    return to >= start && to <= end;
}

TEST_CASE("CSET reads arithmetic flags and preserves them for later consumers",
          "[jit_codegen_options][cset]") {
    for (const bool reuse : {false, true}) {
        RandomBlockEnv env;
        ExclusiveMonitor monitor{1};
        A64::UserConfig cfg{};
        cfg.callbacks = &env;
        cfg.global_monitor = &monitor;
        cfg.enable_cycle_counting = false;
        EnableCodegenOptions(cfg);
        cfg.reuse_host_flags = reuse;
        A64::Jit jit{cfg};
        env.jit = &jit;
        for (const bool wide : {false, true}) {
            const u64 mask = wide ? ~u64{0} : 0xffffffffULL;
            const u64 sign = (mask >> 1) + 1;
            const u64 values[] = {0, 1, sign - 1, sign, mask};
            for (const bool sub : {false, true}) {
                for (u32 cond = 0; cond < 14; ++cond) {
                    env.code_start += 0x100;
                    // ADDS/SUBS R2,R0,R1, CSET W3,cond, CSET X4,!cond, CSET X5,CS.
                    env.code = {0x2b010002U | (u32(wide) << 31) | (u32(sub) << 30),
                                0x1a9f07e3U | ((cond ^ 1U) << 12), 0x9a9f07e4U | (cond << 12),
                                0x9a9f37e5U, Svc0};
                    for (const u64 a : values) {
                        for (const u64 b : values) {
                            CAPTURE(reuse, wide, sub, cond, a, b);
                            const u64 result = (sub ? a - b : a + b) & mask;
                            const bool n = (result & sign) != 0;
                            const bool z = result == 0;
                            const bool c = sub ? a >= b : result < a;
                            const bool v = ((a ^ result) & (sub ? a ^ b : ~(a ^ b)) & sign) != 0;
                            const bool tests[] = {z, c, n, v, c && !z, n == v, !z && n == v};
                            const bool pass = tests[cond / 2] != bool(cond & 1);
                            jit.SetPC(env.code_start);
                            jit.SetPstate(0);
                            jit.SetRegister(0, a);
                            jit.SetRegister(1, b);
                            jit.SetRegister(3, ~u64{0});
                            jit.Run();
                            REQUIRE(jit.GetRegister(2) == result);
                            REQUIRE(jit.GetRegister(3) == u64(pass));
                            REQUIRE(jit.GetRegister(4) == u64(!pass));
                            REQUIRE(jit.GetRegister(5) == u64(c));
                            const u32 nzcv = (u32(n) << 3) | (u32(z) << 2) | (u32(c) << 1) | u32(v);
                            REQUIRE((jit.GetPstate() >> 28) == nzcv);
                        }
                    }
                }
            }
        }
    }
}

} // namespace

TEST_CASE("JIT compares 64-bit constants near the signed imm32 limits", "[jit_codegen_options][jit_cmp_imm]") {
    RandomBlockEnv env;
    ExclusiveMonitor monitor{1};
    A64::UserConfig config{};
    config.callbacks = &env;
    config.global_monitor = &monitor;
    config.enable_cycle_counting = false;
    A64::Jit jit{config};
    env.jit = &jit;

    // MOV X1, #rhs followed by CMP X0, X1. The two outer values cannot be sign-extended from imm32.
    struct Compare {
        u32 mov;
        u64 rhs;
    };
    constexpr Compare cases[]{
        {0x92B00001, 0xFFFF'FFFF'7FFF'FFFF},
        {0xB26183E1, 0xFFFF'FFFF'8000'0000},
        {0xB2407BE1, 0x7FFF'FFFF},
        {0xD2B00001, 0x8000'0000},
    };
    for (const auto& [mov, rhs] : cases) {
        env.code = {mov, 0xEB01001F};
        for (const u64 lhs : {rhs - 1, rhs, rhs + 1, u64{0}}) {
            CAPTURE(lhs, rhs);
            jit.SetPC(env.code_start);
            jit.SetRegister(0, lhs);
            jit.Run();
            const u64 result = lhs - rhs;
            const u32 overflow = u32(((lhs ^ rhs) & (lhs ^ result)) >> 63);
            const u32 nzcv = (u32(result >> 63) << 31) | (u32(lhs == rhs) << 30) |
                             (u32(lhs >= rhs) << 29) | (overflow << 28);
            REQUIRE((jit.GetPstate() & 0xF000'0000) == nzcv);
        }
        env.code_start += 16;
    }
}

// Codegen options under test are x64-only (see A64::UserConfig). On arm64 the backend also
// UNREACHABLE()s some encodings the random fuzzer hits (e.g. FPHalfToFixedS64), so gate like
// the fastmem case below rather than Apple-only.
TEST_CASE("JIT codegen options: random blocks", "[jit_codegen_options]") {
    const std::vector<Encoding> encodings = TestableEncodings();
    std::mt19937_64 rng{150};
    const auto rand = [&rng](u64 min, u64 max) { return std::uniform_int_distribution<u64>{min, max}(rng); };

    std::array<RandomBlockEnv, 2> envs;
    std::array<std::optional<ExclusiveMonitor>, 2> monitors;
    std::array<std::optional<A64::Jit>, 2> jits;
    for (size_t i = 0; i < 2; ++i) {
        A64::UserConfig config{};
        config.callbacks = &envs[i];
        config.global_monitor = &monitors[i].emplace(1);
        config.enable_cycle_counting = false;
        if (i == 1) {
            EnableCodegenOptions(config);
        }
        jits[i].emplace(config);
        envs[i].jit = &*jits[i];
    }

    for (size_t iteration = 0; iteration < 1000; ++iteration) {
        std::array<u64, 31> regs;
        std::array<Vector, 32> vecs;
        std::generate(regs.begin(), regs.end(), [&] { return rand(0, ~u64{0}); });
        std::generate(vecs.begin(), vecs.end(), [&] { return Vector{rand(0, ~u64{0}), rand(0, ~u64{0})}; });
        const u64 start = rand(0, 0x10'0000'0000) * 4;
        const size_t count = rand(1, 40);
        std::vector<u32> code(count);
        for (size_t j = 0; j < count; ++j) {
            const u64 pc = start + j * 4;
            do {
                const Encoding& encoding = encodings[rand(0, encodings.size() - 1)];
                code[j] = encoding.bits | (u32(rand(0, ~u32{0})) & ~encoding.mask);
            } while (!ShouldTest(code[j], pc, j == count - 1) || BranchesIntoBlock(code[j], pc, start, start + count * 4));
        }
        const u64 sp = rand(0x30'0000'0000, 0x40'0000'0000) * 4;
        const u32 pstate = u32(rand(0, 0xF)) << 28;
        // AHP, DN, FZ, RMode and FZ16.
        const u32 fpcr = u32(rand(0, ~u32{0})) & 0x07C8'0000;

        std::array<State, 2> states;
        for (size_t i = 0; i < 2; ++i) {
            auto& jit = *jits[i];
            envs[i].code = code;
            envs[i].code_start = start;
            envs[i].memory.clear();
            jit.ClearCache();
            jit.SetRegisters(regs);
            jit.SetVectors(vecs);
            jit.SetSP(sp);
            jit.SetPC(start);
            jit.SetPstate(pstate);
            jit.SetFpcr(fpcr);
            jit.SetFpsr(0);
            jit.Run();
            states[i] = Capture(jit, envs[i].memory);
        }
        INFO("iteration " << iteration << ", " << count << " instructions at 0x" << std::hex << start);
        for (const u32 inst : code) {
            INFO("0x" << std::hex << inst);
        }
        REQUIRE(states[0] == states[1]);
    }
}

TEST_CASE("Floating-point selects preserve scalar bits and observable NZCV",
          "[jit_codegen_options][fp_select]") {
    // Adjacent ARM conditions are inverses. Select the even condition, then invert for odd.
    const auto passes = [](u32 nzcv, u32 cond) {
        const bool n = nzcv & 8;
        const bool z = nzcv & 4;
        const bool c = nzcv & 2;
        const bool v = nzcv & 1;
        const bool tests[] = {z, c, n, v, c && !z, n == v, !z && (n == v)};
        return tests[cond / 2] != bool(cond & 1);
    };
    for (const bool reuse : {false, true}) {
        for (const bool overwrite : {false, true}) {
            RandomBlockEnv env;
            ExclusiveMonitor monitor{1};
            A64::UserConfig cfg{};
            cfg.callbacks = &env;
            cfg.global_monitor = &monitor;
            cfg.enable_cycle_counting = false;
            EnableCodegenOptions(cfg);
            cfg.reuse_host_flags = reuse;
            cfg.omit_block_frame = false;
            A64::Jit jit{cfg};
            env.jit = &jit;
            for (u32 wide : {0U, 1U}) {
                for (u32 signaling : {0U, 1U}) {
                    for (u32 cond = 0; cond < 14; ++cond) {
                        const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
                        const u64 sign = wide ? 1ULL << 63 : 1ULL << 31;
                        const u64 inf = wide ? 0x7ff0000000000000ULL : 0x7f800000ULL;
                        const u64 qnan = inf | (wide ? 1ULL << 51 : 1ULL << 22);
                        env.code_start += 0x100;
                        // FCMP(E) V0,V1 and FCSEL V2,V2,V3 (S or D). A second
                        // compare overwrites NZCV, or CSET reads the original flags.
                        env.code = {0x1e212000U | (wide << 22) | (signaling << 4),
                                    0x1e230c42U | (wide << 22) | (cond << 12),
                                    overwrite ? 0x1e242080U : 0x9a9f17e2U, Svc0};
                        struct Pair {
                            u64 a, b;
                            u32 flags;
                        };
                        const Pair inputs[] = {
                            {one, one, 6},      {0, sign, 6},         {one, 0, 2},
                            {0, one, 8},        {one | sign, one, 8}, {inf, one, 2},
                            {inf | sign, 0, 8}, {inf, inf, 6},        {one, qnan, 3},
                            {qnan, one, 3},     {inf | 1, one, 3},    {one, inf | 1, 3},
                            {qnan, inf | 1, 3}};
                        for (const auto [a, b, nzcv] : inputs) {
                            CAPTURE(reuse, overwrite, wide, signaling, cond, a, b, nzcv);
                            jit.SetPC(env.code_start);
                            jit.SetPstate(0xf0000000);
                            jit.SetFpsr(0);
                            jit.SetRegister(2, 3);
                            jit.SetVector(0, Vector{a, ~u64{0}});
                            jit.SetVector(1, Vector{b, ~u64{0}});
                            const u64 payload = qnan | 0x1234;
                            jit.SetVector(2, Vector{payload, ~u64{0}});
                            jit.SetVector(3, Vector{sign, ~u64{0}});
                            jit.SetVector(4, Vector{0, 0});
                            jit.Run();
                            const u64 expected = passes(nzcv, cond) ? payload : sign;
                            REQUIRE(jit.GetVector(2)[0] == expected);
                            REQUIRE(jit.GetVector(2)[1] == 0);
                            REQUIRE(jit.GetVector(3)[0] == sign);
                            if (!overwrite) {
                                REQUIRE(jit.GetRegister(2) == u64(nzcv == 6));
                            }
                            REQUIRE((jit.GetPstate() >> 28) == (overwrite ? 6U : nzcv));
                            REQUIRE(jit.GetVector(0)[0] == a);
                            REQUIRE(jit.GetVector(1)[0] == b);
                            const bool invalid =
                                (signaling && nzcv == 3) || a == (inf | 1) || b == (inf | 1);
                            CHECK((jit.GetFpsr() & 1) == u32(invalid));
                            CHECK(jit.GetVector(0)[1] == ~u64{0});
                            CHECK(jit.GetVector(1)[1] == ~u64{0});
                        }
                    }
                }
            }
        }
    }
}
#endif

#if defined(ARCHITECTURE_x86_64) && !defined(_M_ARM64EC)
TEST_CASE("Vector floating-point comparisons respect flush-to-zero and NaNs",
          "[jit_codegen_options][vector_compare]") {
    RandomBlockEnv env;
    ExclusiveMonitor monitor{1};
    A64::UserConfig cfg{};
    cfg.callbacks = &env;
    cfg.global_monitor = &monitor;
    cfg.enable_cycle_counting = false;
    A64::Jit jit{cfg};
    env.jit = &jit;

    // FCMEQ, FCMGT and FCMGE Vd, V1, V2 in 2S, 4S and 2D forms.
    constexpr u32 ops[] = {0x0e20e400U, 0x2ea0e400U, 0x2e20e400U};
    for (const u32 shape : {0U, 0x40000000U, 0x40400000U}) {
        const bool wide = shape == 0x40400000U;
        const u64 sign = wide ? 1ULL << 63 : 1ULL << 31;
        const u64 one = wide ? 0x3ff0000000000000ULL : 0x3f800000ULL;
        const u64 snan = wide ? 0x7ff0000000000001ULL : 0x7f800001ULL;
        const u64 qnan = snan | (wide ? 1ULL << 51 : 1ULL << 22);
        const auto lanes = [=](u64 a, u64 b) -> Vector {
            if (wide) {
                return {a, b};
            }
            return {a | (b << 32), shape == 0 ? 0 : b | (a << 32)};
        };
        for (u32 op = 0; op < 3; ++op) {
            for (const u32 dest : {0U, 1U, 2U}) {
                env.code_start += 0x100;
                env.code = {ops[op] | shape | 0x20020U | dest, Svc0};
                for (const bool flush : {false, true}) {
                    CAPTURE(shape, op, dest, flush);
                    const auto check = [&](Vector a, Vector b, bool first, bool second, bool invalid) {
                        jit.SetPC(env.code_start);
                        jit.SetFpcr(u32(flush) << 24);
                        jit.SetFpsr(0x10);
                        jit.SetVector(0, Vector{~u64{0}, ~u64{0}});
                        jit.SetVector(1, a);
                        jit.SetVector(2, b);
                        jit.Run();
                        const u64 mask = wide ? ~u64{0} : 0xffffffffULL;
                        CHECK(jit.GetVector(dest) == lanes(first ? mask : 0, second ? mask : 0));
                        CHECK((jit.GetFpsr() & 0x11) == (0x10U | u32(invalid)));
                        if (dest != 1) {
                            CHECK(jit.GetVector(1) == a);
                        }
                        if (dest != 2) {
                            CHECK(jit.GetVector(2) == b);
                        }
                    };
                    // Positive and negative subnormals compared with signed zeros.
                    check(lanes(1, sign | 1), lanes(sign, 0), op == 0 ? flush : op == 2 || !flush,
                          op != 1 && flush, false);
                    check(lanes(one, sign), lanes(sign | one, 0), op != 0, op != 1, false);
                    check(lanes(qnan, one), lanes(one, qnan), false, false, op != 0);
                    check(lanes(one, snan), lanes(one, one), op != 1, false, true);
                }
            }
        }
    }
}
#endif

#if defined(__linux__) && defined(ARCHITECTURE_x86_64) && !defined(_M_ARM64EC)

namespace {

constexpr const char* FaultTestName = "JIT codegen options: fastmem faults";
constexpr const char* FaultChildVariable = "LICHII_JIT_FAULT_TEST_CHILD";

constexpr u32 LdrX(u32 rt, u32 rn, u32 imm) { return 0xF9400000 | (imm / 8) << 10 | rn << 5 | rt; }
constexpr u32 LdrW(u32 rt, u32 rn, u32 imm) { return 0xB9400000 | (imm / 4) << 10 | rn << 5 | rt; }
constexpr u32 LdrhW(u32 rt, u32 rn, u32 imm) { return 0x79400000 | (imm / 2) << 10 | rn << 5 | rt; }
constexpr u32 LdrbW(u32 rt, u32 rn, u32 imm) { return 0x39400000 | imm << 10 | rn << 5 | rt; }
constexpr u32 LdurX(u32 rt, u32 rn, s32 imm) { return 0xF8400000 | (u32(imm) & 0x1FF) << 12 | rn << 5 | rt; }
constexpr u32 StrX(u32 rt, u32 rn, u32 imm) { return 0xF9000000 | (imm / 8) << 10 | rn << 5 | rt; }
constexpr u32 StrhW(u32 rt, u32 rn, u32 imm) { return 0x79000000 | (imm / 2) << 10 | rn << 5 | rt; }
constexpr u32 StrbW(u32 rt, u32 rn, u32 imm) { return 0x39000000 | imm << 10 | rn << 5 | rt; }
constexpr u32 AddImm(u32 rd, u32 rn, u32 imm) { return 0x91000000 | imm << 10 | rn << 5 | rd; }
constexpr u32 AddReg(u32 rd, u32 rn, u32 rm) { return 0x8B000000 | rm << 16 | rn << 5 | rd; }

/// Unchecked 64-bit fastmem over a small arena whose page at FaultPage is inaccessible: accesses
/// there fault and take the callbacks, which keep that page's bytes on the side.
class FastmemFaultEnv final : public A64::UserCallbacks {
public:
    static constexpr u64 ArenaSize = 0x10000;
    static constexpr u64 FaultPage = 0x3000;

    A64::Jit* jit = nullptr;
    std::vector<u32> code;
    u8* arena = nullptr;
    std::map<u64, u8> fault_page;

    FastmemFaultEnv() {
        void* const map = mmap(nullptr, ArenaSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        REQUIRE(map != MAP_FAILED);
        arena = static_cast<u8*>(map);
        REQUIRE(mprotect(arena + FaultPage, 0x1000, PROT_NONE) == 0);
        Reset();
    }
    ~FastmemFaultEnv() override {
        munmap(arena, ArenaSize);
    }

    void Reset() {
        for (u64 i = 0; i < ArenaSize; ++i) {
            if (i - FaultPage >= 0x1000) {
                arena[i] = u8(i * 13 + 5);
            }
        }
        fault_page.clear();
    }

    std::optional<std::uint32_t> MemoryReadCode(u64 vaddr) override {
        return vaddr / 4 < code.size() ? code[vaddr / 4] : Svc0;
    }
    u64 MemoryRead(u64 vaddr, size_t size) override {
        u64 value = 0;
        for (size_t i = 0; i < size; ++i) {
            value |= u64(Read8(vaddr + i)) << (8 * i);
        }
        return value;
    }
    Vector MemoryRead128(u64 vaddr) override {
        return {MemoryRead(vaddr, 8), MemoryRead(vaddr + 8, 8)};
    }
    void MemoryWrite(u64 vaddr, u64 value, size_t size) override {
        for (size_t i = 0; i < size; ++i) {
            Write8(vaddr + i, u8(value >> (8 * i)));
        }
    }
    void MemoryWrite128(u64 vaddr, Vector value) override {
        MemoryWrite(vaddr, value[0], 8);
        MemoryWrite(vaddr + 8, value[1], 8);
    }
    void CallSVC(std::uint32_t) override { jit->HaltExecution(); }
    void ExceptionRaised(u64, A64::Exception) override {}
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return 0; }
    u64 GetCNTPCT() override { return 0; }

private:
    u8 Read8(u64 vaddr) {
        if (vaddr - FaultPage < 0x1000) {
            const auto it = fault_page.find(vaddr);
            return it != fault_page.end() ? it->second : u8(vaddr * 7 + 1);
        }
        REQUIRE(vaddr < ArenaSize);
        return arena[vaddr];
    }
    void Write8(u64 vaddr, u8 value) {
        if (vaddr - FaultPage < 0x1000) {
            fault_page[vaddr] = value;
            return;
        }
        REQUIRE(vaddr < ArenaSize);
        arena[vaddr] = value;
    }
};

std::vector<State> RunFastmemProgram(bool options, bool recompile = true) {
    FastmemFaultEnv env;
    // X0 = 0x2800 and X8 = 0x2900, set before the run so the addresses stay base + immediate:
    // accesses at +0x800 and beyond fault, and X0 is used again after accesses whose fault path
    // moves it by the displacement and back.
    env.code = {
        LdrX(1, 0, 0x10),   LdrX(2, 0, 0x800),  AddImm(11, 0, 3),   LdrbW(3, 0, 0x801),
        LdrhW(4, 0, 0x7FE), LdrW(5, 0, 0x900),  LdurX(10, 0, -8),   StrX(6, 0, 0x808),
        StrbW(7, 0, 0xF),   StrX(8, 8, 0x700),  StrhW(8, 8, 0x702), AddReg(12, 8, 11),
        LdrX(0, 0, 0x810),  Svc0,
    };

    A64::UserConfig::Counters counters{};
    A64::UserConfig config{};
    config.callbacks = &env;
    config.counters = &counters;
    config.enable_cycle_counting = false;
    config.fastmem_pointer = reinterpret_cast<uintptr_t>(env.arena);
    config.fastmem_address_space_bits = 64;
    config.silently_mirror_fastmem = false;
    config.recompile_on_fastmem_failure = recompile;
    if (options) {
        EnableCodegenOptions(config);
    }
    A64::Jit jit{config};
    env.jit = &jit;

    std::vector<State> states;
    for (u64 run = 0; run < 2; ++run) {
        env.Reset();
        for (size_t i = 0; i < 31; ++i) {
            jit.SetRegister(i, 0x1111'0000'0000'0000 * (i % 3) + i * 0x101);
        }
        jit.SetRegister(0, 0x2800);
        jit.SetRegister(8, 0x2900);
        jit.SetSP(0x8000);
        jit.SetPC(0);
        jit.Run();
        REQUIRE(counters.fastmem_faults == (recompile ? 7 : 7 * (run + 1)));
        REQUIRE(counters.fastmem_recompiles == (recompile ? 7 : 0));
        std::map<u64, u8> memory = env.fault_page;
        for (u64 i = 0x2000; i < 0x3000; ++i) {
            memory[i] = env.arena[i];
        }
        states.push_back(Capture(jit, std::move(memory)));
    }
    return states;
}

void CheckSharedFastmemCounters() {
    FastmemFaultEnv first;
    FastmemFaultEnv second;
    first.code = second.code = {LdrX(1, 0, 0), Svc0};
    A64::UserConfig::Counters first_counters{};
    A64::UserConfig::Counters second_counters{};
    A64::UserConfig config{};
    EnableCodegenOptions(config);
    config.enable_cycle_counting = false;
    config.fastmem_pointer = reinterpret_cast<uintptr_t>(first.arena);
    config.fastmem_address_space_bits = 64;
    config.silently_mirror_fastmem = false;
    config.recompile_on_fastmem_failure = false;
    config.shared_code_cache = A64::MakeSharedCodeCache();
    config.callbacks = &first;
    config.counters = &first_counters;
    A64::Jit first_jit{config};
    first.jit = &first_jit;
    config.callbacks = &second;
    config.counters = &second_counters;
    A64::Jit second_jit{config};
    second.jit = &second_jit;

    second_jit.SetRegister(0, FastmemFaultEnv::FaultPage);
    second_jit.Step();
    REQUIRE(first_counters.fastmem_faults == 0);
    REQUIRE(second_counters.fastmem_faults == 1);
    second_jit.SetPC(0);
    second_jit.Run();
    REQUIRE(first_counters.fastmem_faults == 0);
    REQUIRE(second_counters.fastmem_faults == 2);
    first_jit.SetRegister(0, FastmemFaultEnv::FaultPage);
    first_jit.Run();
    REQUIRE(first_counters.fastmem_faults == 1);
    REQUIRE(second_counters.fastmem_faults == 2);
    REQUIRE(first_counters.fastmem_recompiles == 0);
    REQUIRE(second_counters.fastmem_recompiles == 0);
}

/// Random scalar FP and vector loads and stores around the inaccessible page, mixed with
/// instructions that move the values between register files.
void CheckFPMemoryFaults() {
    std::mt19937_64 rng{833};
    const auto rand = [&rng](u32 max) { return u32(rng() % max); };
    const auto instruction = [&rand]() -> u32 {
        const u32 rt = rand(8);
        const u32 rt2 = (rt + 1 + rand(7)) % 8;
        const u32 rn = rand(6) << 5;
        const u32 pair = rand(128) << 15 | rt2 << 10 | rn | rt;
        const u32 single = rand(32) << 10 | rn | rt;
        const u32 rm = rand(8) << 16;
        const u32 regs = rm | rand(8) << 5 | rt;
        switch (rand(16)) {
        case 0: return 0xBD400000 | single; // ldr s
        case 1: return 0xBD000000 | single; // str s
        case 2: return 0xFD400000 | single; // ldr d
        case 3: return 0xFD000000 | single; // str d
        case 4: return 0x2D400000 | pair;   // ldp s
        case 5: return 0x2D000000 | pair;   // stp s
        case 6: return 0x6D400000 | pair;   // ldp d
        case 7: return 0x6D000000 | pair;   // stp d
        case 8: return 0x3DC00000 | single; // ldr q
        case 9: return 0x3D800000 | single; // str q
        case 10: return 0x0EA08400 | regs;  // add v.2s
        case 11: return 0x4EE08400 | regs;  // add v.2d
        case 12: { // fmov w, s
            const u32 source = rand(8) << 5;
            return 0x1E260000 | source | (8 + rand(8));
        }
        case 13: return 0x9E670000 | (8 + rand(8)) << 5 | rt;      // fmov d, x
        case 14: { // ldr x
            const u32 offset = rand(32) << 10;
            return 0xF9400000 | offset | rn | (8 + rand(8));
        }
        default: { // str x
            const u32 offset = rand(32) << 10;
            return 0xF9000000 | offset | rn | (8 + rand(8));
        }
        }
    };
    for (size_t iteration = 0; iteration < 200; ++iteration) {
        std::vector<u32> code(1 + rand(40));
        std::generate(code.begin(), code.end(), instruction);
        code.push_back(Svc0);
        std::array<u64, 31> regs;
        std::array<Vector, 32> vecs;
        std::generate(regs.begin(), regs.end(), [&rng] { return rng(); });
        std::generate(vecs.begin(), vecs.end(), [&rng] { return Vector{rng(), rng()}; });
        for (size_t i = 0; i < 6; ++i) {
            regs[i] = 0x2800 + rand(0x1000);
        }
        std::optional<State> expected;
        for (const auto& [options, recompile] : {std::pair{false, true}, {true, true}, {true, false}}) {
            FastmemFaultEnv env;
            env.code = code;
            A64::UserConfig config{};
            config.callbacks = &env;
            config.enable_cycle_counting = false;
            config.fastmem_pointer = reinterpret_cast<uintptr_t>(env.arena);
            config.fastmem_address_space_bits = 64;
            config.silently_mirror_fastmem = false;
            config.recompile_on_fastmem_failure = recompile;
            config.code_cache_size = 16 * 1024 * 1024;
            if (options) {
                EnableCodegenOptions(config);
            }
            A64::Jit jit{config};
            env.jit = &jit;
            jit.SetRegisters(regs);
            jit.SetVectors(vecs);
            jit.SetSP(0x8000);
            jit.SetPC(0);
            jit.Run();
            std::map<u64, u8> memory = env.fault_page;
            for (u64 i = 0x2000; i < 0x5000; ++i) {
                if (i - FastmemFaultEnv::FaultPage >= 0x1000) {
                    memory[i] = env.arena[i];
                }
            }
            State state = Capture(jit, std::move(memory));
            if (!expected) {
                expected = std::move(state);
            } else {
                CAPTURE(iteration, recompile);
                REQUIRE(state == *expected);
            }
        }
    }
}

} // namespace

TEST_CASE(FaultTestName, "[jit_codegen_options]") {
    if (!std::getenv(FaultChildVariable)) {
        // dynarmic installs its fault handler once per process, and Catch replaces the process's
        // SIGSEGV handler around each test case: run this one in a fresh process.
        char* argv[] = {const_cast<char*>("/proc/self/exe"), const_cast<char*>(FaultTestName), nullptr};
        REQUIRE(setenv(FaultChildVariable, "1", 1) == 0);
        pid_t pid{};
        const int spawned = posix_spawn(&pid, "/proc/self/exe", nullptr, nullptr, argv, environ);
        unsetenv(FaultChildVariable);
        REQUIRE(spawned == 0);
        int status = 0;
        REQUIRE(waitpid(pid, &status, 0) == pid);
        REQUIRE(WIFEXITED(status));
        REQUIRE(WEXITSTATUS(status) == 0);
        return;
    }
    const auto off = RunFastmemProgram(false);
    const auto on = RunFastmemProgram(true);
    const auto no_recompile = RunFastmemProgram(true, false);
    REQUIRE(off[0] == off[1]);
    REQUIRE(on[0] == off[0]);
    REQUIRE(on[1] == off[1]);
    REQUIRE(no_recompile == on);
    CheckSharedFastmemCounters();
    CheckFPMemoryFaults();

    {
        const std::vector<u32> fp_fault_prog{
            0x5E0C0486U, // dup s6, v4.s[1]
            0xBD000006U, // str s6, [x0]
            0x5E180487U, // dup d7, v4.d[1]
            0xFD000407U, // str d7, [x0, #8]
            0xBD400008U, // ldr s8, [x0]
            0xFD400409U, // ldr d9, [x0, #8]
            0x1E2828CAU, // fadd s10, s6, s8
            0xBD00100AU, // str s10, [x0, #16]
            0xB4000041U, // cbz x1, +8
            0xFD000C09U, // str d9, [x0, #24]
            Svc0,
        };
        const auto run_opt = [&](bool on, bool recompile) -> State {
            FastmemFaultEnv env;
            env.code = fp_fault_prog;
            A64::UserConfig cfg{};
            cfg.callbacks = &env;
            cfg.enable_cycle_counting = false;
            cfg.fastmem_pointer = reinterpret_cast<uintptr_t>(env.arena);
            cfg.fastmem_address_space_bits = 64;
            cfg.silently_mirror_fastmem = false;
            cfg.recompile_on_fastmem_failure = recompile;
            EnableCodegenOptions(cfg);
            cfg.integer_codegen = on;
            cfg.fp_codegen = on;
            cfg.branch_codegen = on;
            A64::Jit jit{cfg};
            env.jit = &jit;
            for (int r = 0; r < 2; ++r) {
                env.Reset();
                jit.SetRegister(0, FastmemFaultEnv::FaultPage + 0x40);
                jit.SetRegister(1, u64(r));
                jit.SetVector(4, {0x3F80'0000'4000'0000ULL, 0x4040'0000'4080'0000ULL});
                jit.SetSP(0x8000);
                jit.SetPC(0);
                jit.SetFpcr(0);
                jit.SetFpsr(0);
                jit.Run();
            }
            return Capture(jit, env.fault_page);
        };
        const auto base_re = run_opt(false, true);
        const auto base_no = run_opt(false, false);
        REQUIRE(base_re == base_no);
        REQUIRE(run_opt(true, true) == base_re);
        REQUIRE(run_opt(true, false) == base_re);
    }
}

#endif

#if defined(ARCHITECTURE_x86_64) && !defined(_M_ARM64EC)
TEST_CASE("A64 reciprocal estimates ignore inactive lanes",
          "[jit_codegen_options][recip_lanes]") {
    RandomBlockEnv env;
    ExclusiveMonitor monitor{1};
    A64::UserConfig cfg{};
    cfg.callbacks = &env;
    cfg.global_monitor = &monitor;
    cfg.enable_cycle_counting = false;
    A64::Jit jit{cfg};
    env.jit = &jit;

    for (const bool half : {false, true}) {
        const u64 ones = half ? 0x3c003c003c003c00ULL : 0x3f8000003f800000ULL;
        const u64 estimates = half ? 0x3bfc3bfc3bfc3bfcULL : 0x3f7f80003f7f8000ULL;
        const u64 infinity = half ? 0x7c00U : 0x7f800000U;
        const u64 low = half ? 0xffffU : 0xffffffffU;
        for (const bool rsqrt : {false, true}) {
            for (const u32 dest : {0U, 1U}) {
                CAPTURE(half, rsqrt, dest);
                // FRECPE or FRSQRTE Vd.4H, V1.4H or Vd.2S, V1.2S followed by MRS X5, FPSR.
                const u32 op = half ? 0x0ef9d820U : 0x0ea1d820U;
                env.code_start += 0x100;
                env.code = {op | (u32(rsqrt) << 29) | dest, 0xd53b4425U, Svc0};
                const auto check = [&](u64 input, u64 expected, u32 flags) {
                    jit.SetPC(env.code_start);
                    jit.SetFpsr(0x10);
                    jit.SetVector(1, {input, 0});
                    jit.Run();
                    CHECK(jit.GetVector(dest) == Vector{expected, 0});
                    CHECK((jit.GetRegister(5) & 0x13) == flags);
                    CHECK((jit.GetFpsr() & 0x13) == flags);
                };
                check(ones, estimates, 0x10);
                check(ones & ~low, (estimates & ~low) | infinity, 0x12);
            }
        }
    }
}

TEST_CASE("A64 integer_codegen matches baseline across forwarding, zext, scaled LEA and LSE",
          "[jit_codegen_options][integer_codegen]") {
    auto run = [](bool on, const std::vector<u32>& code, std::array<u64, 31> regs,
                  std::map<u64, u8> mem) {
        RandomBlockEnv env;
        env.code = code;
        env.code_start = 0x1000;
        env.memory = std::move(mem);
        ExclusiveMonitor monitor{1};
        A64::UserConfig cfg{};
        cfg.callbacks = &env;
        cfg.global_monitor = &monitor;
        cfg.enable_cycle_counting = false;
        EnableCodegenOptions(cfg);
        cfg.integer_codegen = on;
        A64::Jit jit{cfg};
        env.jit = &jit;
        jit.SetRegisters(regs);
        jit.SetPC(env.code_start);
        jit.Run();
        return Capture(jit, env.memory);
    };

    std::array<u64, 31> regs{};
    regs[0] = 0x2000;
    regs[1] = 0xDEAD'BEEF'0000'0005ULL;
    regs[2] = 0xCAFE'BABE'FFFF'FFFCULL;
    regs[3] = 0x1122'3344'5566'7788ULL;
    std::map<u64, u8> mem{{0x2000, 0xAB}, {0x2001, 0xCD}, {0x2002, 0xEF}, {0x2003, 0x80}};

    // 1. SetW -> GetX (reg and imm) + UXTW scaled add + LDRB/LDRH zext + SetW 0xFFFFFFFF
    const std::vector<u32> p1{
        0x39400004U, // LDRB W4, [X0]
        0x79400005U, // LDRH W5, [X0]
        0x0B040026U, // ADD W6, W1, W4
        0x8B060C07U, // ADD X7, X0, X6, LSL #3
        0x8B264C08U, // ADD X8, X0, W6, UXTW #3
        0x52800029U, // MOV W9, #1
        0x9AC4212AU, // LSL X10, X9, X4
        0x1280000BU, // MOV W11, #0xFFFFFFFF
        0x8B0B080CU, // ADD X12, X0, X11, LSL #2
        0x8B01042DU, // ADD X13, X1, X1, LSL #1 (self alias)
        0x0B02084EU, // ADD W14, W2, W2, LSL #2 (32-bit dirty upper bits)
        Svc0,
    };
    CHECK(run(false, p1, regs, mem) == run(true, p1, regs, mem));

    // 2. GetW -> GetX must NOT zero-extend X1 (high 32 bits must survive!)
    const std::vector<u32> p2{
        0x0B010024U, // ADD W4, W1, W1 (reads W1 via GetW)
        0x8B010065U, // ADD X5, X3, X1 (reads X1 via GetX; must see 0xDEADBEEF upper half)
        Svc0,
    };
    const auto s2_base = run(false, p2, regs, mem);
    const auto s2_opt = run(true, p2, regs, mem);
    CHECK(s2_base == s2_opt);
    CHECK((s2_opt.regs[5] >> 32) != 0);

    // 3. 32-bit LSE CAS with dirty upper 32 bits in expected (must zero-extend result on success!)
    regs[4] = 0xDEAD'BEEF'80EF'CDABULL; // matches low 32 bits of mem[0x2000]
    regs[5] = 0x1234'5678'0000'0042ULL;
    const std::vector<u32> p3{
        0x88A47C05U, // CAS W4, W5, [X0]
        0x8B040066U, // ADD X6, X3, X4
        Svc0,
    };
    const auto s3_base = run(false, p3, regs, mem);
    const auto s3_opt = run(true, p3, regs, mem);
    CHECK(s3_base == s3_opt);
    CHECK((s3_opt.regs[4] >> 32) == 0);
}

TEST_CASE("A64 fp_codegen matches baseline across DN=0 NaN upper lanes, FCMP, CheckBit and SIMD",
          "[jit_codegen_options][fp_codegen]") {
    auto run = [](bool on, u32 fpcr, const std::vector<u32>& code, std::array<u64, 31> regs,
                  std::array<Vector, 32> vecs) {
        RandomBlockEnv env;
        env.code = code;
        env.code_start = 0x1000;
        ExclusiveMonitor monitor{1};
        A64::UserConfig cfg{};
        cfg.callbacks = &env;
        cfg.global_monitor = &monitor;
        cfg.enable_cycle_counting = false;
        EnableCodegenOptions(cfg);
        cfg.fp_codegen = on;
        A64::Jit jit{cfg};
        env.jit = &jit;
        jit.SetRegisters(regs);
        jit.SetVectors(vecs);
        jit.SetFpcr(fpcr);
        jit.SetFpsr(0);
        jit.SetPC(env.code_start);
        jit.Run();
        return Capture(jit, env.memory);
    };

    // 1. DN=0 scalar FADD/FMUL 32 & 64 with QNaN + SNaN where op2 has dirty upper lanes!
    std::array<u64, 31> regs{};
    std::array<Vector, 32> vecs{};
    vecs[0] = {0xDEAD'BEEF'7FC0'0001ULL, 0xCAFE'BABE'1234'5678ULL}; // QNaN S0 + dirty upper
    vecs[1] = {0xABCD'EF01'7F80'0002ULL, 0x9988'7766'5544'3322ULL}; // SNaN S1 + dirty upper
    vecs[2] = {0x7FF8'0000'0000'0001ULL, 0x1111'2222'3333'4444ULL}; // QNaN D2 + dirty upper
    vecs[3] = {0x7FF0'0000'0000'0002ULL, 0x5555'6666'7777'8888ULL}; // SNaN D3 + dirty upper
    vecs[4] = {0x3F80'0000'4000'0000ULL, 0x4040'0000'4080'0000ULL}; // {2.0, 1.0, 4.0, 3.0}
    vecs[10] = {0x1111'1111'2222'2222ULL, 0x3333'3333'4444'4444ULL};
    const std::vector<u32> p_fp{
        0x1E212805U, // FADD S5, S0, S1 (QNaN + SNaN, DN=0: must silence SNaN & zero upper 96b)
        0x1E632846U, // FADD D6, D2, D3 (QNaN + SNaN, DN=0: must silence SNaN & zero upper 64b)
        0x1E240887U, // FMUL S7, S4, S4 (dirty upper on input S4 -> must zero upper 96b)
        0x1E2728E8U, // FADD S8, S7, S7 (clean upper S7 -> elided vinsertps)
        0x6E24D489U, // FADDP V9.4S, V4.4S, V4.4S
        0x6E0C648AU, // INS V10.S[1], V4.S[3] (XMM lane-to-lane without GPR roundtrip)
        0x4E1C048BU, // DUP V11.4S, V4.S[3] (non-destructive vpshufd, V4 stays live)
        0x1E242080U, // FCMP S4, S4 (EQ)
        Svc0,
    };
    for (u32 fpcr : {0x00000000U, 0x02000000U, 0x01000000U, 0x03000000U}) {
        const auto s_base = run(false, fpcr, p_fp, regs, vecs);
        const auto s_opt = run(true, fpcr, p_fp, regs, vecs);
        CHECK(s_base == s_opt);
        CHECK((s_opt.vecs[5][0] >> 32) == 0);
        CHECK(s_opt.vecs[5][1] == 0);
        CHECK(s_opt.vecs[6][1] == 0);
        CHECK(s_opt.vecs[10] == Vector{0x4040'0000'2222'2222ULL, 0x3333'3333'4444'4444ULL});
    }

    // 2. FCMP all 4 outcomes (<, >, ==, NaN) + trailing flag-neutral store before B.cond
    for (auto [a, b] : std::array<std::pair<u64, u64>, 4>{{{0x3F800000ULL, 0x40000000ULL},
                                                           {0x40000000ULL, 0x3F800000ULL},
                                                           {0x3F800000ULL, 0x3F800000ULL},
                                                           {0x7FC00001ULL, 0x3F800000ULL}}}) {
        vecs[0] = {a, 0};
        vecs[1] = {b, 0};
        regs[0] = 0x1234;
        const std::vector<u32> p_cmp{
            0x1E212000U, // FCMP S0, S1
            0xAA0003E1U, // MOV X1, X0 (flag-neutral store between FCMP and B.LT)
            0x5400004BU, // B.LT +8
            0xD2800022U, // MOV X2, #1
            Svc0,
        };
        CHECK(run(false, 0, p_cmp, regs, vecs) == run(true, 0, p_cmp, regs, vecs));
    }

    // 3. CBZ/CBNZ/TBZ/TBNZ across bit 0, 7, 8, 31, 32, 63 + non-destructive SXTW/UXTB
    for (u64 v : {0ULL, 1ULL, 0x80ULL, 0x100ULL, 0x8000'0000ULL, 0x1'0000'0000ULL,
                  0x8000'0000'0000'0000ULL}) {
        regs[0] = v;
        for (u32 br : {
                 0x34000040U, // CBZ W0, +8
                 0xB4000040U, // CBZ X0, +8
                 0x35000040U, // CBNZ W0, +8
                 0xB5000040U, // CBNZ X0, +8
                 0x36000040U, // TBZ W0, #0, +8
                 0x36380040U, // TBZ W0, #7, +8
                 0x36400040U, // TBZ W0, #8, +8
                 0x36F80040U, // TBZ W0, #31, +8
                 0xB6000040U, // TBZ X0, #32, +8
                 0xB7F80040U, // TBNZ X0, #63, +8
             }) {
            const std::vector<u32> p_br{
                0x93407C01U, // SXTW X1, W0 (X0 stays live!)
                0x53001C02U, // UXTB W2, W0 (X0 stays live!)
                br,
                0xD2800023U, // MOV X3, #1
                Svc0,
            };
            CHECK(run(false, 0, p_br, regs, vecs) == run(true, 0, p_br, regs, vecs));
        }
    }
}

TEST_CASE("A64 branch_codegen direct conditional links, relinking, compact RET, and movzx masks "
          "match stock",
          "[jit_codegen_options][branch_codegen]") {
    const auto run = [](const std::vector<u32>& code, u64 x0, u64 x1, u32 fpcr, bool on,
                        bool invalidate_mid) -> State {
        RandomBlockEnv env;
        env.code_start = 0x1000;
        env.code = code;
        ExclusiveMonitor monitor{1};
        A64::UserConfig cfg{};
        cfg.callbacks = &env;
        cfg.global_monitor = &monitor;
        cfg.enable_cycle_counting = false;
        EnableCodegenOptions(cfg);
        cfg.integer_codegen = on;
        cfg.fp_codegen = on;
        cfg.branch_codegen = on;
        A64::Jit jit{cfg};
        env.jit = &jit;
        for (int pass = 0; pass < (invalidate_mid ? 2 : 1); ++pass) {
            if (pass == 1) {
                jit.InvalidateCacheRange(0x1000, code.size() * sizeof(u32));
            }
            jit.SetRegister(0, x0);
            jit.SetRegister(1, x1);
            jit.SetRegister(2, 0);
            jit.SetRegister(3, 0);
            jit.SetFpcr(fpcr);
            jit.SetSP(0x4000);
            jit.SetPC(0x1000);
            jit.Run();
        }
        return Capture(jit, env.memory);
    };

    const std::vector<u32> prog = {
        0x91000442U, // add x2, x2, #1
        0x92401c04U, // and x4, x0, #0xff
        0x92403c05U, // and x5, x0, #0xffff
        0x8b040042U, // add x2, x2, x4
        0x8b050042U, // add x2, x2, x5
        0x9400000cU, // bl helper (0x1044)
        0xeb01001fU, // cmp x0, x1
        0x54000048U, // b.hi +8
        0x91000842U, // add x2, x2, #2
        0x36000040U, // tbz w0, #0, +8
        0x91000c42U, // add x2, x2, #3
        0xd1000400U, // sub x0, x0, #1
        0xb5fffe80U, // cbnz x0, loop
        0xeb01005fU, // cmp x2, x1
        0x54000049U, // b.ls +8
        0x91001442U, // add x2, x2, #5
        Svc0,
        0x8b010063U, // add x3, x3, x1
        0x12001c66U, // and w6, w3, #0xff
        0x8b060063U, // add x3, x3, x6
        0xd65f03c0U, // ret
    };

    for (const u32 fpcr : {0x0000'0000U, 0x0100'0000U, 0x0340'0000U}) {
        for (const u64 n : {1ULL, 5ULL, 17ULL}) {
            for (const u64 m : {0ULL, 3ULL, 20ULL}) {
                const auto off = run(prog, n, m, fpcr, false, true);
                const auto with = run(prog, n, m, fpcr, true, true);
                REQUIRE(with == off);
            }
        }
    }
}

TEST_CASE("A64 cross-thread SharedCodeCache invalidation and direct cond-link relinking",
          "[jit_codegen_options][branch_codegen]") {
    const std::vector<u32> prog = {
        0x91000442U, // add x2, x2, #1
        0x9400000aU, // bl helper (0x102c)
        0xeb01001fU, // cmp x0, x1
        0x54000048U, // b.hi +8
        0x91000842U, // add x2, x2, #2
        0x36000040U, // tbz w0, #0, +8
        0x91000c42U, // add x2, x2, #3
        0xd1000400U, // sub x0, x0, #1
        0xb5ffff00U, // cbnz x0, loop
        Svc0,
        Svc0,        // the PC after the first SVC, which no branch goes to: the run is complete
        0x8b010063U, // helper: add x3, x3, x1
        0x12001c64U, // and w4, w3, #0xff
        0x8b040063U, // add x3, x3, x4
        0xd65f03c0U, // ret
    };

    auto shared = A64::MakeSharedCodeCache();
    constexpr size_t NumThreads = 3;
    ExclusiveMonitor monitor{NumThreads};
    std::array<RandomBlockEnv, NumThreads> envs;
    std::array<std::optional<A64::Jit>, NumThreads> jits;
    for (size_t t = 0; t < NumThreads; ++t) {
        envs[t].code_start = 0x1000;
        envs[t].code = prog;
        A64::UserConfig cfg{};
        cfg.callbacks = &envs[t];
        cfg.global_monitor = &monitor;
        cfg.enable_cycle_counting = false;
        cfg.shared_code_cache = shared;
        EnableCodegenOptions(cfg);
        cfg.integer_codegen = true;
        cfg.fp_codegen = true;
        cfg.branch_codegen = true;
        jits[t].emplace(cfg);
        envs[t].jit = &*jits[t];
    }

    auto& ref_jit = *jits[0];
    ref_jit.SetRegister(0, 25);
    ref_jit.SetRegister(1, 7);
    ref_jit.SetRegister(2, 0);
    ref_jit.SetRegister(3, 0);
    ref_jit.SetSP(0x4000);
    ref_jit.SetPC(0x1000);
    ref_jit.Run();
    const u64 expected_x2 = ref_jit.GetRegister(2);
    const u64 expected_x3 = ref_jit.GetRegister(3);

    std::atomic<bool> failed{false};
    std::vector<std::thread> workers;
    for (size_t t = 0; t < NumThreads; ++t) {
        workers.emplace_back([&, t] {
            auto& jit = *jits[t];
            for (int iter = 0; iter < 120; ++iter) {
                if ((iter % 7) == int(t)) {
                    jit.InvalidateCacheRange(0x1000 + u64((iter % 4) * 16), 32);
                }
                jit.SetRegister(0, 25);
                jit.SetRegister(1, 7);
                jit.SetRegister(2, 0);
                jit.SetRegister(3, 0);
                jit.SetSP(0x4000);
                jit.SetPC(0x1000);
                while (jit.GetPC() != 0x1000 + 10 * sizeof(u32)) {
                    jit.Run();
                }
                if (jit.GetRegister(2) != expected_x2 || jit.GetRegister(3) != expected_x3) {
                    failed.store(true, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    REQUIRE_FALSE(failed.load());
}
#endif
