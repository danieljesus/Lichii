// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The storage buffer pass looks for the constant buffer words summed into each global address.
// Once its walks have visited many instructions in a program, they skip what reaches no word, so a
// program whose addresses reach none, yet go back through every earlier copy of an inlined
// function, no longer costs time quadratic in its blocks. Addresses that do reach a word through
// such a chain are still walked to it. The programs are written by hand from the instruction
// encodings: calls to the next instruction (each inlined at every call, so the tail is copied 2^n
// times), then a loop around a global atomic that overwrites the register its address is read from.

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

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
    std::vector<u32> bindless_offsets; ///< Those that hold a bindless constant buffer descriptor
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
        if (descriptor.is_bindless_cbuf) {
            result.bindless_offsets.push_back(descriptor.cbuf_offset);
        }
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
    CHECK(walked.bindless_offsets.empty());
    CHECK(translated.bindless_offsets.empty());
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

namespace {

/// A store through the pointer at c0[0x110] (high word c0[0x114]) whose low word goes through a
/// chain of `length` Identity instructions, as ConstantPropagation leaves a select of selects whose
/// conditions it folded. Returns the bound constant buffer offsets and the Identity instructions
/// the universe's build looked through.
std::pair<std::vector<u32>, u64> IdentityChainStore(u32 length) {
    namespace IR = Shader::IR;
    Shader::ObjectPool<IR::Inst> pool{length + 64};
    IR::Block block{pool};
    IR::IREmitter ir{block};
    IR::Value low{ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x110))};
    for (u32 i = 0; i < length; ++i) {
        block.AppendNewInst(IR::Opcode::Identity, {low});
        low = IR::Value{&block.back()};
    }
    ir.WriteGlobal32(IR::U64{ir.PackUint2x32(ir.CompositeConstruct(
                         IR::U32{low}, ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x114))))},
                     ir.Imm32(1));
    IR::Program program;
    program.stage = Shader::Stage::Compute;
    program.workgroup_size = {1, 1, 1};
    program.blocks = {&block};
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
    return {offsets, Shader::Optimization::LastIdentitySteps()};
}

} // Anonymous namespace

TEST_CASE("The address walks' universe looks through each Identity once",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // Following each argument's chain to its end would take about length^2 / 2 steps.
    constexpr u32 length{4096};
    const SkipAfter skip{0};
    const auto [offsets, steps] = IdentityChainStore(length);
    CAPTURE(steps);
    CHECK(offsets == std::vector<u32>{0x110});
    CHECK(steps > 0);
    CHECK(steps <= length);
}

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
    explicit NativeEnvironment(bool native_ = true) : native{native_} {
        stage = Shader::Stage::Compute;
    }
    bool IsNativeProgram() const override {
        return native;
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

private:
    bool native;
};

/// A native program of one block whose first global store takes the low address `make(ir, cycle)`
/// builds; `cycle` is a phi at the top of the block whose only input is itself. A second store
/// binds c0[0x110]. With `native` false, the same program as a non-native one.
struct NativeStore {
    Shader::ObjectPool<Shader::IR::Inst> pool;
    Shader::IR::Block block{pool};
    Shader::IR::Program program;
    Shader::IR::Inst* store{};
    std::vector<u32> bound;    ///< Bound constant buffer offsets, in binding order
    std::vector<u32> bindless; ///< Those that hold a bindless constant buffer descriptor
    std::vector<u32> routed; ///< The store's route, as constant buffer offsets; empty if none
    std::vector<u32> route;  ///< The same, as descriptor indices
    std::vector<Shader::StorageBufferDescriptor> descriptors; ///< Those of `bound`, whole
    u64 visits{};

