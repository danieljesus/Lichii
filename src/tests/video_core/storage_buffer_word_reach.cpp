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
#include <catch2/generators/catch_generators.hpp>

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
    explicit HandWrittenEnvironment(std::vector<u64> code_, bool native_)
        : code{std::move(code_)}, native{native_} {
        stage = Shader::Stage::Compute;
        start_address = 0;
    }

    bool IsNativeProgram() const override {
        return native;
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
    bool native;
};

struct Translated {
    std::vector<u32> storage_buffer_offsets;
    std::size_t blocks{};
    u64 visits{};
    u64 atomic_high_visits{};
    u64 native_visits{};
};

Translated Translate(std::vector<u64> words, bool native) {
    HandWrittenEnvironment env{std::move(words), native};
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
                      .atomic_high_visits = Shader::Optimization::LastAtomicHighVisits(),
                      .native_visits = Shader::Optimization::LastNativeCandidateVisits()};
    for (const auto& descriptor : program.info.storage_buffers_descriptors) {
        result.storage_buffer_offsets.push_back(descriptor.cbuf_offset);
    }
    return result;
}

/// Has the address walks build their sets once they have visited `visits` instructions in a
/// program (0: at once), for as long as it lives
class SkipAfter {
public:
    explicit SkipAfter(u64 visits)
        : previous{Shader::Optimization::SetAddressWalkVisitsBeforeReach(visits)} {}
    ~SkipAfter() {
        Shader::Optimization::SetAddressWalkVisitsBeforeReach(previous);
    }
    SkipAfter(const SkipAfter&) = delete;
    SkipAfter& operator=(const SkipAfter&) = delete;

private:
    u64 previous;
};

} // Anonymous namespace

TEST_CASE("Address walks skip what reaches no constant buffer word",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // 8 calls: 256 copies of the loop, each atomic's address carried through the loop phis of
    // every copy before it. Walking them all visits each earlier phi again for every atomic.
    const bool native{GENERATE(false, true)};
    SECTION("skipping from the start") {
        const SkipAfter skip{0};
        const Translated translated{Translate(LoopTail({}, 8), native)};
        CAPTURE(native, translated.blocks);
        CHECK(translated.blocks > 1000);
        // No address reaches a constant buffer word, nor a high half a word or a carry, so the
        // walks visit nothing.
        CHECK(translated.visits == 0);
        CHECK(translated.atomic_high_visits == 0);
        // Nor a pointer source, for a native program's candidates.
        CHECK(translated.native_visits == 0);
        CHECK(translated.storage_buffer_offsets.empty());
    }
    SECTION("skipping once the walks have visited a thousand instructions") {
        // Without the sets, the walks visit every earlier copy again for every atomic.
        Translated never;
        {
            const SkipAfter skip{~u64{0}};
            never = Translate(LoopTail({}, 8), native);
        }
        const SkipAfter skip{1000};
        const Translated translated{Translate(LoopTail({}, 8), native)};
        CAPTURE(native, never.visits, never.atomic_high_visits, never.native_visits,
                translated.visits, translated.atomic_high_visits, translated.native_visits);
        // Each kind of walk gets past the threshold, builds its set and then visits nothing more:
        // a small part of what it visits without.
        const auto lazily = [](u64 visits, u64 without) {
            return visits >= 1000 && visits <= without / 16;
        };
        CHECK(lazily(translated.visits, never.visits));
        CHECK(lazily(translated.atomic_high_visits, never.atomic_high_visits));
        if (native) {
            CHECK(lazily(translated.native_visits, never.native_visits));
        }
        CHECK(translated.storage_buffer_offsets.empty());
        CHECK(never.storage_buffer_offsets.empty());
    }
}

