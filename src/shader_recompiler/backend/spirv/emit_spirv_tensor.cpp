// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <vector>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/backend/spirv/emit_spirv_instructions.h"
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "common/common_types.h"
#include "common/logging.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/object_pool.h"

namespace Shader::Backend::SPIRV {
namespace {

constexpr u32 GUEST_WARP_LANES = 32;
constexpr u32 LayoutRowMajor = 0;
constexpr u32 LayoutColumnMajor = 1;

// A cooperative matrix needs its whole subgroup: every row of the workgroup fills whole warps and
// the pipeline is created with full subgroups. Cooperative matrices also need the Vulkan memory
// model, which has no Coherent decoration, so a program that needs coherent memory keeps the
// emulation.
bool SupportsCooperativeHmma(const IR::Program& program) {
    return program.stage == Stage::Compute && program.workgroup_size[0] != 0 &&
           program.workgroup_size[0] % GUEST_WARP_LANES == 0 &&
           !program.info.requires_coherent_global_memory &&
           !program.info.requires_coherent_image_memory;
}

// Sirit lacks the cooperative matrix instructions. They are emitted as instructions with the same
// word layout, and PatchCooperativeHmma replaces the opcodes after assembly: OpTypeStruct for the
// types, OpSelect for the multiply-add, an OpLoad of a matrix for a load and a 7-word OpStore of a
// multiply-add result for a store. The type operands are constants that no real structure has as
// members. B and the accumulator are 16 rows by the given columns.
void SetUpCooperativeMatrices(Sirit::Module& module, u32 spirv_version) {
    module.AddExtension("SPV_KHR_cooperative_matrix");
    module.AddCapability(spv::Capability::CooperativeMatrixKHR);
    module.AddCapability(spv::Capability::Float16);
    if (spirv_version < 0x00010500) {
        module.AddExtension("SPV_KHR_vulkan_memory_model");
    }
    module.AddCapability(spv::Capability::VulkanMemoryModel);
    module.AddCapability(spv::Capability::VulkanMemoryModelDeviceScope);
    module.SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::Vulkan);
}

CooperativeHmmaTypes DefineCooperativeHmmaTypes(Sirit::Module& module, Id u32_type, u32 columns,
                                                u32 spirv_version) {
    SetUpCooperativeMatrices(module, spirv_version);
    const Id float16{module.TypeFloat(16)};
    const auto constant{[&](u32 value) { return module.Constant(u32_type, value); }};
    const Id scope{constant(static_cast<u32>(spv::Scope::Subgroup))};
    const auto matrix{[&](u32 cols, spv::CooperativeMatrixUse use) {
        return module.TypeStruct(float16, scope, constant(16), constant(cols),
                                 constant(static_cast<u32>(use)));
    }};
    return CooperativeHmmaTypes{
        .float16 = float16,
        .float16x2 = module.TypeVector(float16, 2),
        .matrix_a = matrix(16, spv::CooperativeMatrixUse::MatrixAKHR),
        .matrix_b = matrix(columns, spv::CooperativeMatrixUse::MatrixBKHR),
        .matrix_c = matrix(columns, spv::CooperativeMatrixUse::MatrixAccumulatorKHR),
    };
}

// fp16 A and B, fp32 accumulator, all 8x8: the shapes Apple GPUs have (Metal simdgroup matrices).
CooperativeHmmaTypes DefineCooperativeHmma8x8x8Types(Sirit::Module& module, Id u32_type,
                                                     u32 spirv_version) {
    SetUpCooperativeMatrices(module, spirv_version);
    const Id float16{module.TypeFloat(16)};
    const Id float32{module.TypeFloat(32)};
    const auto constant{[&](u32 value) { return module.Constant(u32_type, value); }};
    const Id scope{constant(static_cast<u32>(spv::Scope::Subgroup))};
    const auto matrix{[&](Id component, spv::CooperativeMatrixUse use) {
        return module.TypeStruct(component, scope, constant(8), constant(8),
                                 constant(static_cast<u32>(use)));
    }};
    return CooperativeHmmaTypes{
        .float16 = float16,
        .float16x2 = module.TypeVector(float16, 2),
        .matrix_a = matrix(float16, spv::CooperativeMatrixUse::MatrixAKHR),
        .matrix_b = matrix(float16, spv::CooperativeMatrixUse::MatrixBKHR),
        .matrix_c = matrix(float32, spv::CooperativeMatrixUse::MatrixAccumulatorKHR),
    };
}

// HMMA.16816.F16 on a cooperative matrix. Each lane already holds its share of the matrices in
// registers, so no data moves between lanes or through memory: the lane's halves become the
// matrix's local elements. Vulkan leaves their order to the driver; NVIDIA's is the guest's except
// that A's middle registers swap (see the self-test in vk_cooperative_hmma_test.cpp).
Id EmitCooperativeHmma(Sirit::Module& module, const CooperativeHmmaTypes& types, Id u32_type,
                       Id u32x2_type, Id a, Id b, Id c) {
    const auto insert_word{[&](Id matrix_type, Id matrix, Id vector, u32 word, u32 slot) {
        const Id halves{module.OpBitcast(types.float16x2,
                                         module.OpCompositeExtract(u32_type, vector, word))};
        for (u32 half = 0; half < 2; ++half) {
            matrix = module.OpCompositeInsert(
                matrix_type, module.OpCompositeExtract(types.float16, halves, half), matrix,
                slot * 2 + half);
        }
        return matrix;
    }};
    constexpr std::array<u32, 4> a_words{0, 2, 1, 3};
    Id matrix_a{module.OpUndef(types.matrix_a)};
    for (u32 slot = 0; slot < a_words.size(); ++slot) {
        matrix_a = insert_word(types.matrix_a, matrix_a, a, a_words[slot], slot);
    }
    Id matrix_b{module.OpUndef(types.matrix_b)};
    Id matrix_c{module.OpUndef(types.matrix_c)};
    for (u32 slot = 0; slot < 2; ++slot) {
        matrix_b = insert_word(types.matrix_b, matrix_b, b, slot, slot);
        matrix_c = insert_word(types.matrix_c, matrix_c, c, slot, slot);
    }
    // OpCooperativeMatrixMulAddKHR after PatchCooperativeHmma.
    const Id matrix_d{module.OpSelect(types.matrix_c, matrix_a, matrix_b, matrix_c)};
    const auto extract_word{[&](u32 word) {
        return module.OpBitcast(
            u32_type,
            module.OpCompositeConstruct(
                types.float16x2, module.OpCompositeExtract(types.float16, matrix_d, word * 2),
                module.OpCompositeExtract(types.float16, matrix_d, word * 2 + 1)));
    }};
    return module.OpCompositeConstruct(u32x2_type, extract_word(0), extract_word(1));
}

Id SharedWord(EmitContext& ctx, Id index) {
    if (ctx.uses_explicit_workgroup_layout) {
        return ctx.OpAccessChain(ctx.shared_u32, ctx.shared_memory_u32, ctx.u32_zero_value, index);
    }
    return ctx.OpAccessChain(ctx.shared_u32, ctx.shared_memory_u32, index);
}

void SubgroupBarrier(EmitContext& ctx) {
    const Id scope{ctx.Const(static_cast<u32>(spv::Scope::Subgroup))};
    ctx.OpControlBarrier(scope, scope,
                         ctx.BarrierSemantics(spv::MemorySemanticsMask::AcquireRelease |
                                              spv::MemorySemanticsMask::WorkgroupMemory));
}

// One HMMA.16816.F16 (or .1688 with zero upper halves) of a 32-lane warp on 16x16x16 matrices: the
// NVIDIA fragments go to row-major A, column-major B (columns 8-15 zero) and row-major C tiles in
// shared memory, one cooperative-matrix multiply-add replaces the per-lane emulation, and each lane
// reads its two D words back from where it wrote C.
Id EmitCooperativeTensorMulAdd(EmitContext& ctx, const CooperativeHmmaTypes& types,
                               u32 scratch_word, Id a, Id b, Id c) {
    const Id u32ty = ctx.U32[1];
    const auto imm = [&](u32 value) { return ctx.Const(value); };
    const auto add = [&](Id lhs, Id rhs) { return ctx.OpIAdd(u32ty, lhs, rhs); };
    const Id lane = ctx.OpBitwiseAnd(u32ty, ctx.OpLoad(u32ty, ctx.subgroup_local_invocation_id),
                                     imm(31));
    const Id subgroup = ctx.OpLoad(u32ty, ctx.tensor_subgroup_id);
    const Id base = add(imm(scratch_word), ctx.OpIMul(u32ty, subgroup, imm(384)));
    const Id tile_a = base;
    const Id tile_b = add(base, imm(128));
    const Id tile_c = add(base, imm(256));
    const Id g = ctx.OpShiftRightLogical(u32ty, lane, imm(2));
    const Id t = ctx.OpBitwiseAnd(u32ty, lane, imm(3));
    // Word of (row, first column pair) in a 16x16 fp16 tile with 8 words a row/column.
    const Id row_lo = add(ctx.OpShiftLeftLogical(u32ty, g, imm(3)), t);  // row g,   cols 2t
    const Id row_hi = add(row_lo, imm(64));                                // row g+8, cols 2t
    const auto store = [&](Id tile, Id word, Id value) {
        ctx.StoreShared(SharedWord(ctx, add(tile, word)), value);
    };
    store(tile_a, row_lo, ctx.OpCompositeExtract(u32ty, a, 0));
    store(tile_a, row_hi, ctx.OpCompositeExtract(u32ty, a, 1));
    store(tile_a, add(row_lo, imm(4)), ctx.OpCompositeExtract(u32ty, a, 2));
    store(tile_a, add(row_hi, imm(4)), ctx.OpCompositeExtract(u32ty, a, 3));
    // B column g holds k pairs t (b0) and t+4 (b1); columns 8-15 (words 64-127) are zero.
    store(tile_b, row_lo, ctx.OpCompositeExtract(u32ty, b, 0));
    store(tile_b, add(row_lo, imm(4)), ctx.OpCompositeExtract(u32ty, b, 1));
    store(tile_b, add(lane, imm(64)), ctx.u32_zero_value);
    store(tile_b, add(lane, imm(96)), ctx.u32_zero_value);
    store(tile_c, row_lo, ctx.OpCompositeExtract(u32ty, c, 0));
    store(tile_c, row_hi, ctx.OpCompositeExtract(u32ty, c, 1));
    SubgroupBarrier(ctx);
    const Id stride = imm(8);
    const auto visible = ctx.SharedMemoryAccess(spv::MemoryAccessMask::MakePointerVisible);
    const auto available = ctx.SharedMemoryAccess(spv::MemoryAccessMask::MakePointerAvailable);
    // OpCooperativeMatrixLoadKHR %type %pointer %layout %stride %memory_operands after
    // PatchCooperativeHmma.
    const auto load = [&](Id type, Id tile, u32 layout) {
        const std::array<Sirit::MemoryAccessLiteral, 4> operands{imm(layout).value, stride.value,
                                                                 visible[0], visible[1]};
        return ctx.OpLoad(type, SharedWord(ctx, tile),
                          std::span<const Sirit::MemoryAccessLiteral>(operands));
    };
    const Id matrix_a = load(types.matrix_a, tile_a, LayoutRowMajor);
    const Id matrix_b = load(types.matrix_b, tile_b, LayoutColumnMajor);
    const Id matrix_c = load(types.matrix_c, tile_c, LayoutRowMajor);
    // OpCooperativeMatrixMulAddKHR and OpCooperativeMatrixStoreKHR %pointer %object %layout
    // %stride %memory_operands after PatchCooperativeHmma.
    const Id matrix_d = ctx.OpSelect(types.matrix_c, matrix_a, matrix_b, matrix_c);
    const std::array<Sirit::MemoryAccessLiteral, 4> store_operands{
        imm(LayoutRowMajor).value, stride.value, available[0], available[1]};
    ctx.OpStore(SharedWord(ctx, tile_c), matrix_d,
                std::span<const Sirit::MemoryAccessLiteral>(store_operands));
    SubgroupBarrier(ctx);
    const Id d0 = ctx.LoadShared(u32ty, SharedWord(ctx, add(tile_c, row_lo)));
    const Id d1 = ctx.LoadShared(u32ty, SharedWord(ctx, add(tile_c, row_hi)));
    return ctx.OpCompositeConstruct(ctx.U32[2], d0, d1);
}
/// Shared memory words a warp uses for an HMMA on 8x8x8 matrices: A, 16x16 fp16 row-major (128
/// words), B, 16 (K) x 8 (N) fp16 column-major (64), and C/D, 16x8 fp32 row-major (128).
constexpr u32 Hmma8x8x8WordsPerWarp = 320;

// One HMMA.16816.F16 or HMMA.1688.F16 of a 32-lane warp on 8x8x8 matrices with fp32
// accumulators: the fragments go to shared memory as for 16x16x16, C widened to fp32, and each
// 8-row half of D takes one product per K half (one for .1688, which ignores the upper halves). HMMA.F16 rounds to fp16 after each
// K=8 group: between the two products each lane rounds the four elements it holds, in place, and
// after the second it packs them. Within a K half the accumulation is the matrix unit's, in fp32.
Id EmitCooperative8x8x8TensorMulAdd(EmitContext& ctx, const CooperativeHmmaTypes& types,
                                    u32 scratch_word, u32 depth, Id a, Id b, Id c) {
    const u32 k_halves = depth / 8;
    const Id u32ty = ctx.U32[1];
    const Id f32ty = ctx.F32[1];
    const auto imm = [&](u32 value) { return ctx.Const(value); };
    const auto add = [&](Id lhs, Id rhs) { return ctx.OpIAdd(u32ty, lhs, rhs); };
    const Id lane = ctx.OpBitwiseAnd(u32ty, ctx.OpLoad(u32ty, ctx.subgroup_local_invocation_id),
                                     imm(31));
    const Id subgroup = ctx.OpLoad(u32ty, ctx.tensor_subgroup_id);
    const Id base = add(imm(scratch_word), ctx.OpIMul(u32ty, subgroup, imm(Hmma8x8x8WordsPerWarp)));
    const Id tile_a = base;
    const Id tile_b = add(base, imm(128));
    const Id tile_c = add(base, imm(192));
    const Id g = ctx.OpShiftRightLogical(u32ty, lane, imm(2));
    const Id t = ctx.OpBitwiseAnd(u32ty, lane, imm(3));
    const auto store = [&](Id tile, Id word, Id value) {
        ctx.StoreShared(SharedWord(ctx, add(tile, word)), value);
    };
    // A: row g and g+8, k pairs t and t+4 (8 words a row).
    const Id a_lo = add(ctx.OpShiftLeftLogical(u32ty, g, imm(3)), t);
    const Id a_hi = add(a_lo, imm(64));
    store(tile_a, a_lo, ctx.OpCompositeExtract(u32ty, a, 0));
    store(tile_a, a_hi, ctx.OpCompositeExtract(u32ty, a, 1));
    // B column g (8 words a column): k pairs t (b0) and t+4 (b1).
    store(tile_b, a_lo, ctx.OpCompositeExtract(u32ty, b, 0));
    if (k_halves == 2) {
        store(tile_a, add(a_lo, imm(4)), ctx.OpCompositeExtract(u32ty, a, 2));
        store(tile_a, add(a_hi, imm(4)), ctx.OpCompositeExtract(u32ty, a, 3));
        store(tile_b, add(a_lo, imm(4)), ctx.OpCompositeExtract(u32ty, b, 1));
    }
    // C: rows g and g+8, columns 2t and 2t+1, widened to fp32 (8 words a row).
    const Id c_lo = add(ctx.OpShiftLeftLogical(u32ty, g, imm(3)),
                        ctx.OpShiftLeftLogical(u32ty, t, imm(1)));
    const Id c_hi = add(c_lo, imm(64));
    const std::array<Id, 4> own{c_lo, add(c_lo, imm(1)), c_hi, add(c_hi, imm(1))};
    for (u32 row = 0; row < 2; ++row) {
        const Id pair = ctx.OpUnpackHalf2x16(ctx.F32[2], ctx.OpCompositeExtract(u32ty, c, row));
        for (u32 half = 0; half < 2; ++half) {
            store(tile_c, own[row * 2 + half],
                  ctx.OpBitcast(u32ty, ctx.OpCompositeExtract(f32ty, pair, half)));
        }
    }
    SubgroupBarrier(ctx);
    const Id stride = imm(8);
    const auto visible = ctx.SharedMemoryAccess(spv::MemoryAccessMask::MakePointerVisible);
    const auto available = ctx.SharedMemoryAccess(spv::MemoryAccessMask::MakePointerAvailable);
    // OpCooperativeMatrixLoadKHR, OpCooperativeMatrixMulAddKHR and OpCooperativeMatrixStoreKHR
    // after PatchCooperativeHmma, as in EmitCooperativeTensorMulAdd.
    const auto load = [&](Id type, Id word, u32 layout) {
        const std::array<Sirit::MemoryAccessLiteral, 4> operands{imm(layout).value, stride.value,
                                                                 visible[0], visible[1]};
        return ctx.OpLoad(type, SharedWord(ctx, word),
                          std::span<const Sirit::MemoryAccessLiteral>(operands));
    };
    const std::array<Sirit::MemoryAccessLiteral, 4> store_operands{
        imm(LayoutRowMajor).value, stride.value, available[0], available[1]};
    const auto round_half = [&](Id value) {
        const Id half = ctx.OpFConvert(types.float16, value);
        ctx.Decorate(half, spv::Decoration::NoContraction);
        const Id widened = ctx.OpFConvert(f32ty, half);
        ctx.Decorate(widened, spv::Decoration::NoContraction);
        return widened;
    };
    std::array<Id, 4> rounded{};
    for (u32 k = 0; k < k_halves; ++k) {
        const bool last = k + 1 == k_halves;
        const Id matrix_b = load(types.matrix_b, add(tile_b, imm(k * 4)), LayoutColumnMajor);
        for (u32 m = 0; m < 2; ++m) {
            const Id matrix_a =
                load(types.matrix_a, add(tile_a, imm(m * 64 + k * 4)), LayoutRowMajor);
            const Id rows_c = add(tile_c, imm(m * 64));
            const Id matrix_c = load(types.matrix_c, rows_c, LayoutRowMajor);
            const Id matrix_d = ctx.OpSelect(types.matrix_c, matrix_a, matrix_b, matrix_c);
            ctx.OpStore(SharedWord(ctx, rows_c), matrix_d,
                        std::span<const Sirit::MemoryAccessLiteral>(store_operands));
        }
        SubgroupBarrier(ctx);
        for (u32 i = 0; i < own.size(); ++i) {
            const Id pointer = SharedWord(ctx, add(tile_c, own[i]));
            rounded[i] = round_half(ctx.OpBitcast(f32ty, ctx.LoadShared(u32ty, pointer)));
            if (!last) {
                ctx.StoreShared(pointer, ctx.OpBitcast(u32ty, rounded[i]));
            }
        }
        if (!last) {
            SubgroupBarrier(ctx);
        }
    }
    const auto pack = [&](u32 row) {
        return ctx.OpPackHalf2x16(
            u32ty, ctx.OpCompositeConstruct(ctx.F32[2], rounded[row * 2], rounded[row * 2 + 1]));
    };
    return ctx.OpCompositeConstruct(ctx.U32[2], pack(0), pack(1));
}
} // Anonymous namespace

