// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A program that uses a built-in or an operation its stage cannot have is refused by the
// translation, as a program the recompiler cannot handle, instead of reaching a backend that
// declares it anyway. Each use is also translated in a stage that has it, which must be accepted.
// The programs are written by hand from the instruction encodings.

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ir/attribute.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/program_header.h"

namespace {

using Shader::Stage;

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;

// Attribute addresses
constexpr u32 PrimitiveIdAddress = 0x060;
constexpr u32 LayerAddress = 0x064;
constexpr u32 PositionXAddress = 0x070;
constexpr u32 Generic0Address = 0x080;
constexpr u32 PointSpriteSAddress = 0x2e0;
constexpr u32 TessCoordUAddress = 0x2f0;
constexpr u32 InstanceIdAddress = 0x2f8;
constexpr u32 VertexIdAddress = 0x2fc;
constexpr u32 FrontFaceAddress = 0x3fc;
constexpr u32 ViewportIndexAddress = 0x068;
constexpr u32 PointSizeAddress = 0x06c;
constexpr u32 ColorFrontDiffuseAddress = 0x280;
constexpr u32 ColorBackSpecularAddress = 0x2b0;
constexpr u32 ClipDistance0Address = 0x2c0;
constexpr u32 FogCoordinateAddress = 0x2e8;
constexpr u32 FixedFncTexture0Address = 0x300;
constexpr u32 ViewportMaskAddress = 0x3a0;
// Patch addresses
constexpr u32 PatchComponent0Address = 0x018;

/// ALD.32 R0, a[address] of vertex RZ
constexpr u64 LoadAttribute(u32 address) {
    return 0xEFD87F800007FF00ULL | (static_cast<u64>(address) << 20);
}
/// ALD.32.P R0, a[address]: a tessellation patch load
constexpr u64 LoadPatch(u32 address) {
    return LoadAttribute(address) | (1ULL << 31);
}
/// ALD.32 R0, a[R1 + address] of vertex RZ: an indexed attribute load. The translation takes the
/// attribute from R1 alone and drops the offset (HandleIndexed).
constexpr u64 LoadAttributeIndexed(u32 address) {
    return 0xEFD87F8000070100ULL | (static_cast<u64>(address) << 20);
}
/// IPA.PASS R0, a[R1], RZ: an indexed interpolation (bit 38) by the index register in bits 8..15,
/// under PT (bits 16..19). The attribute field (generic 0) only picks the interpolation.
constexpr u64 InterpolateIndexed = 0xE000000000000000ULL | (1ULL << 38) |
                                   (u64{Generic0Address / 4} << 30) | (0xFFULL << 20) |
                                   (0x7ULL << 16) | (1ULL << 8);
/// ISBERD R0, [R1] in attribute mode (bits 33..34 = 3): reads an attribute by index
constexpr u64 IsberdAttribute = 0xEFD0000000000000ULL | (3ULL << 33) | (0x7ULL << 16) | (1ULL << 8);
/// AST.32 a[address], R0 of vertex RZ
constexpr u64 StoreAttribute(u32 address) {
    return 0xEFF07F800007FF00ULL | (static_cast<u64>(address) << 20);
}
/// AST.32.P a[address], R0: a tessellation patch store
constexpr u64 StorePatch(u32 address) {
    return StoreAttribute(address) | (1ULL << 31);
}
/// AST.32 a[R1 + address], R0 of vertex RZ: an indexed attribute store, whose offset the
/// translation drops as the load's.
constexpr u64 StoreAttributeIndexed(u32 address) {
    return 0xEFF07F8000070100ULL | (static_cast<u64>(address) << 20);
}
// STS.32 [RZ], R0
constexpr u64 StoreShared = 0xEF5C00000007FF00ULL;
// OUT.EMIT RZ, RZ, 0 and OUT.CUT RZ, RZ, 0
constexpr u64 Emit = 0xF6E000800007FFFFULL;
constexpr u64 Cut = 0xF6E001000007FFFFULL;
// KIL.T
constexpr u64 Kill = 0xE33000000007000FULL;
// BAR.SYNC 0x0, 0x0
constexpr u64 Bar = 0xF0A81B8000070000ULL;
// TMML.LOD R0, R2, 0x4, 2D, 0x1: the level of detail of the 2D texture at handle 0x10 into R0
constexpr u64 LodQuery = 0xDF580040AFF70200ULL;
// MOV R0, c[0x0][0x10]
constexpr u64 MoveConstant = 0x4C98078000470000ULL;
// S2R R0, SR_TID.X and S2R R0, SR_CTAID.X
constexpr u64 ReadThreadIdX = 0xF0C8000002170000ULL;
constexpr u64 ReadWorkgroupIdX = 0xF0C8000002570000ULL;
// S2R R0, SR_TID: the packed thread ID, which reads all three components
constexpr u64 ReadThreadId = 0xF0C8000002070000ULL;
// S2R R0, SR_INVOCATION_ID
constexpr u64 ReadInvocationId = 0xF0C8000001170000ULL;
// S2R R0, SR_THREAD_KILL: read as whether the fragment is a helper invocation
constexpr u64 ReadThreadKill = 0xF0C8000001370000ULL;
// PIXLD.MY_INDEX R0, [RZ]: the sample index
constexpr u64 ReadSampleIndex =
    0xEFE8000000000000ULL | (0x7ULL << 45) | (5ULL << 31) | (0x7ULL << 16) | (0xFFULL << 8);

struct Options {
    bool hle_base_instance{};
    bool header_layer_and_primitive_id{};
};

class HandWrittenEnvironment final : public Shader::Environment {
public:
    HandWrittenEnvironment(Stage stage_, const std::vector<u64>& instructions,
                           Options options_ = {})
        : options{options_} {
        stage = stage_;
        start_address = 0;
        code_base = stage == Stage::Compute ? 0 : sizeof(Shader::ProgramHeader);
        if (stage == Stage::Fragment) {
            sph.ps.omap.target = 1; // R0 is the first colour's x at exit
        }
        if (stage == Stage::Geometry) {
            sph.common3.output_topology.Assign(Shader::OutputTopology::TriangleStrip);
            sph.common4.max_output_vertices.Assign(3);
        }
        if (options.header_layer_and_primitive_id) {
            sph.vtg.imap_systemb.rt_array_index.Assign(1);
            sph.vtg.imap_systemb.primitive_array_id.Assign(1);
        }
        // A scheduling word wherever the decoder expects one.
        u32 address = code_base;
        std::size_t next = 0;
        while (next < instructions.size()) {
            code.push_back(address % 32 == 0 ? Sched : instructions[next++]);
            address += sizeof(u64);
        }
    }