TEST_CASE("Address walks still find the constant buffer pointer through the same loops",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // The same shape with the atomic's first address loaded from c0[0x110] (low) and c0[0x114]
    // (high): every copy's address reaches that pointer through the loop phis.
    const bool native{GENERATE(false, true)};
    const Translated walked{Translate(LoopTail({LoadLow, LoadHigh}, 4), native)};
    const SkipAfter skip{0};
    const Translated translated{Translate(LoopTail({LoadLow, LoadHigh}, 4), native)};
    CAPTURE(native, translated.blocks, translated.visits, translated.atomic_high_visits,
            translated.native_visits);
    CHECK(translated.visits > 0);
    CHECK(translated.atomic_high_visits > 0);
    CHECK((translated.native_visits > 0) == native);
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
    HandWrittenEnvironment env{{}, false};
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
    const SkipAfter skip{0};
    const std::vector<u32> skipping{PostOrderOnlyKernelStore()};
    CAPTURE(walked, skipping);
    CHECK(walked == std::vector<u32>{0x178});
    CHECK(skipping == walked);
}

namespace {

class NativeEnvironment final : public Shader::Environment {
public:
    NativeEnvironment() {
        stage = Shader::Stage::Compute;
    }
    bool IsNativeProgram() const override {
        return true;
    }
    bool IsCbufStorageBufferPointer(u32, u32 offset) override {
        return offset < 0x200;
    }
    u64 ReadInstruction(u32) override {
        return 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return {};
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
};

/// A native program of one block whose first global store takes the low address `make(ir, cycle)`
/// builds; `cycle` is a phi at the top of the block whose only input is itself. A second store
/// binds c0[0x110].
struct NativeStore {
    Shader::ObjectPool<Shader::IR::Inst> pool;
    Shader::IR::Block block{pool};
    Shader::IR::Program program;
    Shader::IR::Inst* store{};
    std::vector<u32> bound;  ///< Bound constant buffer offsets, in binding order
    std::vector<u32> routed; ///< The store's route, as constant buffer offsets; empty if none
    u64 visits{};

    template <typename Make>
    explicit NativeStore(Make&& make) {
        namespace IR = Shader::IR;
        block.AppendNewInst(IR::Opcode::Phi, {});
        IR::Inst* const cycle{&block.back()};
        cycle->SetFlags(IR::Type::U32);
        cycle->AddPhiOperand(&block, IR::Value{cycle});
        IR::IREmitter ir{block};
        const IR::U32 low{make(ir, IR::U32{IR::Value{cycle}})};
        // A high word no low candidate pairs with: the candidates decide.
        const IR::U32 high{ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x300))};
        ir.WriteGlobal32(IR::U64{ir.PackUint2x32(ir.CompositeConstruct(low, high))}, ir.Imm32(1));
        store = &block.Instructions().back();
        // A store through c0[0x110] alone binds a buffer the first store's route leaves out.
        ir.WriteGlobal32(IR::U64{ir.PackUint2x32(
                             ir.CompositeConstruct(ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x110)),
                                                   ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x114))))},
                         ir.Imm32(2));
        program.stage = Shader::Stage::Compute;
        program.workgroup_size = {1, 1, 1};
        program.blocks = {&block};
        program.post_order_blocks = {&block};
        program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                               {{}, IR::AbstractSyntaxNode::Type::Return}};
        Shader::HostTranslateInfo host{};
        host.min_ssbo_alignment = 16;
        host.support_int64 = true;
        NativeEnvironment env;
        Shader::Optimization::GlobalMemoryToStorageBufferPass(env, program, host);
        visits = Shader::Optimization::LastNativeCandidateVisits();
        for (const auto& descriptor : program.info.storage_buffers_descriptors) {
            bound.push_back(descriptor.cbuf_offset);
        }
        if (program.global_memory_route.contains(store)) {
            for (const u32 index :
                 program.global_memory_routes.at(program.global_memory_route.at(store))) {
                routed.push_back(program.info.storage_buffers_descriptors[index].cbuf_offset);
            }
        }
    }
};

Shader::IR::U32 Word(Shader::IR::IREmitter& ir, u32 offset) {
    return ir.GetCbuf(ir.Imm32(0), ir.Imm32(offset));
}

Shader::IR::U1 Flag(Shader::IR::IREmitter& ir, u32 offset) {
    return ir.INotEqual(Word(ir, offset), ir.Imm32(0));
}

} // Anonymous namespace

namespace {

/// A native program with a block the translator dropped from its lists, holding an operandless phi
/// as SSA leaves one there. The first store's address is a phi of c0[0x100] or c0[0x108] (on the
/// path from the entry) and of that operandless phi; a second store goes through c0[0x110].
struct DroppedBlockNativeStore {
    Shader::ObjectPool<Shader::IR::Inst> pool;
    Shader::IR::Block entry{pool};
    Shader::IR::Block dropped{pool};
    Shader::IR::Block merge{pool};
    Shader::IR::Program program;
    Shader::IR::Inst* store{};