namespace {
struct HmmaFlow {
    bool converged;      ///< Every HMMA outside any if and loop, after no early return
    bool after_branches; ///< One of them after an if or a loop that has closed
};

/// Whether every HMMA runs where the whole warp does, as far as the structure shows: outside any
/// if and any loop (whose breaks or repeat condition may differ between lanes), and after no
/// return inside an if or a loop (lanes that left early). The staged exchange's subgroup barriers
/// need that; hardware HMMA needs it too, but a shuffle from an inactive lane only gives an
/// undefined value where a barrier can hang.
///
/// After an if or a loop the lanes are only sure to meet again with maximal reconvergence
/// (EmitSPIRV asks for it where the device has it): without it, lanes that took different
/// branches may reach the HMMA apart, and the subgroup barrier orders each group alone. Every if
/// and loop is taken for one that may diverge (nothing here tells uniform conditions apart), so
/// `after_branches` says whether any HMMA follows one.
HmmaFlow HmmaInConvergedFlow(const IR::Program& program, size_t total) {
    u32 if_depth = 0;
    u32 loop_depth = 0;
    size_t seen = 0;
    bool returned_early = false;
    bool branched = false;
    bool after_branches = false;
    for (const IR::AbstractSyntaxNode& node : program.syntax_list) {
        switch (node.type) {
        case IR::AbstractSyntaxNode::Type::If:
            ++if_depth;
            branched = true;
            break;
        case IR::AbstractSyntaxNode::Type::EndIf:
            if_depth -= if_depth != 0 ? 1 : 0;
            break;
        case IR::AbstractSyntaxNode::Type::Loop:
            ++loop_depth;
            branched = true;
            break;
        case IR::AbstractSyntaxNode::Type::Repeat:
            loop_depth -= loop_depth != 0 ? 1 : 0;
            break;
        case IR::AbstractSyntaxNode::Type::Return:
        case IR::AbstractSyntaxNode::Type::Unreachable:
            // Inside an if or a loop, some lanes may leave while others go on.
            returned_early |= if_depth != 0 || loop_depth != 0;
            break;
        case IR::AbstractSyntaxNode::Type::Block:
            for (const auto& inst : node.data.block->Instructions()) {
                if (inst.GetOpcode() != IR::Opcode::TensorMulAdd) {
                    continue;
                }
                if (if_depth != 0 || loop_depth != 0 || returned_early) {
                    return {false, after_branches};
                }
                after_branches |= branched;
                ++seen;
            }
            break;
        default:
            break;
        }
    }
    // Every HMMA of the program has to have been seen through the structure.
    return {seen == total, after_branches};
}

/// The program's TensorMulAdds, looked at once and kept in the program.
const IR::Program::HmmaSummary& Summarize(const IR::Program& program) {
    if (!program.hmma_summary) {
        size_t total = 0;
        bool any_k16 = false;
        for (const auto* block : program.blocks) {
            for (const auto& inst : block->Instructions()) {
                if (inst.GetOpcode() == IR::Opcode::TensorMulAdd) {
                    ++total;
                    any_k16 |= inst.Flags<u32>() == 16;
                }
            }
        }
        program.hmma_summary = IR::Program::HmmaSummary{
            .count = total,
            .any_k16 = any_k16,
            .converged = std::nullopt,
            .after_branches = false,
        };
    }
    return *program.hmma_summary;
}

/// Whether the whole warp reaches every HMMA together: from converged flow (HmmaInConvergedFlow),
/// and either with maximal reconvergence or before any if and loop.
bool HmmaConverged(const Profile& profile, const IR::Program& program) {
    const IR::Program::HmmaSummary& summary = Summarize(program);
    if (!summary.converged) {
        const HmmaFlow flow = summary.count != 0 ? HmmaInConvergedFlow(program, summary.count)
                                                 : HmmaFlow{false, false};
        program.hmma_summary->converged = flow.converged;
        program.hmma_summary->after_branches = flow.after_branches;
    }
    return *program.hmma_summary->converged &&
           (profile.support_maximal_reconvergence || !program.hmma_summary->after_branches);
}

/// In 64 bits: a product of the three sizes can pass 32 bits.
u64 WorkgroupInvocations(const IR::Program& program) {
    return u64{program.workgroup_size[0]} * program.workgroup_size[1] *
           program.workgroup_size[2];
}

/// Appends `words_per_warp` words of shared memory for each 32-lane warp after the program's own
/// (16-byte aligned) and returns the word where they start. Each emission gives the area back and
/// reserves it again, under the profile it is emitted with: the same path finds the same word,
/// and the device's limit is checked again. None past that limit, where the pipeline would not
/// build.
std::optional<u32> ReserveHmmaScratch(const Profile& profile, IR::Program& program,
                                      u32 words_per_warp) {
    ReleaseHmmaScratch(program);
    const u32 warps = static_cast<u32>(WorkgroupInvocations(program) / GUEST_WARP_LANES);
    const u32 scratch_offset = (program.shared_memory_size + 15U) & ~15U;
    const u32 total = scratch_offset + warps * words_per_warp * 4U;
    if (profile.max_compute_shared_memory_size != 0 &&
        total > profile.max_compute_shared_memory_size) {
        return std::nullopt;
    }
    program.hmma_program_shared_bytes = program.shared_memory_size;
    program.shared_memory_size = total;
    return scratch_offset / 4U;
}
} // Anonymous namespace