    template <typename Make>
    explicit NativeStore(Make&& make, bool native = true) {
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
        NativeEnvironment env{native};
        Shader::Optimization::GlobalMemoryToStorageBufferPass(env, program, host);
        visits = Shader::Optimization::LastNativeCandidateVisits();
        for (const auto& descriptor : program.info.storage_buffers_descriptors) {
            descriptors.push_back(descriptor);
            bound.push_back(descriptor.cbuf_offset);
            if (descriptor.is_bindless_cbuf) {
                bindless.push_back(descriptor.cbuf_offset);
            }
        }
        if (program.global_memory_route.contains(store)) {
            for (const u32 index :
                 program.global_memory_routes.at(program.global_memory_route.at(store))) {
                route.push_back(index);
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
/// pass to build its sets) and skipping from the start, and expects the same bound buffers, all
/// read from c0 itself, and the same route from both
template <typename Make>
void CheckBothWays(const Make& make, const std::vector<u32>& bound,
                   const std::vector<u32>& routed) {
    const NativeStore walked{make};
    CHECK(walked.bound == bound);
    CHECK(walked.bindless.empty());
    CHECK(walked.routed == routed);
    CHECK(std::ranges::all_of(walked.descriptors, [](const auto& descriptor) {
        return descriptor.cbuf_index == 0 && descriptor.indirect_offset == ~0U;
    }));
    const SkipAfter skip{0};
    const NativeStore skipping{make};
    CHECK(skipping.visits > 0);
    CHECK(skipping.bound == bound);
    CHECK(skipping.bindless.empty());
    CHECK(skipping.routed == routed);
    CHECK((skipping.descriptors == walked.descriptors));
    CHECK(skipping.route == walked.route);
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

TEST_CASE("A native address through an addition over identities reaches its pointer",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // The addition's argument is the end of a chain whose earlier links are already resolved when
    // the universe reaches it. A native program has no other search to fall back on: if the chain
    // lost the pointer, the store would stay unbound.
    const auto bound = [] {
        namespace IR = Shader::IR;
        Shader::ObjectPool<IR::Inst> pool;
        IR::Block block{pool};
        IR::IREmitter ir{block};
        IR::Value low{ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x110))};
        for (u32 i = 0; i < 8; ++i) {
            block.AppendNewInst(IR::Opcode::Identity, {low});
            low = IR::Value{&block.back()};
        }
        const IR::U32 address{ir.IAdd(IR::U32{low}, ir.Imm32(16))};
        ir.WriteGlobal32(IR::U64{ir.PackUint2x32(ir.CompositeConstruct(
                             address, ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x114))))},
                         ir.Imm32(1));
        IR::Program program;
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
        std::vector<u32> offsets;
        for (const auto& descriptor : program.info.storage_buffers_descriptors) {
            offsets.push_back(descriptor.cbuf_offset);
        }
        return offsets;
    };
    const std::vector<u32> walked{bound()};
    const SkipAfter skip{0};
    const std::vector<u32> skipping{bound()};
    CHECK(walked == std::vector<u32>{0x110});
    CHECK(skipping == walked);
}

namespace {

/// A chain of `length` Identity instructions over an immediate, and for each link a select under a
/// condition that is no immediate and a constant buffer read at that offset; then a store through
/// c0[0x110] + 8 (and, if `atomic`, a global atomic through c0[0x110] + 16, whose high half adds
/// zero, so that the atomic high half's set is built). Returns the Identity instructions the pass
/// looked through with the sets built at once, and the bound offsets. The chain is made from its
/// far end, so building it does not follow it.
std::pair<u64, std::vector<u32>> SelectsAtDepth(u32 length, bool native, bool atomic) {
    namespace IR = Shader::IR;
    Shader::ObjectPool<IR::Inst> pool{length * 3 + 64};
    IR::Block block{pool};
    IR::IREmitter ir{block};
    const IR::U32 pointer_low{ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x110))};
    const IR::U32 pointer_high{ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x114))};
    const IR::U1 condition{ir.INotEqual(ir.GetCbuf(ir.Imm32(0), ir.Imm32(0x300)), ir.Imm32(0))};
    std::vector<IR::Inst*> links;
    for (u32 i = 0; i < length; ++i) {
        block.AppendNewInst(IR::Opcode::UndefU32, {});
        links.push_back(&block.back());
    }
    for (IR::Inst* const link : links) {
        block.AppendNewInst(IR::Opcode::SelectU32, {condition, IR::Value{link}, ir.Imm32(0)});
        block.AppendNewInst(IR::Opcode::GetCbufU32, {ir.Imm32(1), IR::Value{link}});
    }
    for (u32 i = length; i-- > 0;) {
        links[i]->ReplaceUsesWith(i == 0 ? IR::Value{u32{0x40}} : IR::Value{links[i - 1]});
    }
    if (atomic) {
        const IR::U32 low{ir.IAdd(pointer_low, ir.Imm32(16))};
        const IR::U32 high{ir.IAdd(pointer_high, ir.Imm32(0))};
        static_cast<void>(ir.GlobalAtomicIAdd(
            IR::U64{ir.PackUint2x32(ir.CompositeConstruct(low, high))}, ir.Imm32(1)));
    }
    ir.WriteGlobal32(IR::U64{ir.PackUint2x32(
                         ir.CompositeConstruct(ir.IAdd(pointer_low, ir.Imm32(8)), pointer_high))},
                     ir.Imm32(1));
    IR::Program program;
    program.stage = Shader::Stage::Compute;
    program.workgroup_size = {1, 1, 1};
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    Shader::HostTranslateInfo host{};
    host.min_ssbo_alignment = 16;
    host.support_int64 = true;
    NativeEnvironment native_env;
    HandWrittenEnvironment env{{}, false};
    Shader::Optimization::GlobalMemoryToStorageBufferPass(
        native ? static_cast<Shader::Environment&>(native_env) : env, program, host);
    std::vector<u32> offsets;
    for (const auto& descriptor : program.info.storage_buffers_descriptors) {
        offsets.push_back(descriptor.cbuf_offset);
    }
    return {Shader::Optimization::LastIdentitySteps(), offsets};
}

} // Anonymous namespace

