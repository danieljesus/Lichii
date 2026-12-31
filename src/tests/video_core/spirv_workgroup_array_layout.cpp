// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Sirit interns types: two OpTypeArray of one element type and one length constant are one id, and
// an ArrayStride on it applies to every variable of that type. Push constant and buffer arrays are
// laid out; Workgroup memory without the explicit layout extension and the task payload are not,
// and must reach no layout decoration (VUID-StandaloneSpirv-None-10684). Each module here declares
// a workgroup or payload array as long as the rescaling words of the push constant block, u32[4] or
// u32[2], and is checked directly: no array a Workgroup or TaskPayloadWorkgroupEXT variable reaches
// may carry an ArrayStride unless the module declares WorkgroupMemoryExplicitLayoutKHR. The same
// holds next to a constant buffer word view as long as the shared memory. With explicit layout, an
// array that the shared memory and the rescaling words share must carry its ArrayStride once. The
// check is stricter than spirv-val 2026.1, which does not flag strides on TaskPayloadWorkgroupEXT.

#include <algorithm>
#include <cstddef>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#define SPV_ENABLE_UTILITY_CODE
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"

namespace {
using namespace Shader;
namespace SPIRV = Shader::Backend::SPIRV;

struct Layout {
    std::unordered_map<u32, u32> array_stride;           ///< array id to its ArrayStride
    std::unordered_map<u32, u32> array_stride_count;     ///< array id to its ArrayStride count
    std::unordered_map<u32, std::pair<u32, u32>> arrays; ///< array id to element type and length
    std::unordered_map<u32, std::vector<u32>> structs;   ///< struct id to member types
    std::unordered_map<u32, u32> constants;              ///< scalar constant id to its value
    std::vector<std::pair<spv::StorageClass, u32>> variables; ///< storage class, pointee type
    bool explicit_workgroup_layout{};
};

Layout Scan(const std::vector<u32>& code) {
    Layout layout;
    std::unordered_map<u32, std::pair<spv::StorageClass, u32>> pointers;
    for (size_t index = 5; index < code.size();) {
        const u32 count{code[index] >> 16};
        const auto op{static_cast<spv::Op>(code[index] & 0xffff)};
        REQUIRE(count != 0);
        const u32* const words{code.data() + index};
        switch (op) {
        case spv::Op::OpCapability:
            if (static_cast<spv::Capability>(words[1]) ==
                spv::Capability::WorkgroupMemoryExplicitLayoutKHR) {
                layout.explicit_workgroup_layout = true;
            }
            break;
        case spv::Op::OpDecorate:
            if (static_cast<spv::Decoration>(words[2]) == spv::Decoration::ArrayStride) {
                layout.array_stride[words[1]] = words[3];
                ++layout.array_stride_count[words[1]];
            }
            break;
        case spv::Op::OpConstant:
            layout.constants[words[2]] = words[3];
            break;
        case spv::Op::OpTypeArray:
            layout.arrays[words[1]] = {words[2], words[3]};
            break;
        case spv::Op::OpTypeStruct:
            layout.structs[words[1]] = std::vector<u32>(words + 2, words + count);
            break;
        case spv::Op::OpTypePointer:
            pointers[words[1]] = {static_cast<spv::StorageClass>(words[2]), words[3]};
            break;
        case spv::Op::OpVariable: {
            const auto pointer{pointers.find(words[1])};
            REQUIRE(pointer != pointers.end());
            layout.variables.push_back(pointer->second);
            break;
        }
        default:
            break;
        }
        index += count;
    }
    return layout;
}

/// The strided arrays a variable of the type reaches, through arrays and struct members
void StridedArrays(const Layout& layout, u32 type, std::unordered_set<u32>& seen,
                   std::vector<u32>& strided) {
    if (!seen.insert(type).second) {
        return;
    }
    if (const auto array{layout.arrays.find(type)}; array != layout.arrays.end()) {
        if (layout.array_stride.contains(type)) {
            strided.push_back(type);
        }
        StridedArrays(layout, array->second.first, seen, strided);
    } else if (const auto members{layout.structs.find(type)}; members != layout.structs.end()) {
        for (const u32 member : members->second) {
            StridedArrays(layout, member, seen, strided);
        }
    }
}

/// The strided arrays that Workgroup and TaskPayloadWorkgroupEXT variables reach
std::vector<u32> StridedWorkgroupArrays(const Layout& layout) {
    std::vector<u32> strided;
    for (const auto& [storage_class, type] : layout.variables) {
        if (storage_class == spv::StorageClass::Workgroup ||
            storage_class == spv::StorageClass::TaskPayloadWorkgroupEXT) {
            std::unordered_set<u32> seen;
            StridedArrays(layout, type, seen, strided);
        }
    }
    return strided;
}

/// Whether a variable of the storage class has an array of `length` words as its type
bool HasWordArray(const Layout& layout, spv::StorageClass storage_class, u32 length) {
    return std::ranges::any_of(layout.variables, [&](const auto& variable) {
        const auto array{layout.arrays.find(variable.second)};
        return variable.first == storage_class && array != layout.arrays.end() &&
               layout.constants.contains(array->second.second) &&
               layout.constants.at(array->second.second) == length;
    });
}

/// Whether the module lays out an array of `length` words with ArrayStride 4
bool HasLaidOutWordArray(const Layout& layout, u32 length) {
    return std::ranges::any_of(layout.arrays, [&](const auto& array) {
        const auto stride{layout.array_stride.find(array.first)};
        return stride != layout.array_stride.end() && stride->second == 4 &&
               layout.constants.contains(array.second.second) &&
               layout.constants.at(array.second.second) == length;
    });
}

Profile MakeProfile() {
    Profile profile;
    profile.supported_spirv = 0x00010500;
    return profile;
}

MeshInfo PayloadMesh(u32 payload_words) {
    MeshInfo mesh;
    mesh.payload_words = payload_words;
    mesh.max_vertices = 3;
    mesh.max_primitives = 1;
    mesh.topology = 4;
    mesh.vertex_lines.push_back(static_cast<u32>(IR::Attribute::PositionX));
    return mesh;
}

/// A task or mesh program with the payload, emitted as a compute shader (the mesh fallback) or
/// natively with the primitive id base, both of which declare the rescaling push constants
std::vector<u32> EmitMeshProgram(Stage stage, bool as_compute, u32 payload_words) {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;
    program.stage = stage;
    program.workgroup_size = {32, 1, 1};
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    program.mesh = PayloadMesh(payload_words);
    program.info.is_task = stage == Stage::Task;
    program.info.is_mesh = stage == Stage::Mesh;
    program.info.uses_workgroup_id = true;
    program.info.uses_local_invocation_id = true;
    IR::IREmitter ir{block};
    ir.Prologue();
    if (stage == Stage::Mesh) {
        ir.IsbeWriteAttribute(ir.Imm32(0), ir.IsbeRead(ir.Imm32(0)));
    } else {
        ir.IsbeWriteAttribute(ir.Imm32(4), ir.Imm32(1));
    }
    ir.Epilogue();

    RuntimeInfo runtime_info;
    runtime_info.mesh_as_compute = as_compute;
    runtime_info.mesh_primitive_id_base = !as_compute;
    runtime_info.mesh_output_binding = 4;
    runtime_info.mesh_task_payload_binding = 5;
    runtime_info.mesh_task_offsets_binding = 6;
    runtime_info.mesh_task_args_binding = 7;
    runtime_info.mesh_task_payload_stride = payload_words;
    Backend::Bindings bindings;
    return SPIRV::EmitSPIRV(MakeProfile(), runtime_info, program, bindings);
}

/// A compute program with `shared_words` words of shared memory and the rescaling push constants;
/// the shared memory is explicitly laid out, and a constant buffer is read as words, when asked
std::vector<u32> EmitComputeProgram(u32 shared_words, bool explicit_layout = false,
                                    bool constant_buffer = false) {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;
    program.stage = Stage::Compute;
    program.workgroup_size = {32, 1, 1};
    program.shared_memory_size = shared_words * 4;
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    program.info.uses_rescaling_uniform = true;
    if (constant_buffer) {
        program.info.constant_buffer_descriptors.push_back({.index = 0, .count = 1});
        program.info.constant_buffer_mask = 1;
        program.info.used_constant_buffer_types = IR::Type::U32;
    }
    IR::IREmitter ir{block};
    ir.Prologue();
    ir.Epilogue();
    Profile profile{MakeProfile()};
    profile.unified_descriptor_binding = true;
    profile.support_descriptor_aliasing = true;
    profile.support_explicit_workgroup_layout = explicit_layout;
    Backend::Bindings bindings;
    return SPIRV::EmitSPIRV(profile, RuntimeInfo{}, program, bindings);
}
} // Anonymous namespace