bool UsesCooperativeHmma(const Profile& profile, const IR::Program& program) {
    return profile.support_cooperative_hmma && SupportsCooperativeHmma(program) &&
           Summarize(program).any_k16;
}

void ReleaseHmmaScratch(IR::Program& program) {
    if (program.hmma_program_shared_bytes) {
        program.shared_memory_size = *program.hmma_program_shared_bytes;
        program.hmma_program_shared_bytes.reset();
    }
}

std::optional<u32> ReserveCooperativeHmmaScratch(const Profile& profile, IR::Program& program) {
    if (!profile.support_cooperative_hmma_16x16x16 || !SupportsCooperativeHmma(program) ||
        Summarize(program).count == 0) {
        return std::nullopt;
    }
    // A, B and C/D tiles of 16x16 fp16, 128 words each, for each subgroup.
    return ReserveHmmaScratch(profile, program, 384U);
}

// The software HMMA's fragment exchange: each lane of a warp writes its six A and B words here, and
// reads the words of the lanes it needs back, in place of subgroup shuffles with a per-lane index.
// Slot-major: word `slot` of lane `lane` is at slot * 32 + lane, so the 32 lanes storing a slot,
// or reading one, hit 32 different banks.
constexpr u32 SoftwareHmmaWordsPerLane = 6;
constexpr u32 SoftwareHmmaWordsPerWarp = GUEST_WARP_LANES * SoftwareHmmaWordsPerLane;
/// The largest workgroup whose SIMD groups were measured as warps (an M6: up to its limit, 1024)
constexpr u32 SoftwareHmmaMaxInvocations = 1024;

