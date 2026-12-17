// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// An attribute load with a register offset (ALD a[Rn]) reads the attribute at the byte offset in
// the register; the translator leaves the instruction's immediate out of an indexed load. GLASM
// compares the attribute's vec4 slot (offset >> 4) with each attribute the program may read, as
// the GLSL and SPIR-V backends switch on it: position is slot 7 and generic N is slot 8 + N. A
// slot none of them matches reads 0. The programs are written by hand from the instruction
// encodings; the check is on the emitted text, so no OpenGL context is needed.

#include <array>
#include <cstddef>
#include <iterator>
#include <optional>
#include <regex>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/backend/glasm/emit_glasm.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/program_header.h"
#include "shader_recompiler/runtime_info.h"

namespace {

using Shader::Stage;

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
// S2R R3, SR_INVOCATION_ID
constexpr u64 S2RInvocationIdR3 = 0xF0C8000001170003ULL;
// ALD.32 R2, a[0x80] (generic input 0, component x), vertex RZ
constexpr u64 AldR2Generic0 = 0xEFD87F800807FF02ULL;
// ALD.32 R0, a[R2], vertex R3 (the encoded immediate 0x80 is not used for an indexed load)
constexpr u64 AldR0IndexedVertexR3 = 0xEFD8018008070200ULL;
// ALD.32 R0, a[R2], vertex RZ
constexpr u64 AldR0IndexedVertexRZ = 0xEFD87F8008070200ULL;
// AST.32 a[0x80], R0 (generic output 0, component x), vertex RZ
constexpr u64 AstGeneric0FromR0 = 0xEFF07F800807FF00ULL;
// IPA.PASS R2, a[0x80] (generic input 0, component x)
constexpr u64 IpaR2Generic0 = 0xE00000080FF7FF02ULL;
// IPA.PASS.IDX R0, a[R2]
constexpr u64 IpaR0Indexed = 0xE00000480FF70200ULL;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    HandWrittenEnvironment(Stage stage_, const std::vector<u64>& instructions) {
        stage = stage_;
        start_address = 0;
        code_base = sizeof(Shader::ProgramHeader);
        sph.common0.sph_type.Assign(1);
        switch (stage) {
        case Stage::TessellationControl:
            sph.common0.shader_type.Assign(2);
            sph.common2.threads_per_input_primitive.Assign(3);
            break;
        case Stage::TessellationEval:
            sph.common0.shader_type.Assign(3);
            break;
        case Stage::Geometry:
            sph.common0.shader_type.Assign(4);
            sph.common3.output_topology.Assign(Shader::OutputTopology::PointList);
            sph.common4.max_output_vertices.Assign(1);
            sph.common2.threads_per_input_primitive.Assign(1);
            break;
        case Stage::Fragment:
            sph.common0.shader_type.Assign(5);
            break;
        default:
            sph.common0.shader_type.Assign(1);
            break;
        }
        if (stage == Stage::Fragment) {
            // Generics 0 and 1 interpolated, and render target 0's x written.
            sph.ps.imap_generic_vector[0].raw = 0xaa;
            sph.ps.imap_generic_vector[1].raw = 0xaa;
            sph.ps.omap.target = 1;
        } else {
            // The header lists the inputs an indexed load may read: generics 0 and 1, and
            // position where a stage's inputs are other stages' outputs.
            sph.vtg.imap_systemb.raw = stage == Stage::VertexB ? 0 : 0xf0;
            sph.vtg.imap_generic_vector[0] = 0xff;
        }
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

private:
    std::vector<u64> code;
    u32 code_base{};
};

const char* StageName(Stage stage) {
    switch (stage) {
    case Stage::VertexB:
        return "vertex";
    case Stage::TessellationControl:
        return "tess_control";
    case Stage::TessellationEval:
        return "tess_eval";
    case Stage::Geometry:
        return "geometry";
    case Stage::Fragment:
        return "fragment";
    default:
        return "other";
    }
}

/// A program that loads generic input 0 at a register offset and stores the value to generic
/// output 0. The tessellation control program loads from its own invocation's vertex, whose index
/// is in a register. The fragment program interpolates with IPA, as fragment programs do, and
/// writes render target 0.
std::vector<u64> IndexedLoadProgram(Stage stage) {
    switch (stage) {
    case Stage::TessellationControl:
        return {S2RInvocationIdR3, AldR2Generic0, AldR0IndexedVertexR3, AstGeneric0FromR0, Exit};
    case Stage::Fragment:
        return {IpaR2Generic0, IpaR0Indexed, Exit};
    default:
        return {AldR2Generic0, AldR0IndexedVertexRZ, AstGeneric0FromR0, Exit};
    }
}

std::string EmitIndexedLoad(Stage stage) {
    HandWrittenEnvironment env{stage, IndexedLoadProgram(stage)};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, env.CfgOffset()};
    Shader::IR::Program program{Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg,
                                                                  Shader::HostTranslateInfo{})};
    REQUIRE(program.info.loads_indexed_attributes);
    Shader::RuntimeInfo runtime_info{};
    runtime_info.previous_stage_stores = program.info.loads;
    runtime_info.tess_primitive = Shader::TessPrimitive::Triangles;
    return Shader::Backend::GLASM::EmitGLASM(Shader::Profile{}, runtime_info, program);
}