TEST_CASE("The address walks' sets read each select of an Identity chain once",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // The word sets ask whether each constant buffer read's offset is an immediate, the atomic high
    // half's set whether each select's values are, and a native program's set combines each
    // select's inputs. Asking the instructions' own arguments again would look through each link's
    // chain to its end: about length^2 / 2 steps, against one per link for the universe's build.
    constexpr u32 length{32768};
    const bool native{GENERATE(false, true)};
    const SkipAfter skip{0};
    const auto [steps, offsets] = SelectsAtDepth(length, native, !native);
    CAPTURE(native, steps);
    CHECK(offsets == std::vector<u32>{0x110});
    CHECK(steps <= length);
}

namespace {

/// The constant buffer offsets a one-block program binds, translated with the sets built at once
template <typename Make>
std::vector<u32> BoundWithSetsAtOnce(bool native, Make&& make) {
    namespace IR = Shader::IR;
    Shader::ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::IREmitter ir{block};
    make(ir);
    IR::Program program;
    program.stage = Shader::Stage::Compute;
    program.workgroup_size = {1, 1, 1};
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    Shader::HostTranslateInfo host{};
    host.min_ssbo_alignment = 16;
    host.support_int64 = true;
    NativeEnvironment native_env;
    HandWrittenEnvironment env{{}, false};
    const SkipAfter skip{0};
    Shader::Optimization::GlobalMemoryToStorageBufferPass(
        native ? static_cast<Shader::Environment&>(native_env) : env, program, host);
    std::vector<u32> offsets;
    for (const auto& descriptor : program.info.storage_buffers_descriptors) {
        offsets.push_back(descriptor.cbuf_offset);
    }
    return offsets;
}

} // Anonymous namespace

TEST_CASE("The atomic high half's set takes a carry as a target",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // A native atomic through the pointer at c0[0x240], which is unmapped, plus 0x1c carried into
    // its high word: it keeps its buffer only if the walk of its high half finds the carry.
    const auto bound = BoundWithSetsAtOnce(true, [](Shader::IR::IREmitter& ir) {
        namespace IR = Shader::IR;
        const IR::U32 pointer_low{Word(ir, 0x240)};
        const IR::U32 low{ir.IAdd(pointer_low, ir.Imm32(0x1c))};
        const IR::U1 carry{ir.ILessThan(low, pointer_low, false)};
        const IR::U32 high{
            ir.IAdd(Word(ir, 0x244), IR::U32{ir.Select(carry, ir.Imm32(1), ir.Imm32(0))})};
        static_cast<void>(ir.GlobalAtomicIAdd(
            IR::U64{ir.PackUint2x32(ir.CompositeConstruct(low, high))}, ir.Imm32(1)));
    });
    CHECK(bound == std::vector<u32>{0x240});
}