namespace {
// Whether each warp of the program may own an area of shared memory by its SubgroupId, as the
// staged HMMA exchange and the 8x8x8 cooperative HMMA do: subgroups must be whole 32-lane warps,
// which the pipeline requires (REQUIRE_FULL_SUBGROUPS) and the device must run, or the areas of
// two subgroups overlap; and every lane must reach each HMMA together (HmmaConverged), or the
// subgroup barriers order each group alone.
bool WarpAreasHold(const Profile& profile, IR::Program& program) {
    if (program.stage != Stage::Compute ||
        !profile.support_compute_full_subgroups || !profile.compute_subgroups_are_guest_warps ||
        program.workgroup_size[0] == 0 || program.workgroup_size[0] % GUEST_WARP_LANES != 0 ||
        WorkgroupInvocations(program) < GUEST_WARP_LANES ||
        WorkgroupInvocations(program) > SoftwareHmmaMaxInvocations ||
        profile.max_subgroup_size != GUEST_WARP_LANES || Summarize(program).count == 0 ||
        !HmmaConverged(profile, program)) {
        return false;
    }
    const auto& [x, y, z] = program.workgroup_size;
    if (profile.compute_subgroup_layout_probed &&
        !IsSubgroupProbeShape(x, y, z, profile.max_compute_workgroup_size,
                              profile.max_compute_workgroup_invocations)) {
        // The layout was probed for other workgroups only. Once a shape, to see whether any game
        // uses one.
        static std::mutex mutex;
        static std::set<std::array<u32, 3>> logged;
        std::scoped_lock lock{mutex};
        if (logged.insert({x, y, z}).second) {
            LOG_INFO(Shader, "HMMA keeps its shuffles in a {}x{}x{} workgroup: the subgroup "
                             "probe did not run that shape",
                     x, y, z);
        }
        return false;
    }
    return true;
}
} // Anonymous namespace

std::optional<u32> ReserveSoftwareHmmaScratch(const Profile& profile, IR::Program& program) {
    // Slots are per subgroup and per lane (WarpAreasHold). The index is also clamped to the area.
    if (!profile.has_slow_dynamic_shuffle || !WarpAreasHold(profile, program)) {
        return std::nullopt;
    }
    return ReserveHmmaScratch(profile, program, SoftwareHmmaWordsPerWarp);
}

