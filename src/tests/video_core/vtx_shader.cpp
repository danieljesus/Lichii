// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <map>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/vtx/backend/spirv/emit_spirv.h"
#include "shader_recompiler/vtx/frontend/ampere/control_flow.h"
#include "shader_recompiler/vtx/frontend/ampere/translate_program.h"
#include "shader_recompiler/vtx/host_translate_info.h"
#include "shader_recompiler/vtx/ir_opt/passes.h"

namespace {

class ComputeEnvironment final : public VtxShader::Environment {
public:
    ComputeEnvironment() {
        stage = VtxShader::Stage::Compute;
        is_proprietary_driver = true;
        start_address = sizeof(VtxShader::ProgramHeader);
    }

    bool IsNativeProgram() const override {
        return true;
    }
    bool IsNvnHleProgram() const override {
        return true;
    }
    bool IsCbufStorageBufferPointer(u32 index, u32 offset) override {
        return index == 0 && offset == 0x100;
    }
    u64 ReadInstruction(u32) override {
        FAIL("Native VTX translation must not fetch Maxwell instructions");
        return 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    VtxShader::TextureType ReadTextureType(u32) override {
        return VtxShader::TextureType::Color2D;
    }
    VtxShader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return VtxShader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 1;
    }
    u32 TextureBoundBuffer() const override {
        return 2;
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
    std::optional<VtxShader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}
};

constexpr u32 Sched = 0x000fe200;
constexpr VtxShader::Ampere::Instruction ReadInvocationToR6{{0x00067919U, 0U, 0x25U << 8, Sched}};
constexpr VtxShader::Ampere::Instruction Exit{{0x0000794dU, 0U, 0x03800000U, Sched}};

std::vector<u32> Emit(std::span<const VtxShader::Ampere::Instruction> code) {
    const auto analysis = VtxShader::Ampere::AnalyzeProgram(code, {});
    INFO(analysis.error);
    REQUIRE(static_cast<bool>(analysis));

    ComputeEnvironment env;
    VtxShader::HostTranslateInfo host{};
    host.min_ssbo_alignment = 16;
    host.support_int64 = true;
    host.nvn_raw_global_memory = true;
    host.nvn_raw_global_table_ssbo = true;
    VtxShader::ObjectPool<VtxShader::IR::Inst> inst;
    VtxShader::ObjectPool<VtxShader::IR::Block> block;
    VtxShader::ObjectPool<VtxShader::Maxwell::Flow::Block> flow;
    auto program = VtxShader::Ampere::TranslateProgram(
        inst, block, flow, env, code, {}, analysis.uses_async_copy, &analysis.branch_targets, host);
    VtxShader::Optimization::VerificationPass(program);

    VtxShader::Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.unified_descriptor_binding = true;
    profile.support_descriptor_aliasing = true;
    profile.support_int8 = true;
    profile.support_int16 = true;
    profile.support_int64 = true;
    profile.support_uniform_and_storage_buffer_8bit = true;
    profile.support_uniform_and_storage_buffer_16bit = true;
    profile.support_raw_global_memory = true;
    VtxShader::Backend::Bindings bindings{};
    std::vector<u32> module;
    auto error = VtxShader::Backend::SPIRV::TryEmitSPIRV(profile, {}, program, bindings, module);
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error);
    return module;
}

struct Instruction {
    spv::Op opcode;
    std::span<const u32> operands;
};

std::vector<Instruction> Instructions(std::span<const u32> module) {
    std::vector<Instruction> instructions;
    for (std::size_t word = 5; word < module.size();) {
        const std::size_t length = module[word] >> 16;
        REQUIRE(length > 0);
        REQUIRE(word + length <= module.size());
        instructions.push_back(
            {static_cast<spv::Op>(module[word] & 0xffffU), module.subspan(word + 1, length - 1)});
        word += length;
    }
    return instructions;
}

