// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <optional>
#include <stdexcept>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace {
namespace IR = Shader::IR;

class FoldEnvironment final : public Shader::Environment {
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

// Runs constant propagation on a BitFieldInsert of immediates and returns the folded value.
u32 FoldInsert(u32 base, u32 insert, u32 offset, u32 bits) {
    Shader::ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::IREmitter ir{block};
    FoldEnvironment env;
    IR::Program program;
    program.blocks = {&block};
    program.post_order_blocks = {&block};

    const IR::U32 result{
        ir.BitFieldInsert(ir.Imm32(base), ir.Imm32(insert), ir.Imm32(offset), ir.Imm32(bits))};
    Shader::Optimization::ConstantPropagationPass(env, program);

    const IR::Value folded{IR::Value{result}.Resolve()};
    REQUIRE(folded.IsImmediate());
    return folded.U32();
}

} // Anonymous namespace

TEST_CASE("BitFieldInsert folds an in-range field", "[shader][constant_propagation]") {
    CHECK(FoldInsert(0xFFFF'FFFF, 0x5, 4, 4) == 0xFFFF'FF5F);
    CHECK(FoldInsert(0, 0xABCD, 16, 16) == 0xABCD'0000);
}

TEST_CASE("BitFieldInsert folds only the low bits of the insert", "[shader][constant_propagation]") {
    // The insert's bits above the field width must not reach base.
    CHECK(FoldInsert(0, 0xFFFF'FFFF, 8, 4) == 0x0000'0F00);
    CHECK(FoldInsert(0x1234'5678, 0xFFFF'FF0A, 0, 4) == 0x1234'567A);
}

TEST_CASE("BitFieldInsert of zero bits leaves base unchanged", "[shader][constant_propagation]") {
    CHECK(FoldInsert(0x1234'5678, 0xFFFF'FFFF, 0, 0) == 0x1234'5678);
    CHECK(FoldInsert(0x1234'5678, 0xFFFF'FFFF, 12, 0) == 0x1234'5678);
}

TEST_CASE("BitFieldInsert of 32 bits replaces the whole word", "[shader][constant_propagation]") {
    CHECK(FoldInsert(0x1234'5678, 0x9ABC'DEF0, 0, 32) == 0x9ABC'DEF0);
}

TEST_CASE("BitFieldInsert past the word folds without throwing", "[shader][constant_propagation]") {
    // An offset past bit 31 inserts nothing; a field that runs past bit 31 keeps what fits.
    CHECK(FoldInsert(0x1234'5678, 0xFFFF'FFFF, 32, 8) == 0x1234'5678);
    CHECK(FoldInsert(0x1234'5678, 0xFFFF'FFFF, 40, 8) == 0x1234'5678);
    CHECK(FoldInsert(0, 0xFFFF'FFFF, 28, 8) == 0xF000'0000);
}