    u32 CfgOffset() const {
        return code_base;
    }

    u64 ReadInstruction(u32 address) override {
        if (address < code_base) {
            return 0;
        }
        const std::size_t index = (address - code_base) / sizeof(u64);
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
        return stage == Stage::Compute ? 0x100 : 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {32, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return options.hle_base_instance;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32 bank, u32 offset) override {
        if (options.hle_base_instance && bank == 0 && offset == 0x10) {
            return Shader::ReplaceConstant::BaseInstance;
        }
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    std::vector<u64> code;
    u32 code_base{};
    Options options;
};

struct Translation {
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};

    Shader::IR::Program Translate(HandWrittenEnvironment& env,
                                  const Shader::HostTranslateInfo& host = {}) {
        Shader::Maxwell::Flow::CFG cfg{env, flow_pool, env.CfgOffset()};
        return Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host);
    }
};

/// The message of the NotImplementedException the translation throws, or "" if it does not.
std::string RefusalMessage(Stage stage, const std::vector<u64>& instructions,
                           Options options = {}) {
    HandWrittenEnvironment env{stage, instructions, options};
    Translation translation;
    try {
        (void)translation.Translate(env);
    } catch (const Shader::NotImplementedException& exception) {
        return exception.what();
    }
    return {};
}

/// The instructions that keep the value in R0 alive: a generic output, the first colour of a
/// fragment program, or shared memory in a compute program.
std::vector<u64> KeepR0(Stage stage) {
    switch (stage) {
    case Stage::Fragment:
        return {};
    case Stage::Compute:
        return {StoreShared};
    default:
        return {StoreAttribute(Generic0Address)};
    }
}

/// A program that reads the attribute at the address, or by R1 if indexed, into R0 and keeps it
std::vector<u64> ReadAttribute(Stage stage, u32 address, bool indexed = false) {
    std::vector<u64> program{indexed ? LoadAttributeIndexed(address) : LoadAttribute(address)};
    for (const u64 keep : KeepR0(stage)) {
        program.push_back(keep);
    }
    program.push_back(Exit);
    return program;
}

/// A program that reads into R0 with one instruction (a special register with S2R, or another
/// read) and keeps it
std::vector<u64> ReadSpecial(Stage stage, u64 read) {
    std::vector<u64> program{read};
    for (const u64 keep : KeepR0(stage)) {
        program.push_back(keep);
    }
    program.push_back(Exit);
    return program;
}

struct Case {
    const char* expected;
    Stage stage;
    std::vector<u64> program;
};

} // Anonymous namespace