TEST_CASE("VTX declares images that a shader names a format for with that format's type",
          "[vtx][shader][declared_format]") {
    // SUST.D.BA of each size and SUATOM.D on a 2D image. The environment says that the image isn't
    // an integer one.
    const auto store = [](u32 size) {
        return VtxShader::Ampere::Instruction{
            {0x06ff7b9dU, 6U | 4U << 8 | 2U << 22 | 3U << 29, 0x100000U | size << 9, Sched}};
    };
    constexpr VtxShader::Ampere::Instruction atomic{
        {0x06107593U, 6U | 4U << 8 | 2U << 22 | 3U << 29, 0x1ee000U, Sched}};
    struct Case {
        const char* name;
        VtxShader::Ampere::Instruction access;
        spv::ImageFormat format;
        u32 sign;
        bool extended;
    };
    const std::array cases{
        Case{"store_u8", store(0), spv::ImageFormat::R8ui, 0, true},
        Case{"store_s8", store(1), spv::ImageFormat::R8i, 1, true},
        Case{"store_u16", store(2), spv::ImageFormat::R16ui, 0, true},
        Case{"store_s16", store(3), spv::ImageFormat::R16i, 1, true},
        Case{"store_32", store(4), spv::ImageFormat::R32ui, 0, false},
        Case{"store_64", store(5), spv::ImageFormat::Rg32ui, 0, true},
        Case{"store_128", store(6), spv::ImageFormat::Rgba32ui, 0, false},
        Case{"atomic", atomic, spv::ImageFormat::R32ui, 0, false},
    };
    for (const Case& test : cases) {
        INFO(test.name);
        const std::vector<u32> module = Emit(std::array{ReadInvocationToR6, test.access, Exit});
        std::map<u32, u32> integer_signs;
        std::size_t images = 0;
        bool extended = false;
        for (const Instruction& instruction : Instructions(module)) {
            if (instruction.opcode == spv::Op::OpTypeInt) {
                integer_signs[instruction.operands[0]] = instruction.operands[2];
            } else if (instruction.opcode == spv::Op::OpTypeImage) {
                ++images;
                CHECK(instruction.operands[7] == static_cast<u32>(test.format));
                const auto sign = integer_signs.find(instruction.operands[1]);
                REQUIRE(sign != integer_signs.end());
                CHECK(sign->second == test.sign);
            } else if (instruction.opcode == spv::Op::OpCapability) {
                extended |= instruction.operands[0] ==
                            static_cast<u32>(spv::Capability::StorageImageExtendedFormats);
            }
        }
        CHECK(images == 1);
        CHECK(extended == test.extended);
    }
}

TEST_CASE("VTX extends the sign of an unsigned load for signed constant buffer reads",
          "[vtx][shader][signed_cbuf]") {
    // LDC.<size> R0, c[0][R6]: the size in bits 73..75 (1 S8, 3 S16), the mode in bits 78..79. In
    // the segmented mode (2) the register's high half picks the buffer, which takes a function to
    // read.
    const auto load = [](u32 size, u32 mode) {
        return VtxShader::Ampere::Instruction{{0x06007b82U, 0U, size << 9 | mode << 14, Sched}};
    };
    // ULDC.64 UR4, c[0][0x100] and STG [R6 + UR4 + 0x14], R0
    constexpr VtxShader::Ampere::Instruction pointer{{0x00047ab9U, 0x100U << 6, 5U << 9, Sched}};
    constexpr VtxShader::Ampere::Instruction keep{{0x06007986U, 0x14U << 8, 0x0810a904U, Sched}};
    struct Case {
        const char* name;
        u32 size;
        u32 width;
        bool picked_by_register;
    };
    const std::array cases{
        Case{"ldc_s8", 1, 8, false},
        Case{"ldc_s16", 3, 16, false},
        Case{"ldc_s8_picked", 1, 8, true},
        Case{"ldc_s16_picked", 3, 16, true},
    };
    for (const Case& test : cases) {
        INFO(test.name);
        const std::vector<u32> module =
            Emit(std::array{ReadInvocationToR6, pointer,
                            load(test.size, test.picked_by_register ? 2 : 0), keep, Exit});
        const std::vector<Instruction> instructions = Instructions(module);
        std::map<u32, u32> unsigned_widths;
        std::map<u32, u32> return_types;
        for (const Instruction& instruction : instructions) {
            if (instruction.opcode == spv::Op::OpTypeInt && instruction.operands[2] == 0) {
                unsigned_widths[instruction.operands[0]] = instruction.operands[1];
            } else if (instruction.opcode == spv::Op::OpFunction) {
                return_types[instruction.operands[1]] = instruction.operands[0];
            }
        }
        const spv::Op read = test.picked_by_register ? spv::Op::OpFunctionCall : spv::Op::OpLoad;
        std::map<u32, u32> read_types;
        std::size_t extensions = 0;
        for (const Instruction& instruction : instructions) {
            if (instruction.opcode == spv::Op::OpFunctionCall) {
                CHECK(instruction.operands[0] == return_types[instruction.operands[2]]);
            }
            if (instruction.opcode == read) {
                read_types[instruction.operands[1]] = instruction.operands[0];
            } else if (instruction.opcode == spv::Op::OpSConvert) {
                ++extensions;
                CHECK(unsigned_widths[instruction.operands[0]] == 32);
                CHECK(unsigned_widths[read_types[instruction.operands[2]]] == test.width);
            }
        }
        CHECK(extensions == 1);
    }
}