namespace {
// Whether the entry point can request fp16 round-to-nearest-even and denorm preserve, so that an
// fp32 -> fp16 -> fp32 conversion rounds like the software rounding below. The two agree for
// every non-NaN fp32 input; a NaN stays a NaN.
bool ConversionRoundsHalfItself(const Profile& profile, const Info& info) {
    return profile.fp16_conversion_rounds_rte_with_denorms && !info.uses_fp16_denorms_flush;
}

// Or the conversion rounds that way without any mode (ConversionRoundsHalfItself).
bool CanRoundHalfNatively(const Profile& profile, const Info& info) {
    // The f16 type the conversion needs.
    if (!profile.support_float16) {
        return false;
    }
    if (ConversionRoundsHalfItself(profile, info)) {
        return true;
    }
    // support_fp16_rounding_rte includes shaderFloat16, which the f16 type needs.
    if (!profile.support_float_controls || profile.has_broken_fp16_float_controls ||
        !profile.support_fp16_rounding_rte || !profile.support_fp16_denorm_preserve ||
        !profile.fp16_float_controls_independent_of_fp32 || info.uses_fp16_denorms_flush) {
        return false;
    }
    if (profile.support_separate_denorm_behavior && profile.support_separate_rounding_mode) {
        return true;
    }
    // fp64 has to take the same modes, which match how the guest treats fp64 by default.
    return profile.fp16_float_controls_shared_with_fp64 && profile.support_fp64_rounding_rte &&
           profile.support_fp64_denorm_preserve;
}

// uvec4 a 32-lane subgroup in the software helpers' staging array: A's 16 rows and B's 8
// columns of 8 words, 2 uvec4 each.
constexpr u32 StagedVectorsPerWarp = 48;
// Build 12 takes route A for the software HMMA, so #2772's staged path below stays compiled but
// unused (kept as is for unifying with upstream later); clang warns on it under -Werror.
[[maybe_unused]] constexpr u32 StagedColumnsVector = 32;

// Whether every HMMA sits at the top level of the structured program, so that every lane of a warp
// reaches the subgroup barriers of the staged helper. Calls inside an If, or after a loop, keep
// the shuffles. From Eglantine PR 758 (EDEN_NX2_HMMA_SHARED_B, unmerged).
bool HasUniformMatrixCalls(const IR::Program& program) {
    const IR::AbstractSyntaxNode* last_call{};
    for (const auto& node : program.syntax_list) {
        if (node.type != IR::AbstractSyntaxNode::Type::Block) {
            continue;
        }
        for (const auto& inst : node.data.block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::TensorMulAdd) {
                last_call = &node;
            }
        }
    }
    if (!last_call) {
        return false;
    }
    u32 nesting{};
    for (const auto& node : program.syntax_list) {
        switch (node.type) {
        case IR::AbstractSyntaxNode::Type::Block:
            if (nesting) {
                for (const auto& inst : node.data.block->Instructions()) {
                    if (inst.GetOpcode() == IR::Opcode::TensorMulAdd) {
                        return false;
                    }
                }
            }
            if (&node == last_call) {
                return nesting == 0;
            }
            break;
        case IR::AbstractSyntaxNode::Type::If:
            ++nesting;
            break;
        case IR::AbstractSyntaxNode::Type::EndIf:
            if (nesting == 0) {
                return false;
            }
            --nesting;
            break;
        default:
            return false;
        }
    }
    return false;
}

// Whether the software helpers read their operands from a staging array in shared memory: each
// lane stores its six fragment words and reads the rows and columns it multiplies as four uvec4 a
// K=8 group, where 32 subgroup shuffles a call cost more (Apple GPUs: Ocarina's output network
// takes 47 ms through shuffles, 8 ms staged). Each warp must be one 32-lane subgroup, and a module
// with explicit workgroup layout would need the array in its Block layout, which no such host
// needs yet.
[[maybe_unused]] bool UsesStagedSoftwareHmma(const EmitContext& ctx, const IR::Program& program) {
    if (!ctx.profile.software_hmma_through_shared_memory || program.stage != Stage::Compute ||
        ctx.profile.max_subgroup_size != GUEST_WARP_LANES || ctx.uses_explicit_workgroup_layout ||
        program.workgroup_size[0] == 0 || program.workgroup_size[0] % GUEST_WARP_LANES != 0) {
        return false;
    }
    const u32 invocations = program.workgroup_size[0] * program.workgroup_size[1] *
                            program.workgroup_size[2];
    const u32 stage_bytes = invocations / GUEST_WARP_LANES * StagedVectorsPerWarp * 16;
    if (ctx.profile.max_compute_shared_memory_size != 0 &&
        program.shared_memory_size + stage_bytes > ctx.profile.max_compute_shared_memory_size) {
        return false;
    }
    return HasUniformMatrixCalls(program);
}

[[maybe_unused]] void DefineSoftwareHmmaStage(EmitContext& ctx, const IR::Program& program) {
    const u32 invocations = program.workgroup_size[0] * program.workgroup_size[1] *
                            program.workgroup_size[2];
    const Id array = ctx.TypeArray(
        ctx.U32[4], ctx.Const(invocations / GUEST_WARP_LANES * StagedVectorsPerWarp));
    ctx.software_hmma_stage = ctx.AddGlobalVariable(
        ctx.TypePointer(spv::StorageClass::Workgroup, array), spv::StorageClass::Workgroup);
    ctx.Name(ctx.software_hmma_stage, "hmma_stage");
    if (ctx.profile.supported_spirv >= 0x00010400) {
        ctx.interfaces.push_back(ctx.software_hmma_stage);
    }
    const Id input_u32 = ctx.TypePointer(spv::StorageClass::Input, ctx.U32[1]);
    ctx.tensor_subgroup_id = ctx.AddGlobalVariable(input_u32, spv::StorageClass::Input);
    ctx.Decorate(ctx.tensor_subgroup_id, spv::Decoration::BuiltIn, spv::BuiltIn::SubgroupId);
    ctx.interfaces.push_back(ctx.tensor_subgroup_id);
}
} // Anonymous namespace

std::optional<u32> ReserveCooperativeHmma8x8x8Scratch(const Profile& profile,
                                                      IR::Program& program) {
    // Each warp owns its area by SubgroupId and waits on subgroup barriers (WarpAreasHold), and
    // the rounding between the K halves converts to fp16 natively.
    if (!profile.support_cooperative_hmma_8x8x8 || !SupportsCooperativeHmma(program) ||
        !CanRoundHalfNatively(profile, program.info) || !WarpAreasHold(profile, program)) {
        return std::nullopt;
    }
    return ReserveHmmaScratch(profile, program, Hmma8x8x8WordsPerWarp);
}

namespace {
/// The SubgroupId input that names a warp's area of shared memory.
void DefineTensorSubgroupId(EmitContext& ctx) {
    ctx.AddCapability(spv::Capability::GroupNonUniform);
    const Id input_u32 = ctx.TypePointer(spv::StorageClass::Input, ctx.U32[1]);
    ctx.tensor_subgroup_id = ctx.AddGlobalVariable(input_u32, spv::StorageClass::Input);
    ctx.Decorate(ctx.tensor_subgroup_id, spv::Decoration::BuiltIn, spv::BuiltIn::SubgroupId);
    ctx.interfaces.push_back(ctx.tensor_subgroup_id);
}
} // Anonymous namespace

