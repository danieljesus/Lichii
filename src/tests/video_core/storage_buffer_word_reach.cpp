// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The storage buffer pass looks for the constant buffer words summed into each global address.
// Once its walks have visited many instructions in a program, they skip what reaches no word, so a
// program whose addresses reach none, yet go back through every earlier copy of an inlined
// function, no longer costs time quadratic in its blocks. Addresses that do reach a word through
// such a chain are still walked to it. The programs are written by hand from the instruction
// encodings: calls to the next instruction (each inlined at every call, so the tail is copied 2^n
// times), then a loop around a global atomic that overwrites the register its address is read from.

#include <array>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/object_pool.h"

namespace {

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
/// ATOM.E.MAX.S64 R0, [R0]: a global atomic whose result overwrites its own address
constexpr u64 AtomicMax = 0xED2B000000000000ULL;
/// MOV R0, c[0x0][0x110] and MOV R1, c[0x0][0x114]: a 64-bit pointer from the constant buffer
constexpr u64 LoadLow = 0x4C98078004470000ULL;
constexpr u64 LoadHigh = 0x4C98078004570001ULL;

constexpr u64 Call(u32 pc, u32 target) {
    const u64 offset{static_cast<u64>(static_cast<s64>(target) - static_cast<s64>(pc) - 8) &
                     0xFFFFFF};
    return 0xE260000000070000ULL | (offset << 20) | 0xF;
}

constexpr u64 Jump(u32 target) {
    return 0xE210000000000000ULL | (u64{target} << 20) | 0x7000F;
}

/// The instructions given, then `calls` calls to the next instruction, then `L: atomic; JMP L`,
/// placed around the scheduling words.
std::vector<u64> LoopTail(std::vector<u64> head, std::size_t calls) {
    std::vector<u32> addresses;
    const std::size_t count{head.size() + calls + 2};
    for (u32 address = 0; addresses.size() < count; address += 8) {
        if (address % 32 != 0) {
            addresses.push_back(address);
        }
    }
    std::vector<u64> words(addresses.back() / 8 + 1, Sched);
    std::size_t index{};
    for (const u64 word : head) {
        words[addresses[index++] / 8] = word;
    }
    for (std::size_t call = 0; call < calls; ++call, ++index) {
        words[addresses[index] / 8] = Call(addresses[index], addresses[index + 1]);
    }
    const u32 loop{addresses[index]};
    words[addresses[index++] / 8] = AtomicMax;
    words[addresses[index] / 8] = Jump(loop);
    return words;
}

class HandWrittenEnvironment final : public Shader::Environment {
public:
    explicit HandWrittenEnvironment(std::vector<u64> code_) : code{std::move(code_)} {
        stage = Shader::Stage::Compute;
        start_address = 0;
    }

