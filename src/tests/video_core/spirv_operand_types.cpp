// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Every operand in an emitted module has a type, and it is the one its instruction takes. The
// programs are written by hand from the instruction encodings.

#include <array>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {
namespace IR = Shader::IR;

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
// Bits 16..18 of every instruction: execute under PT, always.
constexpr u64 Always = 0x70000;

// STS.B32 [RZ], R<data>
constexpr u64 StsB32(u32 data) {
    return 0xEF58000000000000ULL | (u64{4} << 48) | Always | (u64{255} << 8) | data;
}

class HandWrittenEnvironment final : public Shader::Environment {
public:
    explicit HandWrittenEnvironment(const std::vector<u64>& instructions,
                                    Shader::TextureType texture_type_)
        : texture_type{texture_type_} {
        stage = Shader::Stage::Compute;
        start_address = 0;
        u32 address = 0;
        std::size_t next = 0;
        while (next < instructions.size()) {
            code.push_back(address % 32 == 0 ? Sched : instructions[next++]);
            address += sizeof(u64);
        }
    }
    u64 ReadInstruction(u32 address) override {
        const std::size_t index = address / sizeof(u64);
        return index < code.size() ? code[index] : 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return texture_type;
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
        return 64;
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

private:
    std::vector<u64> code;
    Shader::TextureType texture_type;
};

// EDEN_SPIRV_TYPES_TEST_OUTPUT=<dir>: write the modules for spirv-val.
void Dump(const std::vector<u32>& words, std::string_view name) {
    const char* const directory{std::getenv("EDEN_SPIRV_TYPES_TEST_OUTPUT")};
    if (!directory) {
        return;
    }
    std::filesystem::create_directories(directory);
    std::ofstream file{std::filesystem::path{directory} / (std::string{name} + ".spv"),
                       std::ios::binary};
    file.write(reinterpret_cast<const char*>(words.data()),
               static_cast<std::streamsize>(words.size() * sizeof(u32)));
    REQUIRE(file.good());
}

/// Translates a compute program and emits it for a host that has every scalar type, or all but
/// 64-bit integers.
std::vector<u32> Emit(const char* name, const std::vector<u64>& instructions,
                      Shader::TextureType texture_type = Shader::TextureType::Color2D,
                      bool int64 = true) {
    HandWrittenEnvironment env{instructions, texture_type};
    Shader::ObjectPool<IR::Inst> inst_pool{8192};
    Shader::ObjectPool<IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
    Shader::HostTranslateInfo host{};
    host.support_float16 = true;
    host.support_float64 = true;
    host.support_int64 = int64;
    IR::Program program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host);
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.support_descriptor_aliasing = true;
    profile.support_int8 = true;
    profile.support_uniform_and_storage_buffer_8bit = true;
    profile.support_int16 = true;
    profile.support_uniform_and_storage_buffer_16bit = true;
    profile.support_int64 = int64;
    Shader::Backend::Bindings bindings;
    std::vector<u32> words = Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings);
    Dump(words, name);
    return words;
}

struct Instruction {
    spv::Op opcode;
    std::span<const u32> operands;
};

std::vector<Instruction> Instructions(std::span<const u32> words) {
    std::vector<Instruction> result;
    for (std::size_t at = 5; at < words.size();) {
        const u32 count = words[at] >> 16;
        REQUIRE(count != 0);
        REQUIRE(at + count <= words.size());
        result.push_back(
            {static_cast<spv::Op>(words[at] & 0xFFFF), words.subspan(at + 1, count - 1)});
        at += count;
    }
    return result;
}

std::size_t Count(const std::vector<Instruction>& instructions, spv::Op opcode) {
    std::size_t count = 0;
    for (const Instruction& instruction : instructions) {
        count += instruction.opcode == opcode ? 1 : 0;
    }
    return count;
}
} // Anonymous namespace

TEST_CASE("A signed 64-bit immediate converted to float has a declared type",
          "[shader][spirv][types]") {
    // I2F.<float>.S64 R0, imm (or |imm|): the float format in bits 8..9 (1 F16, 2 F32, 3 F64),
    // the integer format in 10..11 (3 is 64 bits), signed in bit 13, the immediate from bit 20,
    // the absolute value in bit 49. The immediate is the high word of the 64-bit integer.
    const auto i2f = [](u64 float_format, bool abs) {
        return 0x38B8000000000000ULL | (u64{abs} << 49) | (u64{5} << 20) | Always | (u64{1} << 13) |
               (u64{3} << 10) | (float_format << 8);
    };
    struct Form {
        const char* name;
        u64 float_format;
        bool abs;
    };
    const Form forms[]{
        {"i2f_f16_s64", 1, false},    {"i2f_f32_s64", 2, false},    {"i2f_f64_s64", 3, false},
        {"i2f_f16_s64_abs", 1, true}, {"i2f_f32_s64_abs", 2, true}, {"i2f_f64_s64_abs", 3, true},
    };
    for (const Form& form : forms) {
        INFO(form.name);
        const std::vector<u32> words =
            Emit(form.name, {i2f(form.float_format, form.abs), StsB32(0), StsB32(1), Exit});
        const std::vector<Instruction> module{Instructions(words)};
        std::map<u32, u32> integer_widths;
        std::size_t wide_constants = 0;
        for (const Instruction& instruction : module) {
            if (instruction.opcode == spv::Op::OpTypeInt) {
                integer_widths[instruction.operands[0]] = instruction.operands[1];
            }
            // Type, id and two words of value. Without a type its word is missing.
            if (instruction.opcode == spv::Op::OpConstant && instruction.operands.size() == 4) {
                ++wide_constants;
                CHECK(integer_widths[instruction.operands[0]] == 64);
            }
        }
        CHECK(wide_constants == 1);
        CHECK(Count(module, spv::Op::OpConvertSToF) == 1);
    }
}