TEST_CASE("The word set takes an extract of a constant buffer pair as a word",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // A native atomic through the 64-bit pointer at c1[0x240], read whole and split. The pointer
    // is unmapped, so the atomic keeps its buffer only through the pair the walks find from the
    // extracted words.
    const auto bound = BoundWithSetsAtOnce(true, [](Shader::IR::IREmitter& ir) {
        namespace IR = Shader::IR;
        const IR::Value pointer{ir.GetCbuf(ir.Imm32(1), ir.Imm32(0x240), 64, false)};
        const IR::U32 low{ir.CompositeExtract(pointer, 0)};
        const IR::U32 high{ir.CompositeExtract(pointer, 1)};
        static_cast<void>(ir.GlobalAtomicIAdd(
            IR::U64{ir.PackUint2x32(ir.CompositeConstruct(low, high))}, ir.Imm32(1)));
    });
    CHECK(bound == std::vector<u32>{0x240});
}

TEST_CASE("A native address's search reads only the operands its completeness depends on",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // Selects of selects, all under one condition behind a chain of Identity instructions. The
    // completeness of a select depends on its two values, never on its condition: resolving each
    // select's condition would look through the whole chain once per select.
    constexpr u32 selects{512};
    constexpr u32 chain{512};
    const auto run = [&] {
        namespace IR = Shader::IR;
        Shader::ObjectPool<IR::Inst> pool{selects + chain + 64};
        IR::Block block{pool};
        IR::IREmitter ir{block};
        IR::Value condition{ir.INotEqual(Word(ir, 0x200), ir.Imm32(0))};
        for (u32 i = 0; i < chain; ++i) {
            block.AppendNewInst(IR::Opcode::Identity, {condition});
            condition = IR::Value{&block.back()};
        }
        IR::U32 address{Word(ir, 0x100)};
        for (u32 i = 0; i < selects; ++i) {
            address = IR::U32{ir.Select(IR::U1{condition}, address, Word(ir, 0x108))};
        }
        ir.WriteGlobal32(IR::U64{ir.PackUint2x32(ir.CompositeConstruct(address, Word(ir, 0x300)))},
                         ir.Imm32(1));
        IR::Program program;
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
        std::vector<u32> offsets;
        for (const auto& descriptor : program.info.storage_buffers_descriptors) {
            offsets.push_back(descriptor.cbuf_offset);
        }
        return std::pair{offsets, Shader::Optimization::LastIdentitySteps()};
    };
    const auto [walked, walked_steps] = run();
    const SkipAfter skip{0};
    const auto [skipping, skipping_steps] = run();
    CAPTURE(walked_steps, skipping_steps);
    CHECK(walked == std::vector<u32>{0x100, 0x108});
    CHECK(skipping == walked);
    // The universe's build looks through the chain once. The search, whose operands are counted
    // too, never: no value it follows is behind the chain.
    CHECK(walked_steps == 0);
    CHECK(skipping_steps <= chain);
}