    DroppedBlockNativeStore() {
        namespace IR = Shader::IR;
        entry.SetOrder(0);
        dropped.SetOrder(1);
        merge.SetOrder(2);
        dropped.AppendNewInst(IR::Opcode::Phi, {});
        IR::Inst* const undefined{&dropped.back()};
        undefined->SetFlags(IR::Type::U32);
        IR::IREmitter head{entry};
        const IR::U32 both{head.Select(Flag(head, 0x200), Word(head, 0x100), Word(head, 0x108))};
        merge.AppendNewInst(IR::Opcode::Phi, {});
        IR::Inst* const address{&merge.back()};
        address->SetFlags(IR::Type::U32);
        address->AddPhiOperand(&entry, both);
        address->AddPhiOperand(&dropped, IR::Value{undefined});
        IR::IREmitter ir{merge};
        ir.WriteGlobal32(IR::U64{ir.PackUint2x32(
                             ir.CompositeConstruct(IR::U32{IR::Value{address}}, Word(ir, 0x300)))},
                         ir.Imm32(1));
        store = &merge.Instructions().back();
        ir.WriteGlobal32(
            IR::U64{ir.PackUint2x32(ir.CompositeConstruct(Word(ir, 0x110), Word(ir, 0x114)))},
            ir.Imm32(2));
        program.stage = Shader::Stage::Compute;
        program.workgroup_size = {1, 1, 1};
        program.blocks = {&entry, &merge};
        program.post_order_blocks = {&merge, &entry};
        program.syntax_list = {{{.block = &entry}, IR::AbstractSyntaxNode::Type::Block},
                               {{.block = &merge}, IR::AbstractSyntaxNode::Type::Block},
                               {{}, IR::AbstractSyntaxNode::Type::Return}};
        Shader::HostTranslateInfo host{};
        host.min_ssbo_alignment = 16;
        host.support_int64 = true;
        NativeEnvironment env;
        Shader::Optimization::GlobalMemoryToStorageBufferPass(env, program, host);
    }

    std::vector<u32> Bound() const {
        std::vector<u32> offsets;
        for (const auto& descriptor : program.info.storage_buffers_descriptors) {
            offsets.push_back(descriptor.cbuf_offset);
        }
        return offsets;
    }

    std::vector<u32> Routed() const {
        std::vector<u32> offsets;
        if (program.global_memory_route.contains(store)) {
            for (const u32 index :
                 program.global_memory_routes.at(program.global_memory_route.at(store))) {
                offsets.push_back(program.info.storage_buffers_descriptors[index].cbuf_offset);
            }
        }
        return offsets;
    }
};

/// Builds the program twice, with the walks as they were (these programs are far too small for the
/// pass to build its sets) and skipping from the start, and expects the same bound buffers and
/// route from both
template <typename Make>
void CheckBothWays(const Make& make, const std::vector<u32>& bound,
                   const std::vector<u32>& routed) {
    {
        const NativeStore walked{make};
        CHECK(walked.bound == bound);
        CHECK(walked.routed == routed);
    }
    const SkipAfter skip{0};
    const NativeStore skipping{make};
    CHECK(skipping.visits > 0);
    CHECK(skipping.bound == bound);
    CHECK(skipping.routed == routed);
}

} // Anonymous namespace

// What reaches no pointer source takes the program's answer instead of being walked; each case
// expects the answer the walk gives without skipping.

TEST_CASE("A native address through a value that reaches no pointer is not complete",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // A multiplication is not followed: every path through it is one the search cannot see.
    CheckBothWays(
        [](Shader::IR::IREmitter& ir, const Shader::IR::U32&) {
            const Shader::IR::U32 both{
                ir.Select(Flag(ir, 0x200), Word(ir, 0x100), Word(ir, 0x108))};
            return Shader::IR::U32{
                ir.Select(Flag(ir, 0x204), both, ir.IMul(Word(ir, 0x208), ir.Imm32(3)))};
        },
        {0x100, 0x108, 0x110}, {});
}