void DefineSoftwareMatrixFunctions(EmitContext& ctx, const IR::Program& program) {
    if (ctx.tensor_scratch_word) {
        if (ctx.tensor_scratch_8x8x8) {
            ctx.cooperative_hmma =
                DefineCooperativeHmma8x8x8Types(ctx, ctx.U32[1], ctx.profile.supported_spirv);
            // The fp16 rounding between the K halves (ReserveCooperativeHmma8x8x8Scratch checked
            // that it converts natively). No execution mode where the conversion rounds so itself.
            ctx.native_half_rounding = true;
            ctx.native_half_rounding_modes = !ConversionRoundsHalfItself(ctx.profile, program.info);
        } else {
            ctx.cooperative_hmma =
                DefineCooperativeHmmaTypes(ctx, ctx.U32[1], 16, ctx.profile.supported_spirv);
        }
        DefineTensorSubgroupId(ctx);
        return;
    }
    if (UsesCooperativeHmma(ctx.profile, program)) {
        ctx.cooperative_hmma =
            DefineCooperativeHmmaTypes(ctx, ctx.U32[1], 8, ctx.profile.supported_spirv);
    }
    std::array<bool, 2> needed{};
    for (const auto* block : program.blocks) {
        for (const auto& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::TensorMulAdd || inst.Flags<u32>() == 0) continue;
            const u32 depth = inst.Flags<u32>();
            if (depth != 8 && depth != 16) throw LogicError("Invalid software HMMA depth");
            if (depth == 16 && ctx.cooperative_hmma) continue;
            needed[depth == 16] = true;
        }
    }
    const bool staged = ctx.software_hmma_scratch_word.has_value();
    if (staged && (needed[0] || needed[1])) {
        DefineTensorSubgroupId(ctx);
    }
    for (u32 variant = 0; variant < 2; ++variant) {
        if (!needed[variant]) continue;
        ctx.AddCapability(spv::Capability::GroupNonUniform);
        if (!staged) {
            ctx.AddCapability(spv::Capability::GroupNonUniformShuffle);
        }
        if (!ctx.SupportsSubgroups() ||
            (!staged && ctx.profile.has_broken_spirv_subgroup_shuffle))
            throw NotImplementedException("Software HMMA requires subgroup shuffle support");
        const Id u32ty = ctx.U32[1], f32ty = ctx.F32[1];
        ctx.native_half_rounding = CanRoundHalfNatively(ctx.profile, program.info);
        // Where the conversion rounds that way by itself, no execution mode is declared: the
        // device reports them unsupported (VUID-RuntimeSpirv-shaderDenormPreserveFloat16-06296).
        ctx.native_half_rounding_modes =
            ctx.native_half_rounding && !ConversionRoundsHalfItself(ctx.profile, program.info);
        const Id f16ty = ctx.native_half_rounding ? ctx.TypeFloat(16) : Id{};
        if (ctx.native_half_rounding) {
            ctx.AddCapability(spv::Capability::Float16);
        }
        const auto imm = [&](u32 v) { return ctx.Const(v); };
        const auto add = [&](Id a, Id b) { return ctx.OpIAdd(u32ty, a, b); };
        const auto and_ = [&](Id a, u32 b) { return ctx.OpBitwiseAnd(u32ty, a, imm(b)); };
        const auto unpack = [&](Id v) { return ctx.OpUnpackHalf2x16(ctx.F32[2], v); };
        const auto round_half = [&](Id value) {
            if (ctx.native_half_rounding) {
                // Without NoContraction, RADV folds the conversion pair away and nothing rounds.
                const Id half = ctx.OpFConvert(f16ty, value);
                ctx.Decorate(half, spv::Decoration::NoContraction);
                const Id widened = ctx.OpFConvert(f32ty, half);
                ctx.Decorate(widened, spv::Decoration::NoContraction);
                return widened;
            }
            // Do not express the intermediate rounding as unpack(pack(value)): drivers may
            // eliminate that round trip. Round normal significands explicitly, ties to even;
            // half subnormals lie on the exactly representable 2^-24 grid.
            const Id bits = ctx.OpBitcast(u32ty, value);
            const Id magnitude = and_(bits, 0x7fffffffU);
            const Id tie = and_(ctx.OpShiftRightLogical(u32ty, magnitude, imm(13)), 1);
            const Id rounded = and_(add(add(magnitude, imm(0xfff)), tie), ~0x1fffU);
            const Id normal = ctx.OpSelect(u32ty,
                ctx.OpUGreaterThanEqual(ctx.U1, rounded, imm(0x47800000)), imm(0x7f800000), rounded);
            const Id scaled = ctx.OpFMul(f32ty, ctx.OpBitcast(f32ty, magnitude), ctx.Const(16777216.0f));
            const Id subnormal = ctx.OpBitcast(u32ty,
                ctx.OpFMul(f32ty, ctx.OpRoundEven(f32ty, scaled), ctx.Const(0x1p-24f)));
            const Id finite = ctx.OpSelect(u32ty,
                ctx.OpUGreaterThanEqual(ctx.U1, magnitude, imm(0x38800000)), normal, subnormal);
            const Id result = ctx.OpSelect(u32ty,
                ctx.OpUGreaterThanEqual(ctx.U1, magnitude, imm(0x7f800000)), magnitude, finite);
            return ctx.OpBitcast(f32ty, ctx.OpBitwiseOr(u32ty, result, and_(bits, 0x80000000)));
        };
        const Id type = ctx.TypeFunction(ctx.U32[2], ctx.U32[4], ctx.U32[2], ctx.U32[2]);
        const Id fn = ctx.OpFunction(ctx.U32[2], spv::FunctionControlMask::DontInline, type);
        ctx.software_matrix_functions[variant] = fn;
        const Id matrix_a = ctx.OpFunctionParameter(ctx.U32[4]);
        const Id matrix_b = ctx.OpFunctionParameter(ctx.U32[2]);
        const Id matrix_c = ctx.OpFunctionParameter(ctx.U32[2]);
        ctx.AddLabel();
        const Id counter = ctx.AddLocalVariable(ctx.TypePointer(spv::StorageClass::Function, u32ty),
                                           spv::StorageClass::Function);
        std::array<Id, 4> accumulators;
        for (auto& acc : accumulators)
            acc = ctx.AddLocalVariable(ctx.TypePointer(spv::StorageClass::Function, f32ty),
                                 spv::StorageClass::Function);
        std::array<Id, 8> inputs;
        for (u32 i = 0; i < 4; ++i)
            inputs[i] = ctx.OpCompositeExtract(u32ty, matrix_a, i);
        for (u32 i = 0; i < 2; ++i) {
            inputs[4 + i] = ctx.OpCompositeExtract(u32ty, matrix_b, i);
            inputs[6 + i] = ctx.OpCompositeExtract(u32ty, matrix_c, i);
        }
        for (u32 row = 0; row < 2; ++row) {
            const Id c = unpack(inputs[6 + row]);
            for (u32 col = 0; col < 2; ++col)
                ctx.OpStore(accumulators[row * 2 + col], ctx.OpCompositeExtract(f32ty, c, col));
        }
        ctx.OpStore(counter, imm(0));
        const Id lane = ctx.OpLoad(u32ty, ctx.subgroup_local_invocation_id);
        const Id warp_base = and_(lane, ~31U);
        const Id row_base = and_(lane, 28);
        const Id col_base = ctx.OpShiftLeftLogical(u32ty, and_(lane, 3), imm(3));
        const Id a_base = add(warp_base, row_base);
        const Id b_base = add(warp_base, col_base);
        // Staged: this lane's A and B words go to its warp's slots, and the words of other lanes
        // are read from there. Lane indices stay within the warp (32 lanes, SubgroupId = warp).
        // The subgroup barriers assume what hardware HMMA requires too: the whole warp executes
        // it together, from uniform control flow (HmmaInConvergedFlow).
        Id warp_slots{};
        if (staged) {
            // Clamped to the workgroup's warps, so that a subgroup layout other than the one
            // measured stays within the area instead of reaching memory beyond it.
            // At least one warp: ReserveSoftwareHmmaScratch takes 32 to 1024 invocations.
            const u32 last_warp =
                static_cast<u32>(WorkgroupInvocations(program) / GUEST_WARP_LANES) - 1;
            const Id warp = ctx.OpUMin(u32ty, ctx.OpLoad(u32ty, ctx.tensor_subgroup_id),
                                       imm(last_warp));
            warp_slots = add(imm(*ctx.software_hmma_scratch_word),
                             ctx.OpIMul(u32ty, warp, imm(SoftwareHmmaWordsPerWarp)));
            const Id own = add(warp_slots, and_(lane, 31));
            for (u32 i = 0; i < SoftwareHmmaWordsPerLane; ++i) {
                ctx.StoreShared(SharedWord(ctx, add(own, imm(i * GUEST_WARP_LANES))), inputs[i]);
            }
            SubgroupBarrier(ctx);
        }
        // Word `slot` (0-3 A, 4-5 B) of lane `source`, as a shuffle or from the staged slots,
        // where `slot_offset` is slot * 32.
        const auto fetch = [&](Id value, Id slot_offset, Id source) {
            if (!staged) {
                return ctx.OpGroupNonUniformShuffle(u32ty, imm(3), value, source);
            }
            const Id word = add(add(warp_slots, slot_offset), and_(source, 31));
            return ctx.LoadShared(u32ty, SharedWord(ctx, word));
        };
        // Unrolling a K=8 group lets its shuffles overlap, which latency-bound small dispatches
        // need; unrolling all of K=16 raises register pressure and slows large dispatches.
        const auto emit_group = [&](auto pick) {
            for (u32 component = 0; component < 4; ++component) {
                const Id b = pick(inputs[4], inputs[5]);
                const Id b_slot = pick(imm(4 * GUEST_WARP_LANES), imm(5 * GUEST_WARP_LANES));
                std::array<Id, 2> bs;
                for (u32 col = 0; col < 2; ++col)
                    bs[col] = unpack(fetch(b, b_slot, add(b_base, imm(component + col * 4))));
                for (u32 row = 0; row < 2; ++row) {
                    const Id as = unpack(fetch(pick(inputs[row], inputs[row + 2]),
                                               pick(imm(row * GUEST_WARP_LANES),
                                                    imm((row + 2) * GUEST_WARP_LANES)),
                                               add(a_base, imm(component))));
                    for (u32 col = 0; col < 2; ++col) {
                        Id value = ctx.OpLoad(f32ty, accumulators[row * 2 + col]);
                        for (u32 half = 0; half < 2; ++half) {
                            value = ctx.OpFma(f32ty, ctx.OpCompositeExtract(f32ty, as, half),
                                              ctx.OpCompositeExtract(f32ty, bs[col], half), value);
                            ctx.Decorate(value, spv::Decoration::NoContraction);
                        }
                        ctx.OpStore(accumulators[row * 2 + col], value);
                    }
                }
            }
            // HMMA.F16 rounds after each K=8 group, including the midpoint of K=16.
            for (const Id accumulator : accumulators)
                ctx.OpStore(accumulator, round_half(ctx.OpLoad(f32ty, accumulator)));
        };
        if (variant == 0) {
            emit_group([](Id low, Id) { return low; });
        } else {
            const Id header = ctx.OpLabel(), body = ctx.OpLabel(), next = ctx.OpLabel(),
                     end = ctx.OpLabel();
            ctx.OpBranch(header);
            ctx.AddLabel(header);
            const Id group = ctx.OpLoad(u32ty, counter);
            const Id more = ctx.OpULessThan(ctx.U1, group, imm(2));
            ctx.OpLoopMerge(end, next, spv::LoopControlMask::DontUnroll);
            ctx.OpBranchConditional(more, body, end);
            ctx.AddLabel(body);
            const Id upper = ctx.OpIEqual(ctx.U1, group, imm(1));
            emit_group([&](Id low, Id high) { return ctx.OpSelect(u32ty, upper, high, low); });
            ctx.OpBranch(next);
            ctx.AddLabel(next);
            ctx.OpStore(counter, add(group, imm(1)));
            ctx.OpBranch(header);
            ctx.AddLabel(end);
        }
        if (staged) {
            // The next HMMA of the warp writes the slots again.
            SubgroupBarrier(ctx);
        }
        std::array<Id, 2> packed;
        for (u32 row = 0; row < 2; ++row)
            packed[row] = ctx.OpPackHalf2x16(u32ty, ctx.OpCompositeConstruct(ctx.F32[2],
                ctx.OpLoad(f32ty, accumulators[row * 2]), ctx.OpLoad(f32ty, accumulators[row * 2 + 1])));
        ctx.OpReturnValue(ctx.OpCompositeConstruct(ctx.U32[2], packed[0], packed[1]));
        ctx.OpFunctionEnd();
    }
}