TEST_CASE("A native address's search counts the identities before each value of a select",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // Both values of the select are behind a chain of Identity instructions. The chains differ in
    // length, so the count shows which of them was followed without counting it, or twice.
    constexpr u32 first_chain{300};
    constexpr u32 second_chain{500};
    const auto run = [&] {
        namespace IR = Shader::IR;
        const NativeStore store{[&](IR::IREmitter& ir, const IR::U32&) {
            const auto behind = [&](IR::Value value, u32 length) {
                for (u32 i = 0; i < length; ++i) {
                    ir.block->AppendNewInst(IR::Opcode::Identity, {value});
                    value = IR::Value{&ir.block->back()};
                }
                return IR::U32{value};
            };
            const IR::U32 first{behind(Word(ir, 0x100), first_chain)};
            const IR::U32 second{behind(Word(ir, 0x108), second_chain)};
            return IR::U32{ir.Select(Flag(ir, 0x200), first, second)};
        }};
        return std::pair{store.routed, Shader::Optimization::LastIdentitySteps()};
    };
    const auto [walked, walked_steps] = run();
    const SkipAfter skip{0};
    const auto [skipping, skipping_steps] = run();
    CHECK(walked == std::vector<u32>{0x100, 0x108});
    CHECK(skipping == walked);
    // The search looks through each chain once, and so does the universe's build.
    CHECK(walked_steps == first_chain + second_chain);
    CHECK(skipping_steps == 2 * (first_chain + second_chain));
}

namespace {

/// CheckBothWays, and the same program as a non-native one, whose answers come from the other
/// searches: there the two ways must agree
template <typename Make>
void CheckBothWaysAt(bool native, const Make& make, const std::vector<u32>& bound,
                     const std::vector<u32>& routed) {
    const NativeStore walked{make, native};
    if (native) {
        CHECK(walked.bound == bound);
        CHECK(walked.routed == routed);
    }
    const SkipAfter skip{0};
    const NativeStore skipping{make, native};
    CAPTURE(native, walked.bound, walked.routed, skipping.bound, skipping.routed);
    CHECK((skipping.visits > 0) == native);
    CHECK(skipping.bound == walked.bound);
    CHECK(skipping.bindless == walked.bindless);
    CHECK(skipping.routed == walked.routed);
    // Their constant buffers, indirect offsets and the rest, which the offsets don't show
    CHECK((skipping.descriptors == walked.descriptors));
    CHECK(skipping.route == walked.route);
}

/// A buffer bound or routed among: its constant buffer offset, the offset its pointer is loaded
/// from in the memory that offset points to (~0 if none), and whether the constant buffer holds a
/// bindless constant buffer descriptor there instead of a pointer
struct Buffer {
    u32 offset{};
    u32 indirect{~0U};
    bool bindless{};

    bool operator==(const Buffer&) const = default;
};

std::string Show(const std::vector<Buffer>& buffers) {
    std::string text;
    for (const auto& [offset, indirect, bindless] : buffers) {
        text += fmt::format("{}{:#x}", text.empty() ? "" : " ", offset);
        if (indirect != ~0U) {
            text += fmt::format("+[{:#x}]", indirect);
        }
        if (bindless) {
            text += " bindless";
        }
    }
    return text;
}

/// global_memory_routes' "A table pointer assigned under the access's predicate", with the access
/// under the predicate that assigns the table pointer. The access's low address is a select of a
/// phi cycle, which reaches no pointer source, and of the pointer loaded from the table (from this
/// lane, or broadcast from another). The cycle comes first in the search, and in its walk for the
/// table loads reached from another lane, whose table pointer the access's predicate says nothing
/// about.
struct TableThroughOutside {
    std::vector<Buffer> bound;
    std::vector<Buffer> routed; ///< Empty if the access is not routed
    std::vector<Shader::StorageBufferDescriptor> descriptors; ///< Those of `bound`, whole