TEST_CASE("VTX tracks uniform and IMAD pointers to one writable NVN buffer", "[vtx][shader]") {
    constexpr u32 sched = 0x000fe200;
    constexpr std::array<VtxShader::Ampere::Instruction, 9> code{{
        {{0x00067919U, 0U, 0x25U << 8, sched}},
        {{0x00047802U, 0x10U, 0x00000f00U, sched}},
        {{0x00047ab9U, 0x100U << 6, 5U << 9, sched}},
        {{0x06007981U, (0x10U << 8) | 4U, 0x081e8900U, sched}},
        {{0x06007986U, (0x14U << 8) | 0U, 0x0810a904U, sched}},
        {{0x06087625U, 0x100U << 6, 0x07800000U | (7U << 17) | 4U, sched}},
        {{0x08017381U, 0U, 0x001e8100U | (4U << 9), sched}},
        {{0xff007986U, (0x18U << 8) | 1U, 0x0810a904U, sched}},
        {{0x0000794d, 0, 0x03800000, sched}},
    }};
    const auto analysis = VtxShader::Ampere::AnalyzeProgram(code, {});
    INFO(analysis.error);
    REQUIRE(static_cast<bool>(analysis));

    ComputeEnvironment env;
    VtxShader::HostTranslateInfo host{};
    host.min_ssbo_alignment = 16;
    host.support_int64 = true;
    host.nvn_raw_global_memory = true;
    host.nvn_raw_global_table_ssbo = true;
    VtxShader::ObjectPool<VtxShader::IR::Inst> inst;
    VtxShader::ObjectPool<VtxShader::IR::Block> block;
    VtxShader::ObjectPool<VtxShader::Maxwell::Flow::Block> flow;
    auto program = VtxShader::Ampere::TranslateProgram(inst, block, flow, env, code, {},
                                                       analysis.uses_async_copy,
                                                       &analysis.branch_targets, host);
    VtxShader::Optimization::VerificationPass(program);
    CHECK_FALSE(program.info.uses_raw_global_memory);
    REQUIRE(program.info.storage_buffers_descriptors.size() == 1);
    const auto& desc = program.info.storage_buffers_descriptors.front();
    CHECK(desc.cbuf_index == 0);
    CHECK(desc.cbuf_offset == 0x100);
    CHECK(desc.is_written);

    VtxShader::Profile profile{};
    profile.supported_spirv = 0x00010600;
    profile.unified_descriptor_binding = true;
    profile.support_int64 = true;
    profile.support_raw_global_memory = true;
    VtxShader::Backend::Bindings bindings{};
    std::vector<u32> module;
    auto error = VtxShader::Backend::SPIRV::TryEmitSPIRV(profile, {}, program, bindings, module);
    INFO((error ? error->message : ""));
    REQUIRE_FALSE(error);
    REQUIRE(module.size() > 5);
    CHECK(module.front() == 0x07230203);
    CHECK(module[1] == profile.supported_spirv);
}

TEST_CASE("VTX keeps bindless textures out of the ordinary shader array set", "[vtx][shader]") {
    VtxShader::TextureDescriptor desc{};
    desc.count = VtxShader::SEPARATE_TEXTURE_ARRAY_MIN;
    CHECK(VtxShader::IsSeparateTextureArray(desc));
    desc.bindless = true;
    CHECK_FALSE(VtxShader::IsSeparateTextureArray(desc));
    CHECK(VtxShader::SEPARATE_TEXTURE_ARRAY_SET == 2);

    Shader::TextureDescriptor ordinary{};
    ordinary.count = desc.count;
    CHECK(Shader::IsSeparateTextureArray(ordinary));
}

}