Id EmitTensorMulAdd(EmitContext& ctx, IR::Inst* inst, Id a, Id b, Id c) {
    const u32 depth = inst->Flags<u32>();
    if (depth != 8 && depth != 16) {
        throw NotImplementedException("Unsupported matrix multiply depth");
    }
    if (ctx.tensor_scratch_word && ctx.tensor_scratch_8x8x8) {
        return EmitCooperative8x8x8TensorMulAdd(ctx, *ctx.cooperative_hmma,
                                                *ctx.tensor_scratch_word, depth, a, b, c);
    }
    if (ctx.tensor_scratch_word) {
        return EmitCooperativeTensorMulAdd(ctx, *ctx.cooperative_hmma, *ctx.tensor_scratch_word, a,
                                           b, c);
    }
    if (depth == 16 && ctx.cooperative_hmma) {
        return EmitCooperativeHmma(ctx, *ctx.cooperative_hmma, ctx.U32[1], ctx.U32[2], a, b, c);
    }
    return ctx.OpFunctionCall(ctx.U32[2], ctx.software_matrix_functions[depth == 16], a, b, c);
}

void PatchCooperativeHmma(std::vector<u32>& code, const CooperativeHmmaTypes& types) {
    const auto is_matrix{[&](u32 id) {
        return id == types.matrix_a.value || id == types.matrix_b.value ||
               id == types.matrix_c.value;
    }};
    std::vector<u32> products;
    for (size_t offset = 5; offset < code.size();) {
        const u32 word_count{code[offset] >> 16};
        if (word_count == 0) {
            return;
        }
        const auto opcode{static_cast<spv::Op>(code[offset] & 0xFFFFu)};
        std::optional<spv::Op> replacement;
        if (opcode == spv::Op::OpTypeStruct && is_matrix(code[offset + 1])) {
            replacement = spv::Op::OpTypeCooperativeMatrixKHR;
        } else if (opcode == spv::Op::OpSelect && code[offset + 1] == types.matrix_c.value) {
            replacement = spv::Op::OpCooperativeMatrixMulAddKHR;
            products.push_back(code[offset + 2]);
        } else if (opcode == spv::Op::OpLoad && is_matrix(code[offset + 1])) {
            replacement = spv::Op::OpCooperativeMatrixLoadKHR;
        } else if (opcode == spv::Op::OpStore && word_count == 7 &&
                   std::ranges::find(products, code[offset + 2]) != products.end()) {
            replacement = spv::Op::OpCooperativeMatrixStoreKHR;
        }
        if (replacement) {
            code[offset] = (code[offset] & 0xFFFF0000u) | static_cast<u32>(*replacement);
        }
        offset += word_count;
    }
}

