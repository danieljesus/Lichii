// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A replaced instruction becomes an Identity of its replacement. When the replacement was itself
// replaced, the Identity used to point at it, so folding each of a run of instructions into the
// previous one built a chain as long as the run, and every IsImmediate, Resolve or InstRecursive on
// it walked the chain again: quadratic in the run. These programs fold such runs with constant
// propagation and check that no Identity is left pointing at another one.

#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <stdexcept>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace {
namespace IR = Shader::IR;

class ChainEnvironment final : public Shader::Environment {
public:
    u64 ReadInstruction(u32) override {
        throw std::logic_error("Unexpected instruction read");
    }
    u32 ReadCbufValue(u32, u32) override {
        throw std::logic_error("Unexpected cbuf read");
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 1;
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
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}
};

constexpr std::size_t RunLength{4096};

/// Identities whose argument is another Identity
std::size_t ChainedIdentities(const IR::Block& block) {
    std::size_t count{};
    for (const IR::Inst& inst : block.Instructions()) {
        if (inst.GetOpcode() == IR::Opcode::Identity && inst.Arg(0).IsIdentity()) {
            ++count;
        }
    }
    return count;
}

/// Builds a run of RunLength instructions, each made by `next` from the previous one, starting at
/// a constant buffer read; folds them with constant propagation and returns how many Identities
/// point at another Identity, and whether the last one resolves to the read in one step
std::pair<std::size_t, bool> FoldRun(
    const std::function<IR::U32(IR::IREmitter&, const IR::U32&)>& next) {
    Shader::ObjectPool<IR::Inst> pool{RunLength * 2 + 16};
    IR::Block block{pool};
    IR::IREmitter ir{block};
    const IR::U32 start{ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x100))};
    IR::U32 value{start};
    for (std::size_t i = 0; i < RunLength; ++i) {
        value = next(ir, value);
    }
    IR::Program program;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    ChainEnvironment env;
    Shader::Optimization::ConstantPropagationPass(env, program);
    const bool direct{value.IsIdentity() && !value.Inst()->Arg(0).IsIdentity() &&
                      value.Inst()->Arg(0).Inst() == start.Inst()};
    return {ChainedIdentities(block), direct};
}
/// An Identity of `arg` built directly, as a pass that rewrites an opcode in place makes one
IR::Inst* MakeIdentity(IR::Block& block, const IR::Value& arg) {
    return &*block.PrependNewInst(block.end(), IR::Opcode::Identity, {arg});
}
} // Anonymous namespace

TEST_CASE("Folding a run of selects leaves no Identity chain", "[shader][identity_chain]") {
    const auto [chained, direct] = FoldRun([](IR::IREmitter& ir, const IR::U32& previous) {
        return IR::U32{ir.Select(ir.Imm1(true), previous, ir.Imm32(7))};
    });
    CHECK(chained == 0);
    CHECK(direct);
}

TEST_CASE("Folding a run of additions of zero leaves no Identity chain",
          "[shader][identity_chain]") {
    const auto [chained, direct] = FoldRun(
        [](IR::IREmitter& ir, const IR::U32& previous) { return ir.IAdd(previous, ir.Imm32(0)); });
    CHECK(chained == 0);
    CHECK(direct);
}

TEST_CASE("Replacing with an Identity points at what it resolves to", "[shader][identity_chain]") {
    Shader::ObjectPool<IR::Inst> pool{16};
    IR::Block block{pool};
    IR::IREmitter ir{block};
    const IR::U32 start{ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x100))};
    const IR::U32 first{ir.IAdd(start, ir.Imm32(1))};
    const IR::U32 second{ir.IAdd(first, ir.Imm32(1))};
    first.Inst()->ReplaceUsesWith(start);
    second.Inst()->ReplaceUsesWith(first);
    REQUIRE(second.IsIdentity());
    CHECK(second.Inst()->Arg(0).Inst() == start.Inst());
    CHECK(start.Inst()->UseCount() == 2);
}

TEST_CASE("Replacing with a chain of two Identities points at its root",
          "[shader][identity_chain]") {
    // Looking through one Identity only would leave the replacement pointing at the inner one.
    Shader::ObjectPool<IR::Inst> pool{16};
    IR::Block block{pool};
    IR::IREmitter ir{block};
    const IR::U32 start{ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x100))};
    IR::Inst* const inner{MakeIdentity(block, start)};
    IR::Inst* const outer{MakeIdentity(block, IR::Value{inner})};
    const IR::U32 sum{ir.IAdd(start, ir.Imm32(1))};
    sum.Inst()->ReplaceUsesWith(IR::Value{outer});
    CHECK(sum.Inst()->Arg(0).Inst() == start.Inst());
    CHECK(outer->UseCount() == 0);
    CHECK(inner->UseCount() == 1);
    CHECK(start.Inst()->UseCount() == 2);
}

TEST_CASE("Replacing an instruction with a chain through itself makes no cycle",
          "[shader][identity_chain]") {
    // The replacement is resolved before the instruction drops its own argument: resolved after,
    // the chain would run through the instruction being replaced.
    Shader::ObjectPool<IR::Inst> pool{16};
    IR::Block block{pool};
    IR::IREmitter ir{block};
    const IR::U32 start{ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x100))};
    SECTION("an Identity replaced with itself") {
        IR::Inst* const identity{MakeIdentity(block, start)};
        identity->ReplaceUsesWith(IR::Value{identity});
        CHECK(identity->Arg(0).Inst() == start.Inst());
        CHECK(start.Inst()->UseCount() == 1);
    }
    SECTION("a replaced instruction replaced with an Identity of itself") {
        const IR::U32 sum{ir.IAdd(start, ir.Imm32(1))};
        sum.Inst()->ReplaceUsesWith(start);
        IR::Inst* const identity{MakeIdentity(block, sum)};
        sum.Inst()->ReplaceUsesWith(IR::Value{identity});
        CHECK(sum.Inst()->Arg(0).Inst() == start.Inst());
        CHECK(identity->Arg(0).Inst() == sum.Inst());
        CHECK(start.Inst()->UseCount() == 1);
    }
}