    TableThroughOutside(bool native, bool broadcast) {
        namespace IR = Shader::IR;
        Shader::ObjectPool<IR::Inst> pool{256};
        IR::Block entry{pool};
        IR::Block definition{pool};
        IR::Block merge{pool};
        IR::Block access{pool};
        IR::Block exit{pool};
        IR::Program program;
        program.stage = Shader::Stage::Compute;
        program.workgroup_size = {1, 1, 1};
        program.blocks = {&entry, &definition, &merge, &access, &exit};
        program.post_order_blocks = {&exit, &access, &merge, &definition, &entry};
        for (u32 index = 0; index < program.blocks.size(); ++index) {
            program.blocks[index]->SetOrder(index);
        }
        entry.AddBranch(&definition);
        entry.AddBranch(&merge);
        definition.AddBranch(&merge);
        merge.AddBranch(&access);
        merge.AddBranch(&exit);
        access.AddBranch(&exit);
        const auto address = [](IR::IREmitter& ir, const IR::U32& low, const IR::U32& high) {
            return IR::U64{ir.PackUint2x32(ir.CompositeConstruct(low, high))};
        };
        const auto phi = [](IR::Block& block) {
            block.AppendNewInst(IR::Opcode::Phi, {});
            IR::Inst* const inst{&block.back()};
            inst->SetFlags(IR::Type::U32);
            return inst;
        };
        IR::IREmitter start{entry};
        start.WriteGlobal32(address(start, Word(start, 0x110), Word(start, 0x114)),
                            start.Imm32(1));
        const IR::U1 predicate{
            start.ILessThan(start.LocalInvocationIdX(), start.Imm32(16), false)};
        const IR::U1 update_guard{start.ConditionRef(predicate)};
        // The register held a float (0.5) on the path that does not assign the table pointer.
        IR::IREmitter update{definition};
        const IR::U32 table_low{Word(update, 0x180)};
        const IR::U32 table_high{Word(update, 0x184)};
        IR::Inst* const low{phi(merge)};
        IR::Inst* const high{phi(merge)};
        low->AddPhiOperand(&entry, start.Imm32(0x3f000000));
        low->AddPhiOperand(&definition, table_low);
        high->AddPhiOperand(&entry, start.Imm32(0));
        high->AddPhiOperand(&definition, table_high);
        IR::IREmitter select{merge};
        const IR::U1 access_guard{select.ConditionRef(predicate)};
        IR::Inst* const cycle{phi(access)};
        cycle->AddPhiOperand(&access, IR::Value{cycle});
        IR::IREmitter load{access};
        const IR::Value entry_words{load.LoadGlobal64(
            IR::U64{load.IAdd(address(load, IR::U32{IR::Value{low}}, IR::U32{IR::Value{high}}),
                              load.Imm64(u64{0x20}))})};
        const IR::U32 loaded_low{load.CompositeExtract(entry_words, 0)};
        const IR::U32 pointer_low{
            broadcast ? load.ShuffleIndex(loaded_low, load.Imm32(0), load.Imm32(31), load.Imm32(0))
                      : loaded_low};
        const IR::U32 pointer_high{load.CompositeExtract(entry_words, 1)};
        const IR::U32 access_low{load.Select(Flag(load, 0x200), IR::U32{IR::Value{cycle}},
                                             load.IAdd(pointer_low, load.Imm32(16)))};
        load.WriteGlobal32(address(load, access_low, pointer_high), load.Imm32(7));
        IR::Inst* const store{&access.Instructions().back()};
        program.syntax_list = {
            {.data{.block = &entry}, .type = IR::AbstractSyntaxNode::Type::Block},
            {.data{.if_node{update_guard, &definition, &merge}},
             .type = IR::AbstractSyntaxNode::Type::If},
            {.data{.block = &definition}, .type = IR::AbstractSyntaxNode::Type::Block},
            {.data{.end_if{&merge}}, .type = IR::AbstractSyntaxNode::Type::EndIf},
            {.data{.block = &merge}, .type = IR::AbstractSyntaxNode::Type::Block},
            {.data{.if_node{access_guard, &access, &exit}},
             .type = IR::AbstractSyntaxNode::Type::If},
            {.data{.block = &access}, .type = IR::AbstractSyntaxNode::Type::Block},
            {.data{.end_if{&exit}}, .type = IR::AbstractSyntaxNode::Type::EndIf},
            {.data{.block = &exit}, .type = IR::AbstractSyntaxNode::Type::Block},
            {{}, IR::AbstractSyntaxNode::Type::Return},
        };
        Shader::HostTranslateInfo host{};
        host.min_ssbo_alignment = 16;
        host.support_int64 = true;
        NativeEnvironment env{native};
        Shader::Optimization::GlobalMemoryToStorageBufferPass(env, program, host);
        descriptors.assign(program.info.storage_buffers_descriptors.begin(),
                           program.info.storage_buffers_descriptors.end());
        for (const auto& descriptor : descriptors) {
            bound.push_back(
                {descriptor.cbuf_offset, descriptor.indirect_offset, descriptor.is_bindless_cbuf});
        }
        if (program.global_memory_route.contains(store)) {
            for (const u32 index :
                 program.global_memory_routes.at(program.global_memory_route.at(store))) {
                routed.push_back({descriptors[index].cbuf_offset,
                                  descriptors[index].indirect_offset,
                                  descriptors[index].is_bindless_cbuf});
            }
        }
    }
};

} // Anonymous namespace