std::vector<u32> EmitCooperativeHmmaTest(u32 spirv_version) {
    Sirit::Module module{spirv_version};
    module.AddCapability(spv::Capability::Shader);
    module.AddCapability(spv::Capability::GroupNonUniform);

    const Id void_type{module.TypeVoid()};
    const Id u32_type{module.TypeUInt(32)};
    const Id u32x2_type{module.TypeVector(u32_type, 2)};
    const Id u32x4_type{module.TypeVector(u32_type, 4)};
    const CooperativeHmmaTypes types{
        DefineCooperativeHmmaTypes(module, u32_type, 8, spirv_version)};

    const Id words_type{module.TypeRuntimeArray(u32_type)};
    module.Decorate(words_type, spv::Decoration::ArrayStride, 4U);
    const Id block_type{module.TypeStruct(words_type)};
    module.Decorate(block_type, spv::Decoration::Block);
    module.MemberDecorate(block_type, 0U, spv::Decoration::Offset, 0U);
    const Id buffer{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::StorageBuffer, block_type),
        spv::StorageClass::StorageBuffer)};
    module.Decorate(buffer, spv::Decoration::DescriptorSet, 0U);
    module.Decorate(buffer, spv::Decoration::Binding, 0U);
    const Id lane_variable{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::Input, u32_type), spv::StorageClass::Input)};
    module.Decorate(lane_variable, spv::Decoration::BuiltIn,
                    spv::BuiltIn::SubgroupLocalInvocationId);
    const Id word_pointer{module.TypePointer(spv::StorageClass::StorageBuffer, u32_type)};
    const Id zero{module.Constant(u32_type, 0U)};

    const Id main{module.OpFunction(void_type, spv::FunctionControlMask::MaskNone,
                                    module.TypeFunction(void_type))};
    module.AddLabel();
    const Id base{module.OpIMul(u32_type, module.OpLoad(u32_type, lane_variable),
                                module.Constant(u32_type, COOPERATIVE_HMMA_TEST_LANE_WORDS))};
    const auto word_at{[&](u32 index) {
        return module.OpAccessChain(word_pointer, buffer, zero,
                                    module.OpIAdd(u32_type, base,
                                                  module.Constant(u32_type, index)));
    }};
    const auto load{[&](u32 index) { return module.OpLoad(u32_type, word_at(index)); }};
    const Id a{module.OpCompositeConstruct(u32x4_type, load(0), load(1), load(2), load(3))};
    const Id b{module.OpCompositeConstruct(u32x2_type, load(4), load(5))};
    const Id c{module.OpCompositeConstruct(u32x2_type, load(6), load(7))};
    const Id d{EmitCooperativeHmma(module, types, u32_type, u32x2_type, a, b, c)};
    module.OpStore(word_at(8), module.OpCompositeExtract(u32_type, d, 0U));
    module.OpStore(word_at(9), module.OpCompositeExtract(u32_type, d, 1U));
    module.OpReturn();
    module.OpFunctionEnd();

    // Since SPIR-V 1.4 the interface lists every global the entry point uses.
    std::vector<Id> interfaces{lane_variable};
    if (spirv_version >= 0x00010400U) {
        interfaces.push_back(buffer);
    }
    module.AddEntryPoint(spv::ExecutionModel::GLCompute, main, "main", interfaces);
    module.AddExecutionMode(main, spv::ExecutionMode::LocalSize, GUEST_WARP_LANES, 1U, 1U);

    std::vector<u32> code{module.Assemble()};
    PatchCooperativeHmma(code, types);
    return code;
}

std::vector<u32> EmitCooperativeHmma8x8x8Test(const Profile& profile) {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;
    program.stage = Stage::Compute;
    program.workgroup_size = {COOPERATIVE_HMMA_8X8X8_TEST_LANES, 1, 1};
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    program.info.uses_subgroup_invocation_id = true;
    program.info.uses_local_invocation_id = true;
    program.info.used_storage_buffer_types = IR::Type::U32;
    program.info.storage_buffers_descriptors.push_back({
        .cbuf_index = 0,
        .cbuf_offset = 0,
        .count = 1,
        .is_written = true,
    });

    IR::IREmitter ir{block};
    const IR::U32 base{ir.IMul(ir.LocalInvocationIdX(),
                               ir.Imm32(COOPERATIVE_HMMA_TEST_LANE_WORDS * u32{sizeof(u32)}))};
    const auto offset{[&](u32 word) { return ir.IAdd(base, ir.Imm32(word * u32{sizeof(u32)})); }};
    std::array<IR::U32, 8> registers;
    for (u32 word = 0; word < registers.size(); ++word) {
        const auto load{block.PrependNewInst(block.end(), IR::Opcode::LoadStorage32,
                                             {ir.Imm32(0), offset(word)})};
        registers[word] = IR::U32{IR::Value{&*load}};
    }
    const IR::Value d{ir.TensorMulAdd(
        ir.CompositeConstruct(registers[0], registers[1], registers[2], registers[3]),
        ir.CompositeConstruct(registers[4], registers[5]),
        ir.CompositeConstruct(registers[6], registers[7]), 16)};
    for (u32 index = 0; index < 2; ++index) {
        block.AppendNewInst(IR::Opcode::WriteStorage32,
                            {ir.Imm32(0), offset(8 + index), ir.CompositeExtract(d, index)});
    }

    std::vector<u32> code{EmitSPIRV(profile, program)};
    if (!program.info.uses_cooperative_matrix ||
        program.shared_memory_size !=
            COOPERATIVE_HMMA_8X8X8_TEST_LANES / GUEST_WARP_LANES * Hmma8x8x8WordsPerWarp *
                sizeof(u32)) {
        throw LogicError("The profile does not run HMMA on 8x8x8 cooperative matrices");
    }
    return code;
}

std::vector<u32> EmitSubgroupLayoutProbe(u32 spirv_version, u32 x, u32 y, u32 z) {
    if (spirv_version < 0x00010300U) {
        throw LogicError("The subgroup layout probe needs SPIR-V 1.3");
    }
    Sirit::Module module{spirv_version};
    module.AddCapability(spv::Capability::Shader);
    module.AddCapability(spv::Capability::GroupNonUniform);
    module.SetMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);

    const Id void_type{module.TypeVoid()};
    const Id u32_type{module.TypeUInt(32)};
    const Id words_type{module.TypeRuntimeArray(u32_type)};
    module.Decorate(words_type, spv::Decoration::ArrayStride, 4U);
    const Id block_type{module.TypeStruct(words_type)};
    module.Decorate(block_type, spv::Decoration::Block);
    module.MemberDecorate(block_type, 0U, spv::Decoration::Offset, 0U);
    const Id buffer{module.AddGlobalVariable(
        module.TypePointer(spv::StorageClass::StorageBuffer, block_type),
        spv::StorageClass::StorageBuffer)};
    module.Decorate(buffer, spv::Decoration::DescriptorSet, 0U);
    module.Decorate(buffer, spv::Decoration::Binding, 0U);
    const Id input_pointer{module.TypePointer(spv::StorageClass::Input, u32_type)};
    const auto input{[&](spv::BuiltIn builtin) {
        const Id variable{module.AddGlobalVariable(input_pointer, spv::StorageClass::Input)};
        module.Decorate(variable, spv::Decoration::BuiltIn, builtin);
        return variable;
    }};
    const Id index_variable{input(spv::BuiltIn::LocalInvocationIndex)};
    const Id size_variable{input(spv::BuiltIn::SubgroupSize)};
    const Id id_variable{input(spv::BuiltIn::SubgroupId)};
    const Id lane_variable{input(spv::BuiltIn::SubgroupLocalInvocationId)};
    const auto constant{[&](u32 value) { return module.Constant(u32_type, value); }};

    const Id main{module.OpFunction(void_type, spv::FunctionControlMask::MaskNone,
                                    module.TypeFunction(void_type))};
    module.AddLabel();
    const auto shifted{[&](Id variable, u32 shift) {
        return module.OpShiftLeftLogical(u32_type, module.OpLoad(u32_type, variable),
                                         constant(shift));
    }};
    Id word{module.OpBitwiseOr(u32_type, constant(SUBGROUP_PROBE_VALID),
                               module.OpLoad(u32_type, size_variable))};
    word = module.OpBitwiseOr(u32_type, word, shifted(id_variable, 8));
    word = module.OpBitwiseOr(u32_type, word, shifted(lane_variable, 16));
    const Id pointer{module.OpAccessChain(
        module.TypePointer(spv::StorageClass::StorageBuffer, u32_type), buffer, constant(0),
        module.OpLoad(u32_type, index_variable))};
    module.OpStore(pointer, word);
    module.OpReturn();
    module.OpFunctionEnd();

    // Since SPIR-V 1.4 the interface lists every global the entry point uses.
    std::vector<Id> interfaces{index_variable, size_variable, id_variable, lane_variable};
    if (spirv_version >= 0x00010400U) {
        interfaces.push_back(buffer);
    }
    module.AddEntryPoint(spv::ExecutionModel::GLCompute, main, "main", interfaces);
    module.AddExecutionMode(main, spv::ExecutionMode::LocalSize, x, y, z);
    return module.Assemble();
}

} // namespace Shader::Backend::SPIRV
