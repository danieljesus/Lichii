// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "vulkan_test_device.h"

namespace {
using namespace Shader;
using Ampere::Instruction;

constexpr Instruction Exit{{0x794d, 0, 0x03800000, 0}};
constexpr Instruction Base{{0x00067ab9, 0x168 << 6, 0xa00, 0}};
constexpr Instruction Move(u32 dest, u32 value) {
    return {{0x7802 | (dest << 16), value, 0xf00, 0}};
}
constexpr Instruction Store(u32 reg, bool wide, s32 offset, u32 order = 7, u32 size = 4) {
    return {{0x7986 | (reg << 24), 4 | (static_cast<u32>(offset) << 8),
             0x08100106 | (size << 9) | (order << 13) | (u32{wide} << 26), 0}};
}
constexpr Instruction Cas(bool wide) {
    return {{0x0c0473a9, 8, 0x001ee10a | (u32{wide} << 10), 0}};
}

class ComputeEnvironment final : public Environment {
public:
    explicit ComputeEnvironment(std::span<const u64> words, u32 threads_) : threads{threads_} {
        stage = Stage::Compute;
        for (const u64 word : words) {
            if (code.size() % 4 == 0) {
                code.push_back(0x001f8000fc0007e0);
            }
            code.push_back(word);
        }
    }
    u64 ReadInstruction(u32 address) override {
        return code.at(address / 8);
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    TextureType ReadTextureType(u32) override {
        return TextureType::Color2D;
    }
    TexturePixelFormat ReadTexturePixelFormat(u32) override {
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
        return {threads, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    bool HasNativeInstructions() const override {
        return true;
    }
    bool IsNativeProgram() const override {
        return true;
    }
    std::optional<ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    std::vector<u64> code;
    u32 threads;
};

std::vector<u32> Compile(std::span<const Instruction> code, u32 threads, bool atomics = true,
                         bool int64 = true, bool alias = true) {
    const auto lowered = Ampere::LowerToMaxwell(code);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    ComputeEnvironment env{lowered.instructions, threads};
    ObjectPool<Maxwell::Flow::Block> flows;
    Maxwell::Flow::CFG cfg{env, flows, 0};
    ObjectPool<IR::Inst> insts;
    ObjectPool<IR::Block> blocks;
    HostTranslateInfo host{};
    host.min_ssbo_alignment = 16;
    host.support_int64 = int64;
    auto program = Maxwell::TranslateProgram(insts, blocks, env, cfg, host);
    REQUIRE(program.info.storage_buffers_descriptors.size() == 1);
    REQUIRE(program.info.storage_buffers_descriptors.front().is_written);
    Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.unified_descriptor_binding = true;
    profile.support_descriptor_aliasing = alias;
    profile.min_ssbo_alignment = 16;
    profile.support_int64 = int64;
    profile.support_int64_atomics = atomics;
    return Backend::SPIRV::EmitSPIRV(profile, program);
}

constexpr std::array<VkDescriptorSetLayoutBinding, 2> Bindings{{
    {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
}};
constexpr std::array<VkDescriptorUpdateTemplateEntry, 2> Updates{{
    {0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 0, sizeof(Vulkan::DescriptorUpdateEntry)},
    {1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, sizeof(Vulkan::DescriptorUpdateEntry),
     sizeof(Vulkan::DescriptorUpdateEntry)},
}};
using Words = std::array<u32, 8>;

struct Dispatch : Vulkan::ComputePass {
    Dispatch(const Vulkan::Device& gpu, Vulkan::Scheduler& scheduler, Vulkan::DescriptorPool& pool,
             std::span<const u32> code)
        : ComputePass(gpu, scheduler, pool, Bindings, Updates,
                      {.uniform_buffers = 1, .storage_buffers = 1, .score = 2}, {}, code) {}

    void Run(Vulkan::Scheduler& scheduler, Words& data) {
        Vulkan::MemoryAllocator allocator{device};
        Vulkan::ComputePassDescriptorQueue queue{
            device, Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE};
        auto constants = allocator.CreateBuffer({.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                                 .size = 4096,
                                                 .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT},
                                                Vulkan::MemoryUsage::Upload);
        auto buffer = allocator.CreateBuffer({.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                              .size = sizeof(data),
                                              .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT},
                                             Vulkan::MemoryUsage::Download);
        constexpr u64 address = 0x123400001000;
        std::memcpy(constants.Mapped().data() + 0x168, &address, sizeof(address));
        std::memcpy(buffer.Mapped().data(), data.data(), sizeof(data));
        constants.Flush();
        buffer.Flush();
        queue.Acquire(scheduler, 2);
        queue.AddBuffer(*constants, 0, 4096);
        queue.AddBuffer(*buffer, 0, sizeof(data));
        const void* descriptors = queue.UpdateData();
        scheduler.Record([this, descriptors](Vulkan::vk::CommandBuffer cmd) {
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptors);
            cmd.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
            cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmd.Dispatch(1, 1, 1);
            cmd.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                                VkMemoryBarrier{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                                .dstAccessMask = VK_ACCESS_HOST_READ_BIT});
        });
        scheduler.Finish();
        buffer.Invalidate();
        std::memcpy(data.data(), buffer.Mapped().data(), sizeof(data));
    }
};

Words Run(const Vulkan::Device& gpu, std::span<const u32> code, Words data) {
    Vulkan::StateTracker state;
    Vulkan::Scheduler scheduler{gpu, state};
    Vulkan::DescriptorPool pool{gpu, scheduler};
    Dispatch pass{gpu, scheduler, pool, code};
    pass.Run(scheduler, data);
    return data;
}

TEST_CASE("Strong uniform global stores add the register and signed displacement",
          "[video_core][ampere][strong_global]") {
    VideoCore::Tests::VulkanTestDevice test;
    const std::array code{Base,
                          Move(2, 12),
                          Move(3, 0),
                          Move(4, 1),
                          Store(255, false, 0),
                          Move(4, 2),
                          Store(255, false, 4),
                          Move(4, 3),
                          Store(2, false, -4),
                          Move(4, 4),
                          Store(2, true, 0),
                          Move(4, 5),
                          Move(5, 6),
                          Store(2, true, 4, 7, 5),
                          Exit};
    const auto words = Compile(code, 1);
    bool coherent = false;
    for (size_t i = 5; i < words.size(); i += words[i] >> 16) {
        if ((words[i] & 0xffff) == static_cast<u32>(spv::Op::OpMemberDecorate) &&
            words[i + 3] == static_cast<u32>(spv::Decoration::Coherent)) {
            coherent = true;
        }
    }
    CHECK(coherent);
    CHECK(Run(*test.device, words, {}) == Words{1, 2, 3, 4, 5, 6});
}

constexpr auto CasProgram(bool wide) {
    constexpr Instruction Address{{0xff0c7b82, 0x168 << 6, 0xa00, 0}};
    constexpr Instruction ThreadId{{0x000a7919, 0, 0x2100, 0}};
    constexpr Instruction LaneOffset{{0x0a027824, 8, 0x078e00ff, 0}};
    const Instruction result{{0x02007986, 4 | (16 << 8), 0x0810a906 | (u32{wide} << 9), 0}};
    return std::array{Base,         Address,   Move(8, 42), Move(9, 99), ThreadId,
                      Move(11, 17), Cas(wide), LaneOffset,  result,      Exit};
}

TEST_CASE("Only one lane wins a global compare exchange and both see the old value",
          "[video_core][ampere][strong_global]") {
    VideoCore::Tests::VulkanTestDevice test;
    for (const bool wide : {false, true}) {
        CAPTURE(wide);
        if (wide && (!test.device->IsExtShaderAtomicInt64Supported() ||
                     !test.device->IsShaderInt64Supported() ||
                     !test.device->IsDescriptorAliasingSupported())) {
            SKIP("No 64-bit buffer atomics");
        }
        const auto words = Compile(CasProgram(wide), 2, wide);
        size_t atomics = 0;
        for (size_t i = 5; i < words.size(); i += words[i] >> 16) {
            if ((words[i] & 0xffff) == static_cast<u32>(spv::Op::OpAtomicCompareExchange)) {
                ++atomics;
            }
        }
        REQUIRE(atomics == 1);
        const Words success = Run(*test.device, words, {42, 99, 0, 0, 77, 0, 77, 0});
        const u32 winner = success[0];
        REQUIRE(winner < 2);
        CHECK(success[1] == (wide ? 17 : 99));
        CHECK(success[4 + 2 * winner] == 42);
        CHECK(success[5 + 2 * winner] == (wide ? 99 : 0));
        CHECK(success[6 - 2 * winner] == winner);
        CHECK(success[7 - 2 * winner] == (wide ? 17 : 0));
        const u32 mismatch = wide ? 42 : 43;
        const Words failure = Run(*test.device, words, {mismatch, 88});
        CHECK(failure ==
              Words{mismatch, 88, 0, 0, mismatch, wide ? 88U : 0U, mismatch, wide ? 88U : 0U});
    }
}

TEST_CASE("Global strong forms preserve guards and reject unrelated encodings",
          "[video_core][ampere][strong_global]") {
    for (const bool wide : {false, true}) {
        auto cas = Cas(wide);
        cas.words[0] ^= 0xd000;
        cas.words[1] |= 0xfffff000;
        const auto lowered = Ampere::LowerToMaxwell(std::array{cas, Exit});
        REQUIRE(static_cast<bool>(lowered));
        const size_t copies = wide ? 4 : 2;
        REQUIRE(lowered.instructions.size() > copies);
        for (size_t i = 0; i <= copies; ++i) {
            CHECK(((lowered.instructions[i] >> 16) & 15) == 10);
        }
        CHECK(((lowered.instructions[copies] >> 28) & 0xfffff) == 0xffff0);
        const auto store = Ampere::LowerToMaxwell(std::array{Store(2, wide, 0), Exit});
        REQUIRE(static_cast<bool>(store));
        REQUIRE(store.instructions.size() >= 3);
        CHECK(((store.instructions[1] >> 20) & 255) == (wide ? 3 : 255));
    }
    auto invalid = Cas(true);
    invalid.words[1] |= 1;
    CHECK_FALSE(Ampere::LowerToMaxwell(std::array{invalid, Exit}));
    invalid = Cas(false);
    invalid.words[2] |= 1 << 9;
    CHECK_FALSE(Ampere::LowerToMaxwell(std::array{invalid, Exit}));
    invalid = Cas(false);
    invalid.words[1] |= 0x80000 << 8;
    CHECK_FALSE(Ampere::LowerToMaxwell(std::array{invalid, Exit}));
    CHECK_FALSE(Ampere::LowerToMaxwell(std::array{Store(3, true, 0), Exit}));
    CHECK_FALSE(Ampere::LowerToMaxwell(std::array{Store(2, false, 0, 6), Exit}));
}

TEST_CASE("A global 64-bit compare exchange cannot fall back to separate accesses",
          "[video_core][ampere][strong_global]") {
    const auto code = CasProgram(true);
    CHECK_THROWS_AS(Compile(code, 2, false), NotImplementedException);
    CHECK_THROWS_AS(Compile(code, 2, true, false), NotImplementedException);
    CHECK_THROWS_AS(Compile(code, 2, true, true, false), NotImplementedException);
}
} // namespace