TEST_CASE("A table pointer behind what reaches no pointer is still loaded from another lane",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // The cycle is skipped, with the sets, in the walk that marks table loads reached from
    // another lane: what reaches no pointer source reaches no table load either. The walk goes on
    // past it to the broadcast, whose table pointer may be the float on another lane: the access
    // is not routed. Loaded on its own lane, under the predicate that assigns it, the table
    // pointer routes the access among the one buffer it points into.
    const bool native{GENERATE(false, true)};
    const bool broadcast{GENERATE(false, true)};
    const TableThroughOutside walked{native, broadcast};
    const SkipAfter skip{0};
    const TableThroughOutside skipping{native, broadcast};
    CAPTURE(native, broadcast, Show(walked.bound), Show(walked.routed), Show(skipping.bound),
            Show(skipping.routed));
    if (native) {
        CHECK(walked.routed == (broadcast ? std::vector<Buffer>{}
                                          : std::vector<Buffer>{{0x180, 0x20}}));
    }
    CHECK(skipping.bound == walked.bound);
    CHECK(skipping.routed == walked.routed);
    CHECK((skipping.descriptors == walked.descriptors));
}

TEST_CASE("A native address through a shuffle reaches its pointers and keeps its completeness",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // A pointer made uniform (R2UR) on both sides of a select: one shuffles a select of two
    // pointers, the search's way to them; the other shuffles the phi cycle, which reaches no
    // pointer source and, as the walk's greatest fixed point, is complete. With the sets that
    // shuffle takes the program's answer, through the shuffle's own rule.
    const bool native{GENERATE(false, true)};
    CheckBothWaysAt(
        native,
        [](Shader::IR::IREmitter& ir, const Shader::IR::U32& cycle) {
            const auto broadcast = [&ir](const Shader::IR::U32& value) {
                return ir.ShuffleIndex(value, ir.Imm32(0), ir.Imm32(31), ir.Imm32(0));
            };
            const Shader::IR::U32 both{
                ir.Select(Flag(ir, 0x204), Word(ir, 0x100), Word(ir, 0x108))};
            return Shader::IR::U32{ir.Select(Flag(ir, 0x200), broadcast(both), broadcast(cycle))};
        },
        {0x100, 0x108, 0x110}, {0x100, 0x108});
}

TEST_CASE("A native root peeled onto what reaches no pointer finds nothing, and one not peeled "
          "finds its pointers",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // A first store's address adds an offset (no pointer node) to the low word of a pair that is
    // a phi of itself: its search starts from the pair, peeled from the addition and the extract,
    // which reaches no pointer source. With the sets the search answers at once, without a walk;
    // either way the store is left unbound. The routed store adds the phi cycle to a select of two
    // pointers: both are pointer nodes, so its search starts from the addition, not from the
    // cycle it could be peeled onto.
    const bool native{GENERATE(false, true)};
    CheckBothWaysAt(
        native,
        [](Shader::IR::IREmitter& ir, const Shader::IR::U32& cycle) {
            namespace IR = Shader::IR;
            IR::Block& block{*ir.block};
            IR::Inst* const pair{&*block.PrependNewInst(block.begin(), IR::Opcode::Phi)};
            pair->SetFlags(IR::Type::U32x2);
            pair->AddPhiOperand(&block, IR::Value{pair});
            const IR::U32 peeled{ir.IAdd(IR::U32{ir.CompositeExtract(IR::Value{pair}, 0)},
                                         ir.IMul(ir.LocalInvocationIdX(), ir.Imm32(4)))};
            ir.WriteGlobal32(
                IR::U64{ir.PackUint2x32(ir.CompositeConstruct(peeled, Word(ir, 0x308)))},
                ir.Imm32(3));
            const IR::U32 both{
                ir.Select(Flag(ir, 0x204), Word(ir, 0x100), Word(ir, 0x108))};
            return ir.IAdd(cycle, both);
        },
        {0x100, 0x108, 0x110}, {0x100, 0x108});
}