TEST_CASE("The absolute value of a 64-bit integer uses the type on its own",
          "[shader][spirv][types]") {
    HandWrittenEnvironment env{{Exit}, Shader::TextureType::Color2D};
    Shader::ObjectPool<IR::Inst> pool{64};
    IR::Block block{pool};
    IR::IREmitter ir{block};
    static_cast<void>(ir.IAbs(ir.Imm64(u64{5})));
    IR::Program program;
    program.stage = Shader::Stage::Compute;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    Shader::Optimization::CollectShaderInfoPass(env, program);
    CHECK(program.info.uses_int64);
}

TEST_CASE("Signed constant buffer reads extend the sign of an unsigned load",
          "[shader][spirv][types]") {
    // LDC.<size> R0, c[0][32] and LDC.IS.<size> R0, c[0][R1]: the size in bits 48..50 (1 S8,
    // 3 S16), the mode in bits 44..45. In the segmented mode (2) the register's high half picks
    // the buffer, which takes a function to read. R1 comes from a buffer itself.
    const auto ldc = [](u64 size, u64 mode, u64 offset, u32 source, u32 dest) {
        return 0xEF90000000000000ULL | (size << 48) | (mode << 44) | (offset << 20) | Always |
               (u64{source} << 8) | dest;
    };
    struct Form {
        const char* name;
        u64 size;
        u32 width;
        bool picked_by_register;
    };
    const Form forms[]{
        {"ldc_s8_fixed", 1, 8, false},
        {"ldc_s16_fixed", 3, 16, false},
        {"ldc_s8", 1, 8, true},
        {"ldc_s16", 3, 16, true},
    };
    for (const Form& form : forms) {
        INFO(form.name);
        const u64 read =
            form.picked_by_register ? ldc(form.size, 2, 0, 1, 0) : ldc(form.size, 0, 32, 255, 0);
        const std::vector<u32> words =
            Emit(form.name, {ldc(4, 0, 16, 255, 1), read, StsB32(0), Exit});
        const std::vector<Instruction> module{Instructions(words)};
        std::map<u32, u32> unsigned_widths;
        std::map<u32, u32> return_types;
        for (const Instruction& instruction : module) {
            if (instruction.opcode == spv::Op::OpTypeInt && instruction.operands[2] == 0) {
                unsigned_widths[instruction.operands[0]] = instruction.operands[1];
            } else if (instruction.opcode == spv::Op::OpFunction) {
                return_types[instruction.operands[1]] = instruction.operands[0];
            }
        }
        const spv::Op read_opcode =
            form.picked_by_register ? spv::Op::OpFunctionCall : spv::Op::OpLoad;
        std::map<u32, u32> read_types;
        std::size_t extensions = 0;
        for (const Instruction& instruction : module) {
            if (instruction.opcode == spv::Op::OpFunctionCall) {
                CHECK(instruction.operands[0] == return_types[instruction.operands[2]]);
            }
            if (instruction.opcode == read_opcode) {
                read_types[instruction.operands[1]] = instruction.operands[0];
            } else if (instruction.opcode == spv::Op::OpSConvert) {
                ++extensions;
                CHECK(unsigned_widths[instruction.operands[0]] == 32);
                CHECK(unsigned_widths[read_types[instruction.operands[2]]] == form.width);
            }
        }
        CHECK(extensions == 1);
        CHECK(Count(module, spv::Op::OpUConvert) == 0);
    }
}