/// A slot the indexed load compares with, and what its x component reads
struct Branch {
    u32 slot{};
    std::string result; ///< The register the load writes
    std::string source;
    std::size_t end{}; ///< Where the match ends in the text
};

/// The branches in the order the indexed load compares them
std::vector<Branch> Branches(const std::string& glasm) {
    static const std::regex branch{R"(SEQ\.S\.CC RC\.w,RC\.z,(\d+);\s*IF NE\.w;\s*)"
                                   R"(SEQ\.S\.CC RC\.w,RC\.y,0;\s*IF NE\.w;\s*)"
                                   R"(MOV (R\d+)\.x,([^;]+);)"};
    std::vector<Branch> branches;
    for (auto it = std::sregex_iterator(glasm.begin(), glasm.end(), branch);
         it != std::sregex_iterator(); ++it) {
        const std::smatch& match = *it;
        branches.push_back({static_cast<u32>(std::stoul(match[1].str())), match[2].str(),
                            match[3].str(),
                            static_cast<std::size_t>(match.position(0) + match.length(0))});
    }
    return branches;
}

/// The slots each stage's indexed load must compare, in order, with the source of each branch's
/// x component. `R` stands for the register holding the vertex.
std::vector<std::pair<u32, std::string>> Expected(Stage stage) {
    switch (stage) {
    case Stage::VertexB:
        // A vertex program's inputs are its vertex attributes: no position.
        return {{8, "in_attr0[0].x"}, {9, "in_attr1[0].x"}};
    case Stage::TessellationControl:
        return {
            {7, "vertex_position[R.x].x"}, {8, "in_attr0[R.x][0].x"}, {9, "in_attr1[R.x][0].x"}};
    case Stage::TessellationEval:
    case Stage::Geometry:
        return {{7, "vertex_position[0].x"}, {8, "in_attr0[0][0].x"}, {9, "in_attr1[0][0].x"}};
    case Stage::Fragment:
        // A perspective IPA multiplies by position w, so position is read too, in the fragment
        // stage's own (non-array) form.
        return {{7, "fragment.position.x"}, {8, "in_attr0[0].x"}, {9, "in_attr1[0].x"}};
    default:
        return {};
    }
}

} // Anonymous namespace

TEST_CASE("GLASM's indexed attribute load compares vec4 slots and reads 0 for others",
          "[shader][glasm]") {
    // In the tessellation control program the vertex index sits in a register that the load's
    // result may reuse, so the 0 must be written only where no slot matched, never before.
    static const std::regex vertex_register{R"(\[(R\d+)\.x\])"};
    for (const Stage stage : {Stage::VertexB, Stage::TessellationControl, Stage::TessellationEval,
                              Stage::Geometry, Stage::Fragment}) {
        CAPTURE(StageName(stage));
        std::string glasm;
        REQUIRE_NOTHROW(glasm = EmitIndexedLoad(stage));
        CAPTURE(glasm);
        const std::vector<Branch> branches = Branches(glasm);
        const auto expected = Expected(stage);
        REQUIRE(branches.size() == expected.size());
        for (std::size_t i = 0; i < branches.size(); ++i) {
            CAPTURE(i);
            CHECK(branches[i].slot == expected[i].first);
            CHECK(branches[i].result == branches.front().result);
            std::string source = branches[i].source;
            std::smatch vertex;
            if (std::regex_search(source, vertex, vertex_register)) {
                source.replace(static_cast<std::size_t>(vertex.position(1)),
                               static_cast<std::size_t>(vertex.length(1)), "R");
            }
            CHECK(source == expected[i].second);
        }
        // The last ELSE, which no compared slot reaches, writes 0 to the load's result, after
        // every comparison, and then each comparison's IF closes, and no more.
        const std::string result = branches.front().result;
        const std::regex fallback{"ELSE;\\s*MOV\\.F " + result + "\\.x,0;\\s*(ENDIF;\\s*){" +
                                  std::to_string(branches.size()) + "}(?!\\s*ENDIF;)"};
        std::smatch match;
        REQUIRE(std::regex_search(glasm, match, fallback));
        CHECK(static_cast<std::size_t>(match.position(0)) > branches.back().end);
        // That is the only 0 written to it: one before the comparisons would also overwrite the
        // vertex index in the tessellation control program.
        const std::regex zero{"MOV(\\.F)? " + result + "\\.x,0;"};
        CHECK(std::distance(std::sregex_iterator(glasm.begin(), glasm.end(), zero),
                            std::sregex_iterator()) == 1);
    }
}