TEST_CASE("A task payload as long as the rescaling words has no ArrayStride",
          "[video_core][spirv][workgroup_array_layout]") {
    for (const bool as_compute : {true, false}) {
        for (const Stage stage : {Stage::Task, Stage::Mesh}) {
            for (const u32 words : {4U, 2U}) {
                CAPTURE(as_compute, static_cast<u32>(stage), words);
                const Layout layout{Scan(EmitMeshProgram(stage, as_compute, words))};
                // The collision is set up: a laid out u32[words] next to the payload.
                REQUIRE(HasLaidOutWordArray(layout, words));
                REQUIRE(HasWordArray(layout,
                                     as_compute ? spv::StorageClass::Workgroup
                                                : spv::StorageClass::TaskPayloadWorkgroupEXT,
                                     words));
                REQUIRE_FALSE(layout.explicit_workgroup_layout);
                CHECK(StridedWorkgroupArrays(layout).empty());
            }
        }
    }
}

TEST_CASE("Shared memory as long as the rescaling words has no ArrayStride",
          "[video_core][spirv][workgroup_array_layout]") {
    for (const u32 words : {4U, 2U}) {
        CAPTURE(words);
        const Layout layout{Scan(EmitComputeProgram(words))};
        REQUIRE(HasLaidOutWordArray(layout, words));
        REQUIRE(HasWordArray(layout, spv::StorageClass::Workgroup, words));
        REQUIRE_FALSE(layout.explicit_workgroup_layout);
        CHECK(StridedWorkgroupArrays(layout).empty());
    }
}