TEST_CASE("A bindless constant buffer load is bound with and without the walks' sets",
          "[shader][storage_buffer][storage_buffer_word_reach]") {
    // A load through the bindless constant buffer descriptor at c17[0x540] (an Ampere cx[URn]
    // read), whose address is shifted and masked from the descriptor's two words, in a program with
    // a native store through a select, or a phi, of two pointers and a cycle that reaches none. The
    // descriptor is taken from the address's own shape and must not depend on the sets, nor the
    // store's candidates on it.
    const bool native{GENERATE(false, true)};
    const bool through_phi{GENERATE(false, true)};
    CAPTURE(native, through_phi);
    const auto make = [through_phi](Shader::IR::IREmitter& ir, const Shader::IR::U32& cycle) {
        namespace IR = Shader::IR;
        const IR::Value pair{ir.GetCbuf(ir.Imm32(17), ir.Imm32(0x540), 64, false)};
        const IR::U32 lo{ir.CompositeExtract(pair, 0)};
        const IR::U32 hi{ir.CompositeExtract(pair, 1)};
        const IR::U32 high{
            ir.BitwiseOr(ir.ShiftLeftLogical(ir.BitwiseAnd(hi, ir.Imm32(0x1fff)), ir.Imm32(4)),
                         ir.ShiftRightLogical(lo, ir.Imm32(28)))};
        const IR::U64 base{
            ir.PackUint2x32(ir.CompositeConstruct(ir.ShiftLeftLogical(lo, ir.Imm32(4)), high))};
        static_cast<void>(ir.LoadGlobal32(IR::U64{ir.IAdd(base, ir.Imm64(u64{0x18}))}));
        const IR::U32 later{ir.Select(Flag(ir, 0x204), cycle, Word(ir, 0x108))};
        if (!through_phi) {
            return IR::U32{ir.Select(Flag(ir, 0x200), Word(ir, 0x100), later)};
        }
        IR::Block& block{*ir.block};
        IR::Inst* const phi{&*block.PrependNewInst(block.begin(), IR::Opcode::Phi)};
        phi->SetFlags(IR::Type::U32);
        phi->AddPhiOperand(&block, Word(ir, 0x100));
        phi->AddPhiOperand(&block, later);
        return IR::U32{IR::Value{phi}};
    };
    const auto run = [&](u64 visits) {
        const SkipAfter skip{visits};
        const NativeStore store{make, native};
        const auto loads =
            std::ranges::count(store.block.Instructions(), Shader::IR::Opcode::LoadStorage32,
                               &Shader::IR::Inst::GetOpcode);
        CHECK(loads == 1);
        CHECK(store.bindless == std::vector<u32>{0x540});
        for (const auto& descriptor : store.descriptors) {
            CAPTURE(descriptor.cbuf_offset);
            CHECK(descriptor.cbuf_index == (descriptor.is_bindless_cbuf ? 17U : 0U));
            CHECK(descriptor.indirect_offset == ~0U);
        }
        if (native) {
            CHECK(store.bound == std::vector<u32>{0x100, 0x108, 0x110, 0x540});
            CHECK(store.routed == std::vector<u32>{0x100, 0x108});
        }
        return std::tuple{store.bound, store.route, store.descriptors};
    };
    const auto never{run(~u64{0})};
    const auto always{run(0)};
    CAPTURE(std::get<0>(never), std::get<1>(never), std::get<0>(always), std::get<1>(always));
    CHECK((always == never));
}