    u64 ReadInstruction(u32 address) override {
        const std::size_t index = address / sizeof(u64);
        return index < code.size() ? code[index] : 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {32, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    std::vector<u64> code;
};

struct Translated {
    std::vector<u32> storage_buffer_offsets;
    std::size_t blocks{};
    u64 visits{};
    u64 atomic_high_visits{};
};

Translated Translate(std::vector<u64> words) {
    HandWrittenEnvironment env{std::move(words)};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::HostTranslateInfo host{};
    host.support_int64 = true;
    host.min_ssbo_alignment = 16;
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
    const Shader::IR::Program program{
        Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host)};
    Translated result{.blocks = program.blocks.size(),
                      .visits = Shader::Optimization::LastSummedWordVisits(),
                      .atomic_high_visits = Shader::Optimization::LastAtomicHighVisits()};
    for (const auto& descriptor : program.info.storage_buffers_descriptors) {
        result.storage_buffer_offsets.push_back(descriptor.cbuf_offset);
    }
    return result;
}

/// Runs a test body with the address walks building their sets at once, and restores the default
class SkipFromTheStart {
public:
    SkipFromTheStart() {
        Shader::Optimization::SetAddressWalkVisitsBeforeReach(0);
    }
    ~SkipFromTheStart() {
        Shader::Optimization::SetAddressWalkVisitsBeforeReach(u64{1} << 18);
    }
    SkipFromTheStart(const SkipFromTheStart&) = delete;
    SkipFromTheStart& operator=(const SkipFromTheStart&) = delete;
};

} // Anonymous namespace

TEST_CASE("Address walks skip what reaches no constant buffer word",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // 8 calls: 256 copies of the loop, each atomic's address carried through the loop phis of
    // every copy before it. Walking them all visits each earlier phi again for every atomic.
    SECTION("skipping from the start") {
        const SkipFromTheStart skip;
        const Translated translated{Translate(LoopTail({}, 8))};
        CAPTURE(translated.blocks);
        CHECK(translated.blocks > 1000);
        // No address reaches a constant buffer word, nor a high half a word or a carry, so the
        // walks visit nothing.
        CHECK(translated.visits == 0);
        CHECK(translated.atomic_high_visits == 0);
        CHECK(translated.storage_buffer_offsets.empty());
    }
    SECTION("skipping once the walks have visited many instructions") {
        // They build the set after 1 << 18 visits, then visit nothing more.
        const Translated translated{Translate(LoopTail({}, 8))};
        CAPTURE(translated.visits, translated.atomic_high_visits);
        CHECK(translated.visits >= u64{1} << 18);
        CHECK(translated.visits < u64{1} << 19);
        CHECK(translated.atomic_high_visits < u64{1} << 19);
        CHECK(translated.storage_buffer_offsets.empty());
    }
}

TEST_CASE("Address walks still find the constant buffer pointer through the same loops",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // The same shape with the atomic's first address loaded from c0[0x110] (low) and c0[0x114]
    // (high): every copy's address reaches that pointer through the loop phis.
    const Translated walked{Translate(LoopTail({LoadLow, LoadHigh}, 4))};
    const SkipFromTheStart skip;
    const Translated translated{Translate(LoopTail({LoadLow, LoadHigh}, 4))};
    CAPTURE(translated.blocks, translated.visits, translated.atomic_high_visits);
    CHECK(translated.visits > 0);
    CHECK(translated.atomic_high_visits > 0);
    CHECK(translated.storage_buffer_offsets == std::vector<u32>{0x110});
    CHECK(walked.storage_buffer_offsets == translated.storage_buffer_offsets);
}

namespace {

/// A kernel's store whose address adds the pointer at c0[0x178] (with its high word at c0[0x17c])
/// to a 16-byte aligned stride read from c0[0x1c0]: only the summed-word walk tells the pointer
/// from the stride. The block is only in program.post_order_blocks, as some callers of the pass
/// fill it, with program.blocks empty.
std::vector<u32> PostOrderOnlyKernelStore() {
    namespace IR = Shader::IR;
    Shader::ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::IREmitter ir{block};
    const auto word = [&](u32 offset) { return ir.GetCbuf(ir.Imm32(0), ir.Imm32(offset)); };
    const IR::U32 lane{ir.LocalInvocationIdX()};
    const IR::U32 row{ir.IAdd(ir.ShiftLeftLogical(lane, ir.Imm32(3)), word(0x1c0))};
    const IR::U32 low{ir.IAdd(ir.IAdd(row, word(0x178)), ir.ShiftLeftLogical(lane, ir.Imm32(4)))};
    ir.WriteGlobal32(IR::U64{ir.PackUint2x32(ir.CompositeConstruct(low, word(0x17c)))}, lane);
    IR::Program program;
    program.stage = Shader::Stage::Compute;
    program.workgroup_size = {32, 1, 1};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    Shader::HostTranslateInfo host{};
    host.min_ssbo_alignment = 16;
    host.support_int64 = true;
    HandWrittenEnvironment env{{}};
    Shader::Optimization::GlobalMemoryToStorageBufferPass(env, program, host);
    std::vector<u32> offsets;
    for (const auto& descriptor : program.info.storage_buffers_descriptors) {
        offsets.push_back(descriptor.cbuf_offset);
    }
    return offsets;
}

} // Anonymous namespace

TEST_CASE("Address walks see the instructions of the post-order blocks",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    const std::vector<u32> walked{PostOrderOnlyKernelStore()};
    const SkipFromTheStart skip;
    const std::vector<u32> skipping{PostOrderOnlyKernelStore()};
    CAPTURE(walked, skipping);
    CHECK(walked == std::vector<u32>{0x178});
    CHECK(skipping == walked);
}