TEST_CASE("A constant buffer word view next to as many words of shared memory leaves them plain",
          "[video_core][spirv][workgroup_array_layout]") {
    // The constant buffer word view is u32[16384] with ArrayStride 4, as long as 64 KiB of shared
    // memory without explicit layout.
    const Layout layout{Scan(EmitComputeProgram(16384, false, true))};
    REQUIRE(HasLaidOutWordArray(layout, 16384));
    REQUIRE(HasWordArray(layout, spv::StorageClass::Workgroup, 16384));
    REQUIRE_FALSE(layout.explicit_workgroup_layout);
    CHECK(StridedWorkgroupArrays(layout).empty());
}

TEST_CASE("Explicitly laid out shared memory as long as the rescaling words is decorated once",
          "[video_core][spirv][workgroup_array_layout]") {
    // Explicitly laid out shared memory of 16 or 8 bytes includes a u32[4] or u32[2] with
    // ArrayStride 4: the same array as the rescaling words, which must carry it only once.
    for (const u32 words : {4U, 2U}) {
        CAPTURE(words);
        const Layout layout{Scan(EmitComputeProgram(words, true))};
        REQUIRE(layout.explicit_workgroup_layout);
        REQUIRE(HasLaidOutWordArray(layout, words));
        for (const auto& [array, count] : layout.array_stride_count) {
            CAPTURE(array);
            CHECK(count == 1);
        }
    }
}