TEST_CASE("A native address through a phi cycle with no other input is complete",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // The cycle reaches no pointer source, and as the walk's greatest fixed point it is complete:
    // the store is routed among its two pointers alone.
    CheckBothWays(
        [](Shader::IR::IREmitter& ir, const Shader::IR::U32& cycle) {
            const Shader::IR::U32 both{
                ir.Select(Flag(ir, 0x200), Word(ir, 0x100), Word(ir, 0x108))};
            return Shader::IR::U32{ir.Select(Flag(ir, 0x204), both, cycle)};
        },
        {0x100, 0x108, 0x110}, {0x100, 0x108});
}

TEST_CASE("Native candidates on both sides of what reaches no pointer are bound and routed",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // c0[0x118] is found before the offsets that reach no pointer, c0[0x100] and c0[0x108] after.
    // (The bound buffers and routes are sorted sets: they do not show the order of the search.)
    CheckBothWays(
        [](Shader::IR::IREmitter& ir, const Shader::IR::U32&) {
            const Shader::IR::U32 lane{ir.LocalInvocationIdX()};
            const Shader::IR::U32 first{ir.IAdd(Word(ir, 0x118), ir.IMul(lane, ir.Imm32(4)))};
            const Shader::IR::U32 later{
                ir.Select(Flag(ir, 0x204), ir.IAdd(ir.IMul(lane, ir.Imm32(8)), Word(ir, 0x100)),
                          Word(ir, 0x108))};
            return Shader::IR::U32{ir.Select(Flag(ir, 0x200), first, later)};
        },
        {0x100, 0x108, 0x110, 0x118}, {0x100, 0x108, 0x118});
}

TEST_CASE("A native value cleared after its user was checked clears the user",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // The offset is found first through the addition that also holds a pointer (complete either
    // way), and again, deeper, as one value of a select: the select is checked before the offset
    // is cleared, and must be checked again.
    CheckBothWays(
        [](Shader::IR::IREmitter& ir, const Shader::IR::U32&) {
            const Shader::IR::U32 offset{ir.IMul(Word(ir, 0x208), ir.Imm32(3))};
            const Shader::IR::U32 with_pointer{ir.IAdd(Word(ir, 0x100), offset)};
            const Shader::IR::U32 either{ir.Select(Flag(ir, 0x204), offset, Word(ir, 0x108))};
            const Shader::IR::U32 deeper{ir.IAdd(either, ir.Imm32(8))};
            return Shader::IR::U32{ir.Select(Flag(ir, 0x200), with_pointer, deeper)};
        },
        {0x100, 0x108, 0x110}, {});
}

TEST_CASE("A native value that reaches no pointer through two additions is not complete",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // Neither addition reaches a pointer source: with the sets, their answer is the program's,
    // where the outer addition is checked before the inner one is cleared.
    CheckBothWays(
        [](Shader::IR::IREmitter& ir, const Shader::IR::U32&) {
            const Shader::IR::U32 both{
                ir.Select(Flag(ir, 0x200), Word(ir, 0x100), Word(ir, 0x108))};
            const Shader::IR::U32 inner{ir.IAdd(ir.IMul(ir.LocalInvocationIdX(), ir.Imm32(3)),
                                                ir.Imm32(8))};
            return Shader::IR::U32{ir.Select(Flag(ir, 0x204), both, ir.IAdd(inner, ir.Imm32(8)))};
        },
        {0x100, 0x108, 0x110}, {});
}

TEST_CASE("A native address through an operandless phi of a dropped block is complete",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // The operandless phi is in neither program.blocks nor post_order_blocks. As the walk's
    // greatest fixed point it is complete (no input says otherwise), so the first store is routed
    // among c0[0x100] and c0[0x108] alone.
    const DroppedBlockNativeStore walked;
    CHECK(walked.Bound() == std::vector<u32>{0x100, 0x108, 0x110});
    CHECK(walked.Routed() == std::vector<u32>{0x100, 0x108});
    const SkipAfter skip{0};
    const DroppedBlockNativeStore skipping;
    CHECK(skipping.Bound() == walked.Bound());
    CHECK(skipping.Routed() == walked.Routed());
}