TEST_CASE("Built-ins and operations a stage cannot have are refused", "[shader][stage_misuse]") {
    const std::vector<Case> cases{
        {"Position input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, PositionXAddress)},
        {"Position input in a vertex program", Stage::VertexB,
         ReadAttribute(Stage::VertexB, PositionXAddress)},
        {"PrimitiveId input in a vertex program", Stage::VertexB,
         ReadAttribute(Stage::VertexB, PrimitiveIdAddress)},
        {"PrimitiveId input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, PrimitiveIdAddress)},
        {"Layer input in a vertex program", Stage::VertexB,
         ReadAttribute(Stage::VertexB, LayerAddress)},
        {"Layer input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, LayerAddress)},
        {"PointCoord input in a vertex program", Stage::VertexB,
         ReadAttribute(Stage::VertexB, PointSpriteSAddress)},
        {"FrontFacing input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, FrontFaceAddress)},
        {"VertexId input in a fragment program", Stage::Fragment,
         ReadAttribute(Stage::Fragment, VertexIdAddress)},
        {"InstanceId input in a fragment program", Stage::Fragment,
         ReadAttribute(Stage::Fragment, InstanceIdAddress)},
        {"TessCoord input in a vertex program", Stage::VertexB,
         ReadAttribute(Stage::VertexB, TessCoordUAddress)},
        {"Generic attribute input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, Generic0Address)},
        // Refused before this change too (StageMisuseInput names these built-ins): pinned here.
        {"VertexId input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, VertexIdAddress)},
        {"InstanceId input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, InstanceIdAddress)},
        {"TessCoord input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, TessCoordUAddress)},
        {"PointCoord input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, PointSpriteSAddress)},
        // A compute program has no attributes at all: a read of any other family is refused too.
        {"Attribute input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, FogCoordinateAddress)},
        {"Attribute input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, ColorFrontDiffuseAddress)},
        {"Attribute input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, ColorBackSpecularAddress)},
        {"Attribute input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, FixedFncTexture0Address)},
        {"Attribute input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, ClipDistance0Address)},
        {"Attribute input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, PointSizeAddress)},
        {"Attribute input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, ViewportIndexAddress)},
        {"Attribute input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, ViewportMaskAddress)},
        // Patches, which the shader info pass refuses outside tessellation programs
        {"Patch load outside tessellation programs", Stage::Compute,
         ReadSpecial(Stage::Compute, LoadPatch(PatchComponent0Address))},
        {"Patch store outside tessellation control programs",
         Stage::Compute,
         {StorePatch(PatchComponent0Address), Exit}},
        {"Attribute output in a compute program",
         Stage::Compute,
         {StoreAttribute(Generic0Address), Exit}},
        {"Attribute output in a compute program",
         Stage::Compute,
         {StoreAttribute(PositionXAddress), Exit}},
        {"Indexed attribute input in a compute program", Stage::Compute,
         ReadAttribute(Stage::Compute, Generic0Address, true)},
        {"Indexed attribute output in a compute program",
         Stage::Compute,
         {StoreAttributeIndexed(Generic0Address), Exit}},
        {"Indexed attribute input in a compute program", Stage::Compute,
         ReadSpecial(Stage::Compute, InterpolateIndexed)},
        {"Indexed attribute input in a compute program", Stage::Compute,
         ReadSpecial(Stage::Compute, IsberdAttribute)},
        {"EmitVertex in a compute program", Stage::Compute, {Emit, Exit}},
        {"EndPrimitive in a vertex program", Stage::VertexB, {Cut, Exit}},
        {"Demote to helper invocation (KIL) in a compute program", Stage::Compute, {Kill, Exit}},
        {"Demote to helper invocation (KIL) in a vertex program", Stage::VertexB, {Kill, Exit}},
        {"Execution barrier (BAR) in a vertex program", Stage::VertexB, {Bar, Exit}},
        {"Execution barrier (BAR) in a tessellation evaluation program",
         Stage::TessellationEval,
         {Bar, Exit}},
        {"Execution barrier (BAR) in a geometry program", Stage::Geometry, {Bar, Exit}},
        {"LocalInvocationId input (S2R SR_TID) in a tessellation control program",
         Stage::TessellationControl, ReadSpecial(Stage::TessellationControl, ReadThreadIdX)},
        // The packed SR_TID, which reads all three components
        {"LocalInvocationId input (S2R SR_TID) in a tessellation evaluation program",
         Stage::TessellationEval, ReadSpecial(Stage::TessellationEval, ReadThreadId)},
        {"LocalInvocationId input (S2R SR_TID) in a geometry program", Stage::Geometry,
         ReadSpecial(Stage::Geometry, ReadThreadIdX)},
        {"LocalInvocationId input (S2R SR_TID) in a vertex program", Stage::VertexB,
         ReadSpecial(Stage::VertexB, ReadThreadIdX)},
        {"LocalInvocationId input (S2R SR_TID) in a fragment program", Stage::Fragment,
         ReadSpecial(Stage::Fragment, ReadThreadIdX)},
        {"WorkgroupId input (S2R SR_CTAID) in a tessellation control program",
         Stage::TessellationControl, ReadSpecial(Stage::TessellationControl, ReadWorkgroupIdX)},
        {"WorkgroupId input (S2R SR_CTAID) in a geometry program", Stage::Geometry,
         ReadSpecial(Stage::Geometry, ReadWorkgroupIdX)},
        {"WorkgroupId input (S2R SR_CTAID) in a fragment program", Stage::Fragment,
         ReadSpecial(Stage::Fragment, ReadWorkgroupIdX)},
        {"WorkgroupId input (S2R SR_CTAID) in a vertex program", Stage::VertexB,
         ReadSpecial(Stage::VertexB, ReadWorkgroupIdX)},
        {"InvocationId input (S2R SR_INVOCATION_ID) in a vertex program", Stage::VertexB,
         ReadSpecial(Stage::VertexB, ReadInvocationId)},
        {"InvocationId input (S2R SR_INVOCATION_ID) in a tessellation evaluation program",
         Stage::TessellationEval, ReadSpecial(Stage::TessellationEval, ReadInvocationId)},
        {"InvocationId input (S2R SR_INVOCATION_ID) in a fragment program", Stage::Fragment,
         ReadSpecial(Stage::Fragment, ReadInvocationId)},
        {"InvocationId input (S2R SR_INVOCATION_ID) in a compute program", Stage::Compute,
         ReadSpecial(Stage::Compute, ReadInvocationId)},
        {"HelperInvocation input (S2R SR_THREAD_KILL) in a vertex program", Stage::VertexB,
         ReadSpecial(Stage::VertexB, ReadThreadKill)},
        {"HelperInvocation input (S2R SR_THREAD_KILL) in a geometry program", Stage::Geometry,
         ReadSpecial(Stage::Geometry, ReadThreadKill)},
        {"HelperInvocation input (S2R SR_THREAD_KILL) in a compute program", Stage::Compute,
         ReadSpecial(Stage::Compute, ReadThreadKill)},
        {"SampleId input (PIXLD.MY_INDEX) in a vertex program", Stage::VertexB,
         ReadSpecial(Stage::VertexB, ReadSampleIndex)},
        {"SampleId input (PIXLD.MY_INDEX) in a tessellation control program",
         Stage::TessellationControl, ReadSpecial(Stage::TessellationControl, ReadSampleIndex)},
        {"SampleId input (PIXLD.MY_INDEX) in a compute program", Stage::Compute,
         ReadSpecial(Stage::Compute, ReadSampleIndex)},
        {"Attribute output in a fragment program",
         Stage::Fragment,
         {StoreAttribute(Generic0Address), Exit}},
        {"Attribute output in a fragment program",
         Stage::Fragment,
         {StoreAttribute(PositionXAddress), Exit}},
        {"Attribute output in a fragment program",
         Stage::Fragment,
         {StoreAttribute(PointSizeAddress), Exit}},
        {"Indexed attribute output in a fragment program",
         Stage::Fragment,
         {StoreAttributeIndexed(Generic0Address), Exit}},
    };
    for (const Case& refused : cases) {
        CAPTURE(refused.expected);
        CHECK(RefusalMessage(refused.stage, refused.program) ==
              std::string{refused.expected} + " is not implemented");
    }
}

TEST_CASE("The same built-ins and operations translate in stages that have them",
          "[shader][stage_misuse]") {
    const std::vector<Case> cases{
        {"Position input (FragCoord)", Stage::Fragment,
         ReadAttribute(Stage::Fragment, PositionXAddress)},
        {"Position input", Stage::Geometry, ReadAttribute(Stage::Geometry, PositionXAddress)},
        {"Position input", Stage::TessellationControl,
         ReadAttribute(Stage::TessellationControl, PositionXAddress)},
        {"Position input", Stage::TessellationEval,
         ReadAttribute(Stage::TessellationEval, PositionXAddress)},
        {"PrimitiveId input", Stage::Fragment, ReadAttribute(Stage::Fragment, PrimitiveIdAddress)},
        {"PrimitiveId input", Stage::Geometry, ReadAttribute(Stage::Geometry, PrimitiveIdAddress)},
        {"PrimitiveId input", Stage::TessellationControl,
         ReadAttribute(Stage::TessellationControl, PrimitiveIdAddress)},
        {"PrimitiveId input", Stage::TessellationEval,
         ReadAttribute(Stage::TessellationEval, PrimitiveIdAddress)},
        {"Layer input", Stage::Fragment, ReadAttribute(Stage::Fragment, LayerAddress)},
        {"Layer input", Stage::Geometry, ReadAttribute(Stage::Geometry, LayerAddress)},
        {"Layer input", Stage::TessellationControl,
         ReadAttribute(Stage::TessellationControl, LayerAddress)},
        {"Layer input", Stage::TessellationEval,
         ReadAttribute(Stage::TessellationEval, LayerAddress)},
        {"PointCoord input", Stage::Fragment, ReadAttribute(Stage::Fragment, PointSpriteSAddress)},
        {"FrontFacing input", Stage::Fragment, ReadAttribute(Stage::Fragment, FrontFaceAddress)},
        {"VertexId input", Stage::VertexB, ReadAttribute(Stage::VertexB, VertexIdAddress)},
        {"InstanceId input", Stage::VertexB, ReadAttribute(Stage::VertexB, InstanceIdAddress)},
        {"TessCoord input", Stage::TessellationEval,
         ReadAttribute(Stage::TessellationEval, TessCoordUAddress)},
        {"Generic attribute input", Stage::VertexB, ReadAttribute(Stage::VertexB, Generic0Address)},
        {"Position output", Stage::VertexB, {StoreAttribute(PositionXAddress), Exit}},
        {"Indexed attribute input", Stage::VertexB,
         ReadAttribute(Stage::VertexB, Generic0Address, true)},
        {"Indexed attribute input", Stage::Geometry,
         ReadAttribute(Stage::Geometry, Generic0Address, true)},
        {"Indexed attribute output",
         Stage::VertexB,
         {StoreAttributeIndexed(Generic0Address), Exit}},
        {"EmitVertex and EndPrimitive",
         Stage::Geometry,
         {StoreAttribute(PositionXAddress), Emit, Cut, Exit}},
        {"Demote to helper invocation (KIL)", Stage::Fragment, {Kill, Exit}},
        {"Execution barrier (BAR)", Stage::Compute, {Bar, Exit}},
        {"Execution barrier (BAR)", Stage::TessellationControl, {Bar, Exit}},
        {"LocalInvocationId input (S2R SR_TID.X)", Stage::Compute,
         ReadSpecial(Stage::Compute, ReadThreadIdX)},
        {"LocalInvocationId input (S2R SR_TID)", Stage::Compute,
         ReadSpecial(Stage::Compute, ReadThreadId)},
        {"WorkgroupId input (S2R SR_CTAID.X)", Stage::Compute,
         ReadSpecial(Stage::Compute, ReadWorkgroupIdX)},
        // Dead code elimination removes a read nothing uses before the check.
        {"Unused LocalInvocationId input (S2R SR_TID.X)", Stage::VertexB, {ReadThreadIdX, Exit}},
        {"Unused WorkgroupId input (S2R SR_CTAID.X)", Stage::Geometry, {ReadWorkgroupIdX, Exit}},
        {"Unused indexed attribute input",
         Stage::Compute,
         {LoadAttributeIndexed(Generic0Address), Exit}},
        {"Unused fog coordinate input", Stage::Compute, {LoadAttribute(FogCoordinateAddress), Exit}},
        {"InvocationId input (S2R SR_INVOCATION_ID)", Stage::TessellationControl,
         ReadSpecial(Stage::TessellationControl, ReadInvocationId)},
        {"InvocationId input (S2R SR_INVOCATION_ID)", Stage::Geometry,
         ReadSpecial(Stage::Geometry, ReadInvocationId)},
        {"HelperInvocation input (S2R SR_THREAD_KILL)", Stage::Fragment,
         ReadSpecial(Stage::Fragment, ReadThreadKill)},
        {"SampleId input (PIXLD.MY_INDEX)", Stage::Fragment,
         ReadSpecial(Stage::Fragment, ReadSampleIndex)},
        {"Unused InvocationId input (S2R SR_INVOCATION_ID)", Stage::VertexB,
         {ReadInvocationId, Exit}},
        {"Unused HelperInvocation input (S2R SR_THREAD_KILL)", Stage::Compute,
         {ReadThreadKill, Exit}},
        {"Unused SampleId input (PIXLD.MY_INDEX)", Stage::VertexB, {ReadSampleIndex, Exit}},
        {"Unused patch input", Stage::Compute, {LoadPatch(PatchComponent0Address), Exit}},
    };
    for (const Case& accepted : cases) {
        CAPTURE(accepted.expected, static_cast<int>(accepted.stage));
        CHECK(RefusalMessage(accepted.stage, accepted.program).empty());
    }
}

namespace {
/// Whether the program has an instruction with this opcode
bool HasOpcode(const Shader::IR::Program& program, Shader::IR::Opcode opcode) {
    for (const Shader::IR::Block* const block : program.blocks) {
        for (const Shader::IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == opcode) {
                return true;
            }
        }
    }
    return false;
}

/// The value the first instruction with this opcode stores (its second argument)
std::optional<Shader::IR::Value> StoredValue(const Shader::IR::Program& program,
                                             Shader::IR::Opcode opcode) {
    for (const Shader::IR::Block* const block : program.blocks) {
        for (const Shader::IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == opcode) {
                return inst.Arg(1).Resolve();
            }
        }
    }
    return std::nullopt;
}
} // Anonymous namespace

TEST_CASE("TMML queries a level of detail only in fragment programs, and gives zero elsewhere",
          "[shader][stage_misuse]") {
    {
        HandWrittenEnvironment env{Stage::Fragment, {LodQuery, Exit}};
        Translation translation;
        const Shader::IR::Program program = translation.Translate(env);
        CHECK(HasOpcode(program, Shader::IR::Opcode::ImageQueryLod));
    }
    {
        // The level of detail goes to shared memory, as 8.8 fixed point.
        HandWrittenEnvironment env{Stage::Compute, {LodQuery, StoreShared, Exit}};
        Translation translation;
        const Shader::IR::Program program = translation.Translate(env);
        CHECK_FALSE(HasOpcode(program, Shader::IR::Opcode::ImageQueryLod));
        CHECK(program.info.texture_descriptors.empty());
        const auto stored{StoredValue(program, Shader::IR::Opcode::WriteSharedU32)};
        REQUIRE(stored);
        REQUIRE(stored->IsImmediate());
        CHECK(stored->U32() == 0);
    }
    {
        HandWrittenEnvironment env{Stage::VertexB,
                                   {LodQuery, StoreAttribute(Generic0Address), Exit}};
        Translation translation;
        const Shader::IR::Program program = translation.Translate(env);
        CHECK_FALSE(HasOpcode(program, Shader::IR::Opcode::ImageQueryLod));
        const auto stored{StoredValue(program, Shader::IR::Opcode::SetAttribute)};
        REQUIRE(stored);
        REQUIRE(stored->IsImmediate());
        CHECK(stored->F32() == 0.0f);
    }
}

TEST_CASE("Task and mesh programs keep the thread and workgroup IDs they read",
          "[shader][stage_misuse]") {
    for (const Stage stage : {Stage::Task, Stage::Mesh}) {
        CAPTURE(static_cast<int>(stage));
        {
            HandWrittenEnvironment env{stage, ReadSpecial(stage, ReadThreadIdX)};
            Translation translation;
            const Shader::IR::Program program = translation.Translate(env);
            CHECK(HasOpcode(program, Shader::IR::Opcode::LocalInvocationId));
        }
        {
            HandWrittenEnvironment env{stage, ReadSpecial(stage, ReadWorkgroupIdX)};
            Translation translation;
            const Shader::IR::Program program = translation.Translate(env);
            CHECK(HasOpcode(program, Shader::IR::Opcode::WorkgroupId));
        }
    }
}

TEST_CASE("A draw parameter the macro engine puts in place of a constant is not refused",
          "[shader][stage_misuse]") {
    // Constant propagation reads BaseInstance for c[0x0][0x10], in a fragment program too.
    HandWrittenEnvironment env{Stage::Fragment, {MoveConstant, Exit}, {.hle_base_instance = true}};
    Translation translation;
    const Shader::IR::Program program = translation.Translate(env);
    CHECK(program.info.loads[Shader::IR::Attribute::BaseInstance]);
}

TEST_CASE("Inputs the header declares for indexed attribute loads are not refused",
          "[shader][stage_misuse]") {
    // The vertex program reads only generics by index; the header also lists the layer and the
    // primitive ID. No instruction reads them, so the program translates.
    HandWrittenEnvironment env{
        Stage::VertexB,
        {LoadAttributeIndexed(Generic0Address), StoreAttribute(Generic0Address), Exit},
        {.header_layer_and_primitive_id = true}};
    Translation translation;
    const Shader::IR::Program program = translation.Translate(env);
    CHECK(program.info.loads_indexed_attributes);
}

TEST_CASE("A geometry passthrough the translation makes is not checked", "[shader][stage_misuse]") {
    // The passthrough takes what the vertex program stores as its loads, the layer included.
    Shader::HostTranslateInfo host{};
    host.support_viewport_index_layer = true; // the vertex program keeps its layer store
    HandWrittenEnvironment env{
        Stage::VertexB, {StoreAttribute(PositionXAddress), StoreAttribute(LayerAddress), Exit}};
    Translation translation;
    Shader::IR::Program vertex = translation.Translate(env, host);
    REQUIRE(vertex.info.stores[Shader::IR::Attribute::Layer]);
    const Shader::IR::Program passthrough{Shader::Maxwell::GenerateGeometryPassthrough(
        translation.inst_pool, translation.block_pool, host, vertex,
        Shader::OutputTopology::TriangleStrip)};
    CHECK(passthrough.stage == Stage::Geometry);
    CHECK(passthrough.info.loads[Shader::IR::Attribute::Layer]);
}

TEST_CASE("The stage decides what becomes of a BAR, whatever barriers the host has",
          "[shader][stage_misuse]") {
    // ISETP.NE.AND P0, PT, R0, RZ, PT
    constexpr u64 IsetpNeR0Rz = 0x5B6A03800FF70007ULL;
    // @P0 BAR.SYNC 0x0, 0x0
    constexpr u64 BarIfP0 = 0xF0A81B8000000000ULL;
    const bool conditional_barrier = GENERATE(false, true);
    CAPTURE(conditional_barrier);
    Shader::HostTranslateInfo host{};
    host.support_conditional_barrier = conditional_barrier;
    // What R0 gets differs between the invocations, so the BAR it predicates is divergent.
    const auto divergent{
        [](u64 read) { return std::vector<u64>{read, IsetpNeR0Rz, BarIfP0, Exit}; }};
    const auto count{[](const Shader::IR::Program& translated, Shader::IR::Opcode opcode) {
        std::ptrdiff_t result{};
        for (const Shader::IR::Block* const block : translated.blocks) {
            result +=
                std::ranges::count(block->Instructions(), opcode, &Shader::IR::Inst::GetOpcode);
        }
        return result;
    }};
    Translation translation;
    SECTION("a fragment program keeps only its memory ordering") {
        const bool every_invocation = GENERATE(false, true);
        CAPTURE(every_invocation);
        HandWrittenEnvironment env{Stage::Fragment,
                                   every_invocation ? std::vector<u64>{Bar, Exit}
                                                    : divergent(LoadAttribute(FrontFaceAddress))};
        const Shader::IR::Program translated{translation.Translate(env, host)};
        CHECK(count(translated, Shader::IR::Opcode::Barrier) == 0);
        CHECK(count(translated, Shader::IR::Opcode::WorkgroupMemoryBarrier) == 1);
        // Nothing in it needs the guest's subgroup size.
        CHECK_FALSE(translated.info.demoted_conditional_barrier);
    }
    SECTION("a compute program translates") {
        HandWrittenEnvironment env{Stage::Compute, divergent(ReadThreadIdX)};
        CHECK_NOTHROW(translation.Translate(env, host));
    }
    SECTION("the other stages without execution barriers are refused") {
        const std::vector<Case> cases{
            {"vertex", Stage::VertexB, divergent(LoadAttribute(VertexIdAddress))},
            {"tessellation evaluation", Stage::TessellationEval,
             divergent(LoadAttribute(TessCoordUAddress))},
            {"geometry", Stage::Geometry, divergent(LoadAttribute(PrimitiveIdAddress))},
        };
        for (const Case& refused : cases) {
            CAPTURE(refused.expected);
            HandWrittenEnvironment env{refused.stage, refused.program};
            std::string refusal;
            try {
                (void)translation.Translate(env, host);
            } catch (const Shader::NotImplementedException& exception) {
                refusal = exception.what();
            }
            CHECK(refusal == "Execution barrier (BAR) in a " + std::string{refused.expected} +
                                 " program is not implemented");
        }
    }
}