TEST_CASE("Half results of two full-precision operands are packed as halves",
          "[shader][spirv][types]") {
    // LDC.B32 R1, c[0][16] and HADD2.H1_H0 R0, R1.F32, R1.F32: the swizzles in bits 47..48 and
    // 28..29 (1 is F32), the merge in bits 49..50 (0 is H1_H0).
    const u64 ldc =
        0xEF90000000000000ULL | (u64{4} << 48) | (u64{16} << 20) | Always | (u64{255} << 8) | 1;
    const u64 hadd2 = 0x5D10000000000000ULL | (u64{1} << 47) | (u64{1} << 28) | (u64{1} << 20) |
                      Always | (u64{1} << 8);
    const std::vector<u32> words = Emit("hadd2_f32_f32", {ldc, hadd2, StsB32(0), Exit});
    const std::vector<Instruction> module{Instructions(words)};
    std::map<u32, u32> float_widths;
    std::map<u32, u32> components;
    std::size_t half_vectors = 0;
    for (const Instruction& instruction : module) {
        if (instruction.opcode == spv::Op::OpTypeFloat) {
            float_widths[instruction.operands[0]] = instruction.operands[1];
        } else if (instruction.opcode == spv::Op::OpTypeVector) {
            components[instruction.operands[0]] = instruction.operands[1];
        }
    }
    std::map<u32, u32> types;
    for (const Instruction& instruction : module) {
        if (instruction.opcode == spv::Op::OpFConvert || instruction.opcode == spv::Op::OpSelect) {
            types[instruction.operands[1]] = instruction.operands[0];
        } else if (instruction.opcode == spv::Op::OpCompositeConstruct &&
                   float_widths[components[instruction.operands[0]]] == 16) {
            ++half_vectors;
            CHECK(float_widths[types[instruction.operands[2]]] == 16);
            CHECK(float_widths[types[instruction.operands[3]]] == 16);
        }
    }
    CHECK(half_vectors == 1);
}

TEST_CASE("The levels of a buffer texture are not queried", "[shader][spirv][types]") {
    // TXQ.DIMENSION R0, R0 with every component: the mode (1) from bit 22, the mask from bit 31,
    // the handle's constant buffer word from bit 36.
    const u64 txq = 0xDF48000000000000ULL | (u64{2} << 36) | (u64{0xF} << 31) | (u64{1} << 22) |
                    Always | (u64{255} << 8);
    const std::vector<u64> program{txq, StsB32(0), StsB32(3), Exit};
    const std::vector<u32> buffer_words = Emit("txq_buffer", program, Shader::TextureType::Buffer);
    const std::vector<Instruction> buffer{Instructions(buffer_words)};
    CHECK(Count(buffer, spv::Op::OpImageQuerySize) == 1);
    CHECK(Count(buffer, spv::Op::OpImageQueryLevels) == 0);

    const std::vector<u32> image_words = Emit("txq_2d", program);
    const std::vector<Instruction> image{Instructions(image_words)};
    CHECK(Count(image, spv::Op::OpImageQuerySizeLod) == 1);
    CHECK(Count(image, spv::Op::OpImageQueryLevels) == 1);
}

TEST_CASE("64-bit immediates are split on a host without 64-bit integers",
          "[shader][spirv][types]") {
    // LDC.B64 R2, c[0][16]
    constexpr u64 LoadPair =
        0xEF90000000000000ULL | (u64{5} << 48) | (u64{16} << 20) | Always | (u64{255} << 8) | 2;
    // I2F.F32.U64.<rounding> R0, imm: the rounding in bits 39..40, the rest as in I2F.S64 above
    const auto immediate = [](u64 rounding) {
        return 0x38B8000000000000ULL | (rounding << 39) | (u64{5} << 20) | Always | (u64{3} << 10) |
               (u64{2} << 8);
    };
    // I2F.<float>.S64 R0, -R2: negated in bit 45. It compares the operand with the lowest value.
    const auto negated = [](u64 float_format) {
        return 0x5CB8000000000000ULL | (u64{1} << 45) | (u64{2} << 20) | Always | (u64{1} << 13) |
               (u64{3} << 10) | (float_format << 8);
    };
    struct Form {
        const char* name;
        u64 convert;
    };
    const Form forms[]{
        {"i2f_u64_rn", immediate(0)},
        {"i2f_u64_rm", immediate(1)},
        {"i2f_u64_rp", immediate(2)},
        {"i2f_u64_rz", immediate(3)},
        {"i2f_f16_s64_register_negated", negated(1)},
        {"i2f_f32_s64_register_negated", negated(2)},
        {"i2f_f64_s64_register_negated", negated(3)},
    };
    for (const Form& form : forms) {
        INFO(form.name);
        const std::vector<u32> words = Emit(form.name, {LoadPair, form.convert, StsB32(0), Exit},
                                            Shader::TextureType::Color2D, false);
        const std::vector<Instruction> module{Instructions(words)};
        std::map<u32, u32> widths;
        std::size_t constants = 0;
        for (const Instruction& instruction : module) {
            if (instruction.opcode == spv::Op::OpTypeInt ||
                instruction.opcode == spv::Op::OpTypeFloat) {
                widths[instruction.operands[0]] = instruction.operands[1];
            } else if (instruction.opcode == spv::Op::OpConstant) {
                // Without a type its word is missing, and the constant's id is in its place
                ++constants;
                CHECK(widths.contains(instruction.operands[0]));
            }
        }
        CHECK(constants != 0);
    }
}
