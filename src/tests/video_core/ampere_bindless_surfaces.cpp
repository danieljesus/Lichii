// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"

namespace {
using Shader::Ampere::Instruction;
using Shader::Ampere::LowerToMaxwell;

constexpr Instruction Exit{{0x0000794d, 0, 0x03800000, 0}};
constexpr Instruction Load{{0x10007998, 0x60000000, 0x001e0f1d, 0x010f6600}};
constexpr Instruction Store{{0x0200799c, 0x60000004, 0x00100f00, 0x004fe200}};

TEST_CASE("Ampere captured bindless formatted surfaces preserve operands", "[video_core][ampere]") {
    struct Case {
        Instruction instruction;
        u64 expected;
    };
    for (const auto& test : std::array{
             Case{Load, 0xeb000e8600f71000ULL},
             Case{Store, 0xeb20000600f70204ULL},
             Case{{{0x00037998, 0xa0000000, 0x001e0119, 0x010f6200}},
                  0xeb000c8a00170003ULL},
             Case{{{0x0000799c, 0xa0000004, 0x00100f03, 0x0101e200}},
                  0xeb20018a00f70004ULL},
             Case{{{0x0000799c, 0x8000000c, 0x00100f07, 0x0041e200}},
                  0xeb20038800f7000cULL},
             // A non-contiguous channel mask reaches SUST as the same nibble.
             Case{{{0x0200799c, 0x60000004, 0x00100500, 0x004fe200}},
                  0xeb20000600570204ULL},
             // Cyberpunk 2077 compute (#1084): .BUFFER loads and stores, one coordinate.
             Case{{{0x01017998, 0x20000000, 0x001e0100, 0x004f6200}},
                  0xeb00000200170101ULL},
             Case{{{0x0000799c, 0x20000008, 0x00100f23, 0x0101e400}},
                  0xeb20118200f70008ULL},
             Case{{{0x0100799c, 0x20000010, 0x00100f00, 0x0041e200}},
                  0xeb20000200f70110ULL},
         }) {
        const auto lowered = LowerToMaxwell(std::array{test.instruction, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        REQUIRE(lowered.instructions.size() == 2);
        REQUIRE(lowered.instructions.front() == test.expected);
        REQUIRE(lowered.required_texture_buffer == ~0U);
    }
}

TEST_CASE("Ampere register-handle surface atomics and reductions", "[video_core][ampere]") {
    struct Case {
        Instruction instruction;
        u64 expected;
    };
    // Cyberpunk 2077 compute (#1084): SUATOM.D.BUFFER.ADD (0x394) and SURED.D.BUFFER.ADD
    // (0x3a0), the handle in R2 and R4; Maxwell SUATOM marks the handle with bit 54, SURED
    // clears its bound bit 51.
    for (const auto& test : std::array{
             Case{{{0x0b050394, 0x20000005, 0x001ee002, 0x010ee200}}, 0xea40010200500b05ULL},
             Case{{{0x0a0013a0, 0x20000009, 0x0010e004, 0x0041e200}}, 0xeb40020200010a09ULL},
         }) {
        const auto lowered = LowerToMaxwell(std::array{test.instruction, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        REQUIRE(lowered.instructions.size() == 2);
        REQUIRE(lowered.instructions.front() == test.expected);
        REQUIRE(lowered.required_texture_buffer == ~0U);

        auto bound_field = test.instruction;
        bound_field.words[1] |= 1U << 22;
        REQUIRE_FALSE(LowerToMaxwell(std::array{bound_field, Exit}));
        auto scratch_handle = test.instruction;
        scratch_handle.words[2] = (scratch_handle.words[2] & ~0xffU) | 250U;
        REQUIRE_FALSE(LowerToMaxwell(std::array{scratch_handle, Exit}));
    }
}

TEST_CASE("Ampere formatted surface stores take their handle from a uniform register",
          "[video_core][ampere]") {
    struct Case {
        Instruction instruction;
        u64 expected;
    };
    // Stellar Blade compute; UR6 is R222 and UR10 is R226.
    for (const auto& test : std::array{
             // @P0 SUST.P.3D.IGN [R0], R4, UR10
             Case{{{0x00000f9b, 0xa0000a04, 0x08100f00, 0x0001e200}},
                  0xeb20000a00f00004ULL | (u64{226} << 39)},
             // SUST.P.1D_BUFFER.IGN [R10], R4, UR6
             Case{{{0x0a007f9b, 0x20000604, 0x08100f00, 0x0041e200}},
                  0xeb20000200f70a04ULL | (u64{222} << 39)},
             // SUST.P.1D_BUFFER.IGN [R18], R12, UR6
             Case{{{0x12007f9b, 0x2000060c, 0x08100f00, 0x004fe200}},
                  0xeb20000200f7120cULL | (u64{222} << 39)},
         }) {
        const auto lowered = LowerToMaxwell(std::array{test.instruction, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        REQUIRE(lowered.instructions.size() == 2);
        REQUIRE(lowered.instructions.front() == test.expected);
        REQUIRE(lowered.required_texture_buffer == ~0U);

        for (const auto& [word, bit] : std::array{
                 std::pair{0U, 16U}, std::pair{1U, 14U}, std::pair{1U, 28U}, std::pair{2U, 0U},
                 std::pair{2U, 12U}, std::pair{2U, 20U}, std::pair{2U, 27U}}) {
            CAPTURE(word, bit);
            auto invalid = test.instruction;
            invalid.words[word] ^= 1U << bit;
            CHECK_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
        }
        auto no_channels = test.instruction;
        no_channels.words[2] &= ~0xf00U;
        CHECK_FALSE(LowerToMaxwell(std::array{no_channels, Exit}));
        auto data_in_uniforms = test.instruction;
        data_in_uniforms.words[1] = (data_in_uniforms.words[1] & ~0xffU) | 214U;
        CHECK_FALSE(LowerToMaxwell(std::array{data_in_uniforms, Exit}));
    }
}

TEST_CASE("Ampere bindless surfaces preserve predicates", "[video_core][ampere]") {
    for (const Instruction original : {Load, Store}) {
        auto guarded = original;
        guarded.words[0] = (guarded.words[0] & ~0xf000U) | 0x9000U;
        const auto plain = LowerToMaxwell(std::array{original, Exit});
        const auto lowered = LowerToMaxwell(std::array{guarded, Exit});
        REQUIRE(plain);
        REQUIRE(lowered);
        REQUIRE(lowered.instructions.front() ==
                ((plain.instructions.front() & ~(u64{0xf} << 16)) | (u64{9} << 16)));
    }
}

TEST_CASE("Ampere bindless surfaces reject unsupported fields", "[video_core][ampere]") {
    for (const Instruction original : {Load, Store}) {
        for (const auto& [word, bit] : std::array{
                 std::pair{1U, 8U}, std::pair{1U, 28U}, std::pair{2U, 12U},
                 std::pair{2U, 13U}, std::pair{2U, 20U}, std::pair{2U, 31U},
                 std::pair{3U, 0U}, std::pair{3U, 30U}}) {
            auto invalid = original;
            invalid.words[word] ^= 1U << bit;
            REQUIRE_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
        }
        auto no_channels = original;
        no_channels.words[2] &= ~0xf00U;
        REQUIRE_FALSE(LowerToMaxwell(std::array{no_channels, Exit}));
        auto dimension = original;
        dimension.words[1] &= 0x1fffffffU;
        REQUIRE_FALSE(LowerToMaxwell(std::array{dimension, Exit}));
        auto handle = original;
        handle.words[2] = (handle.words[2] & ~0xffU) | 250U;
        REQUIRE_FALSE(LowerToMaxwell(std::array{handle, Exit}));
    }
    auto load_source = Load;
    load_source.words[1] |= 1;
    REQUIRE_FALSE(LowerToMaxwell(std::array{load_source, Exit}));
    auto unaligned_load = Load;
    unaligned_load.words[0] |= 1U << 16;
    REQUIRE_FALSE(LowerToMaxwell(std::array{unaligned_load, Exit}));
    auto store_destination = Store;
    store_destination.words[0] |= 1U << 16;
    REQUIRE_FALSE(LowerToMaxwell(std::array{store_destination, Exit}));
    auto store_scratch = Store;
    store_scratch.words[1] = (store_scratch.words[1] & ~0xffU) | 244U;
    REQUIRE_FALSE(LowerToMaxwell(std::array{store_scratch, Exit}));
    auto coordinate_scratch = Store;
    coordinate_scratch.words[0] = (coordinate_scratch.words[0] & 0xffffffU) | (245U << 24);
    REQUIRE_FALSE(LowerToMaxwell(std::array{coordinate_scratch, Exit}));
    const Instruction uniform{{0x00047882, 0, 0, 0x000fe200}};
    REQUIRE(LowerToMaxwell(std::array{uniform, Exit}));
    store_scratch.words[1] = (Store.words[1] & ~0xffU) | 214U;
    REQUIRE_FALSE(LowerToMaxwell(std::array{uniform, store_scratch, Exit}));
}

TEST_CASE("Ampere register-handle binary surface loads preserve layout and ordering",
          "[video_core][ampere]") {
    // Mewgenics compute: SULD.D.B32.2D.STRONG.CTA [R3], [R4], R3, with the handle register
    // aliasing the destination. Fields: opcode 0x99a, guard PT, destination R3, coordinate R4
    // (R4/R5), 2D at bits 61-63, handle R3 at bits 64-71, .BA clear, B32 at bits 73-75, strong
    // CTA order 5 at bits 77-80, fault predicate PT at bits 81-83, eviction normal 1 at 84-86.
    constexpr Instruction BinaryLoad{{0x0403799a, 0x60000000, 0x001ea803, 0x000f6200}};
    const auto lowered = LowerToMaxwell(std::array{BinaryLoad, Exit});
    INFO(lowered.error);
    REQUIRE(lowered);
    REQUIRE(lowered.instructions.size() == 4);
    REQUIRE(lowered.instructions[0] == 0xef98000000070100ULL);
    REQUIRE(lowered.instructions[1] == 0xeb10018600470403ULL);
    REQUIRE(lowered.instructions[2] == 0xef98000000070100ULL);
    REQUIRE(lowered.instructions[3] == 0xe30000000007000fULL);
    REQUIRE(lowered.required_texture_buffer == ~0U);

    for (const u32 order : {0U, 4U, 5U, 7U, 10U}) {
        auto instruction = BinaryLoad;
        instruction.words[2] = (instruction.words[2] & ~(0xfU << 13)) | (order << 13);
        const auto result = LowerToMaxwell(std::array{instruction, Exit});
        INFO(result.error);
        REQUIRE(result);
        const bool strong = order == 5 || order == 7 || order == 10;
        REQUIRE(result.instructions.size() == (strong ? 4U : 2U));
        REQUIRE(result.instructions[strong ? 1 : 0] == 0xeb10018600470403ULL);
        if (strong) {
            REQUIRE(result.instructions[0] == 0xef98000000070100ULL);
            REQUIRE(result.instructions[2] == 0xef98000000070100ULL);
        }
    }
    for (const u32 order : {1U, 2U, 3U, 6U, 8U, 9U, 11U, 15U}) {
        auto invalid = BinaryLoad;
        invalid.words[2] = (invalid.words[2] & ~(0xfU << 13)) | (order << 13);
        REQUIRE_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    }

    auto guarded = BinaryLoad;
    guarded.words[0] = (guarded.words[0] & ~0xf000U) | 0x9000U;
    const auto predicated = LowerToMaxwell(std::array{guarded, Exit});
    INFO(predicated.error);
    REQUIRE(predicated);
    REQUIRE(predicated.instructions.size() == 4);
    REQUIRE(predicated.instructions[0] == 0xef98000000090100ULL);
    REQUIRE(predicated.instructions[1] == 0xeb10018600490403ULL);
    REQUIRE(predicated.instructions[2] == 0xef98000000090100ULL);
}

TEST_CASE("Ampere register-handle binary surface loads reject unsupported fields",
          "[video_core][ampere]") {
    constexpr Instruction BinaryLoad{{0x0403799a, 0x60000000, 0x001ea803, 0x000f6200}};
    for (const u32 dimension : {0U, 1U, 2U, 4U, 5U, 6U, 7U}) {
        auto invalid = BinaryLoad;
        invalid.words[1] = (invalid.words[1] & ~(7U << 29)) | (dimension << 29);
        REQUIRE_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    }
    for (const u32 size : {0U, 1U, 2U, 3U, 5U, 6U, 7U}) {
        auto invalid = BinaryLoad;
        invalid.words[2] = (invalid.words[2] & ~(7U << 9)) | (size << 9);
        REQUIRE_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    }
    for (const auto& [word, bit] : std::array{
             std::pair{1U, 0U}, std::pair{1U, 28U},
             std::pair{2U, 8U}, std::pair{2U, 12U},
             std::pair{2U, 17U}, std::pair{2U, 18U}, std::pair{2U, 19U},
             std::pair{2U, 20U}, std::pair{2U, 21U}, std::pair{2U, 22U},
             std::pair{2U, 23U}, std::pair{2U, 31U},
             std::pair{3U, 0U}, std::pair{3U, 8U}, std::pair{3U, 30U}, std::pair{3U, 31U}}) {
        CAPTURE(word, bit);
        auto invalid = BinaryLoad;
        invalid.words[word] ^= 1U << bit;
        REQUIRE_FALSE(LowerToMaxwell(std::array{invalid, Exit}));
    }
    auto handle = BinaryLoad;
    handle.words[2] = (handle.words[2] & ~0xffU) | 246U;
    REQUIRE_FALSE(LowerToMaxwell(std::array{handle, Exit}));
    auto destination = BinaryLoad;
    destination.words[0] = (destination.words[0] & ~(0xffU << 16)) | (246U << 16);
    REQUIRE_FALSE(LowerToMaxwell(std::array{destination, Exit}));
    auto coordinate = BinaryLoad;
    coordinate.words[0] = (coordinate.words[0] & ~(0xffU << 24)) | (245U << 24);
    REQUIRE_FALSE(LowerToMaxwell(std::array{coordinate, Exit}));
    auto edge = BinaryLoad;
    edge.words[0] = (edge.words[0] & ~(0xffU << 24)) | (244U << 24);
    REQUIRE(LowerToMaxwell(std::array{edge, Exit}));

    const Instruction uniform{{0x00047882, 0, 0, 0x000fe200}};
    REQUIRE(LowerToMaxwell(std::array{uniform, Exit}));
    auto high_handle = BinaryLoad;
    high_handle.words[2] = (high_handle.words[2] & ~0xffU) | 216U;
    REQUIRE_FALSE(LowerToMaxwell(std::array{uniform, high_handle, Exit}));
}
} // namespace
