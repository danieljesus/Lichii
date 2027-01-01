// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SURED.D.2D.MAX.U64: compute rasterizers keep the nearest primitive of each texel with it, depth
// in the high word and the primitive in the low one (Oblivion Remastered, #3621).

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/slot_vector.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "shader_recompiler/frontend/ampere/program_capture.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/texture_cache/image_view_info.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {
using Shader::Ampere::Instruction;
using Shader::Ampere::LowerToMaxwell;
using Shader::Ampere::ProgramCaptureState;
using CaptureResult = ProgramCaptureState::Result;

constexpr Instruction Exit{{0x0000794d, 0, 0x03800000, 0}};
constexpr Instruction Nop{{0x7918, 0, 0, 0}};
constexpr Instruction SelfBranch{{0x7947, 0xfffffff0, 0x0383ffff, 0}};

// SURED.D.2D.MAX.U64.STRONG.GPU.IGN [R4], R2, c[3][0]
constexpr Instruction Max64{{0x0400759f, 0x60c00002, 0x0110e400, 0}};

constexpr u32 GroupSize = 64, Groups = 64, Texels = 4;
constexpr u32 DepthFactor = 0x9e3779b9, PrimitiveFactor = 0x85ebca6b;

// Each invocation i offers texel i & 3 a depth of 3 bits, so that many tie, and a primitive.
constexpr std::array Rasterizer{
    Instruction{{0x00007919, 0, 0x00002100, 0}},               // S2R R0, SR_TID.X
    Instruction{{0x00057202, 0x000000ff, 0x00000f00, 0}},      // MOV R5, RZ
    Instruction{{0x00037919, 0, 0x00002500, 0}},               // S2R R3, SR_CTAID.X
    Instruction{{0x03007824, GroupSize, 0x078e0200, 0}},       // IMAD R0, R3, 64, R0
    Instruction{{0x00027824, DepthFactor, 0x078e02ff, 0}},     // IMAD R2, R0, DepthFactor, RZ
    Instruction{{0x00047812, 0x00000003, 0x078ec0ff, 0}},      // LOP3 R4, R0 & 3
    Instruction{{0xff037819, 0x0000001d, 0x00011602, 0}},      // SHF.R.U32.HI R3, RZ, 29, R2
    Instruction{{0x00027824, PrimitiveFactor, 0x078e02ff, 0}}, // IMAD R2, R0, PrimitiveFactor, RZ
    Instruction{{0x03037819, 0x0000001d, 0x000006ff, 0}},      // SHF.L.U32 R3, R3, 29, RZ
    Max64,
    Exit,
};

// A later pass reads the same image as two 32-bit channels and stores them swapped in another.
constexpr std::array Reader{
    Instruction{{0x00047919, 0, 0x00002100, 0}},          // S2R R4, SR_TID.X
    Instruction{{0x00057202, 0x000000ff, 0x00000f00, 0}}, // MOV R5, RZ
    Instruction{{0x04027b97, 0x60c00000, 0x001ee300, 0}}, // SULD.P.2D.xy R2, [R4], c[3][0]
    Instruction{{0x00067202, 0x00000003, 0x00000f00, 0}}, // MOV R6, R3
    Instruction{{0x00077202, 0x00000002, 0x00000f00, 0}}, // MOV R7, R2
    Instruction{{0x04007b9b, 0x60c00106, 0x00100300, 0}}, // SUST.P.2D.xy [R4], R6, c[3][4]
    Exit,
};

class Environment final : public Shader::Environment {
public:
    explicit Environment(std::span<const u64> instructions) {
        stage = Shader::Stage::Compute;
        start_address = 0;
        for (const u64 instruction : instructions) {
            if (code.size() % 4 == 0) {
                code.push_back(0x001F8000FC0007E0ULL);
            }
            code.push_back(instruction);
        }
    }

    u64 ReadInstruction(u32 address) override {
        const size_t index = address / sizeof(u64);
        return index < code.size() ? code[index] : 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::R32G32_UINT;
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return true;
    }
    u32 ReadViewportTransformState() override {
        return 0;
    }
    u32 TextureBoundBuffer() const override {
        return 3;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {GroupSize, 1, 1};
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
};

struct Module {
    std::vector<u32> words;
    std::vector<Shader::ImageDescriptor> images;

    [[nodiscard]] u32 Count(spv::Op op, std::optional<u32> operand = std::nullopt) const {
        u32 count = 0;
        for (size_t at = 5; at < words.size(); at += words[at] >> 16) {
            count += (words[at] & 0xFFFF) == static_cast<u32>(op) &&
                     (!operand || words[at + 1] == *operand);
        }
        return count;
    }
};

Module Translate(std::span<const Instruction> native, bool image_atomics, bool int64 = true) {
    const auto lowered = LowerToMaxwell(native);
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));

    Environment env{lowered.instructions};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
    Shader::HostTranslateInfo host{};
    host.support_int64 = int64;
    host.support_image_int64_atomics = image_atomics;
    auto program = Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host);
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.unified_descriptor_binding = true;
    profile.support_int64 = int64;
    profile.support_typeless_image_loads = true;
    Shader::Backend::Bindings bindings;
    Module module{Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings), {}};
    module.images.assign(program.info.image_descriptors.begin(),
                         program.info.image_descriptors.end());
    return module;
}

void Dispatch(const Vulkan::Device& device, Vulkan::Scheduler& scheduler, const Module& module,
              std::span<const VkImageView> views, u32 groups) {
    const auto& logical = device.GetLogical();
    std::vector<VkDescriptorSetLayoutBinding> layout_bindings;
    std::vector<VkDescriptorImageInfo> infos;
    for (const VkImageView view : views) {
        layout_bindings.push_back({static_cast<u32>(infos.size()), VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                   1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr});
        infos.push_back({VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL});
    }
    const u32 count = static_cast<u32>(views.size());
    const auto set_layout = logical.CreateDescriptorSetLayout({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .bindingCount = count,
        .pBindings = layout_bindings.data(),
    });
    const VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, count};
    const auto pool = logical.CreateDescriptorPool({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &pool_size,
    });
    const auto sets = pool.Allocate({
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .pNext = nullptr,
        .descriptorPool = *pool,
        .descriptorSetCount = 1,
        .pSetLayouts = set_layout.address(),
    });
    const VkDescriptorSet set = sets[0];
    logical.UpdateDescriptorSets(
        VkWriteDescriptorSet{
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .pNext = nullptr,
            .dstSet = set,
            .dstBinding = 0,
            .dstArrayElement = 0,
            .descriptorCount = count,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .pImageInfo = infos.data(),
            .pBufferInfo = nullptr,
            .pTexelBufferView = nullptr,
        },
        {});
    const auto layout = logical.CreatePipelineLayout({
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = set_layout.address(),
        .pushConstantRangeCount = 0,
        .pPushConstantRanges = nullptr,
    });
    const auto shader = logical.CreateShaderModule({
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .codeSize = module.words.size() * sizeof(u32),
        .pCode = module.words.data(),
    });
    const auto pipeline = logical.CreateComputePipeline({
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .stage{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = *shader,
            .pName = "main",
            .pSpecializationInfo = nullptr,
        },
        .layout = *layout,
        .basePipelineHandle = VK_NULL_HANDLE,
        .basePipelineIndex = 0,
    });
    scheduler.Record([&](Vulkan::vk::CommandBuffer cmdbuf) {
        static constexpr VkMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
        };
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
        cmdbuf.Dispatch(groups, 1, 1);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, barrier);
    });
    scheduler.Finish();
}

void Clear(Vulkan::Scheduler& scheduler, VkImage image) {
    scheduler.Record([image](Vulkan::vk::CommandBuffer cmdbuf) {
        static constexpr VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const VkImageMemoryBarrier to_general{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = range,
        };
        static constexpr VkMemoryBarrier cleared{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                               to_general);
        cmdbuf.ClearColorImage(image, VK_IMAGE_LAYOUT_GENERAL, VkClearColorValue{}, range);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               0, cleared);
    });
}

std::array<std::array<u32, 2>, Texels> Download(const Vulkan::MemoryAllocator& allocator,
                                                Vulkan::Scheduler& scheduler, VkImage image) {
    std::array<std::array<u32, 2>, Texels> texels{};
    auto buffer = allocator.CreateBuffer(
        VkBufferCreateInfo{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .size = sizeof(texels),
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
        },
        Vulkan::MemoryUsage::Download);
    scheduler.Record([image, dst = *buffer](Vulkan::vk::CommandBuffer cmdbuf) {
        const VkBufferImageCopy copy{
            .bufferOffset = 0,
            .bufferRowLength = 0,
            .bufferImageHeight = 0,
            .imageSubresource{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageOffset{},
            .imageExtent{Texels, 1, 1},
        };
        static constexpr VkMemoryBarrier barrier{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        };
        cmdbuf.CopyImageToBuffer(image, VK_IMAGE_LAYOUT_GENERAL, dst, copy);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                               barrier);
    });
    scheduler.Finish();
    buffer.Invalidate();
    std::memcpy(texels.data(), buffer.Mapped().data(), sizeof(texels));
    return texels;
}
} // Anonymous namespace

TEST_CASE("Ampere SURED.MAX.U64 lowers for a 2D image only", "[video_core][ampere][image_atomic64]") {
    const auto lowers = [](Instruction instruction) {
        return static_cast<bool>(LowerToMaxwell(std::array{instruction, Exit}));
    };
    const auto lowered = LowerToMaxwell(std::array{Max64, Exit});
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    const u64 word = lowered.instructions.front();
    CHECK(((word >> 20) & 7) == 2); // U64
    CHECK(((word >> 24) & 7) == 2); // MAX
    CHECK(((word >> 33) & 7) == 3); // 2D
    CHECK((word & 0xff) == 2);
    CHECK(((word >> 8) & 0xff) == 4);

    // The forms Oblivion Remastered's log lists, and the order NVIDIA's compiler emits.
    CHECK(lowers({{0x1200759f, 0x60c00002, 0x0110e400, 0x0001e400}}));
    CHECK(lowers({{0x4a00759f, 0x60c00060, 0x0110e400, 0x0001e400}}));
    CHECK(lowers({{0x4c00759f, 0x60c0006c, 0x0110e400, 0x0001e400}}));
    CHECK(lowers({{0x0400759f, 0x60c00002, 0x01114400, 0}}));

    CHECK_FALSE(lowers({{0x0400759f, 0x60c00003, 0x0110e400, 0}})); // Odd register pair
    CHECK_FALSE(lowers({{0x0400759f, 0x60c000ff, 0x0110e400, 0}})); // RZ
    CHECK_FALSE(lowers({{0x0400759f, 0x80c00002, 0x0110e400, 0}})); // 2D array
    CHECK_FALSE(lowers({{0x0400759f, 0x20c00002, 0x0110e400, 0}})); // Buffer
    for (const u32 operation : {0U, 1U, 3U, 4U, 5U, 6U, 7U}) {
        CHECK_FALSE(lowers({{0x0400759f, 0x60c00002, 0x0010e400U | (operation << 23), 0}}));
    }
}

TEST_CASE("A 64-bit image maximum is one 64-bit atomic", "[video_core][ampere][image_atomic64]") {
    const Module module = Translate(Rasterizer, true);
    CHECK(module.Count(spv::Op::OpAtomicUMax) == 1);
    CHECK(module.Count(spv::Op::OpImageTexelPointer) == 1);
    CHECK(module.Count(spv::Op::OpImageRead) == 0);
    CHECK(module.Count(spv::Op::OpImageWrite) == 0);
    CHECK(module.Count(spv::Op::OpCapability, spv::CapabilityInt64ImageEXT) == 1);
    CHECK(module.Count(spv::Op::OpCapability, spv::CapabilityInt64Atomics) == 1);
    REQUIRE(module.images.size() == 1);
    CHECK(module.images[0].format == Shader::ImageFormat::R64_UINT);
    CHECK(module.images[0].is_written);
    CHECK(module.images[0].is_read);

    const Module reader = Translate(Reader, true);
    CHECK(reader.Count(spv::Op::OpCapability, spv::CapabilityInt64ImageEXT) == 0);
}

TEST_CASE("A 64-bit image maximum is refused without the device feature",
          "[video_core][ampere][image_atomic64]") {
    for (const bool int64 : {false, true}) {
        std::string message;
        try {
            static_cast<void>(Translate(Rasterizer, !int64, int64));
        } catch (const Shader::Exception& exception) {
            message = exception.what();
        }
        CHECK(message.find("VK_EXT_shader_image_atomic_int64") != std::string::npos);
    }
}

TEST_CASE("Contended 64-bit image maxima keep both halves together",
          "[video_core][vulkan][image_atomic64]") {
    VideoCore::Tests::VulkanTestDevice test;
    auto& device = *test.device;
    if (!device.IsImageInt64AtomicsSupported() || !device.IsKhrImageFormatListSupported()) {
        SKIP("No 64-bit image atomics");
    }
    Vulkan::MemoryAllocator allocator(device);
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler(device, tracker);
    Vulkan::StagingBufferPool staging(device, allocator, scheduler, nullptr, 8);
    Vulkan::DescriptorPool descriptors(device, scheduler);
    Vulkan::BlitImageHelper blit(device, scheduler, tracker, descriptors);
    Vulkan::RenderPassCache render_passes(device);
    Vulkan::UpdateDescriptorQueue queue(device,
                                        Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE);
    Vulkan::TextureCacheRuntime runtime(device, scheduler, allocator, staging, blit, render_passes,
                                        descriptors, queue);

    using VideoCore::Surface::PixelFormat;
    Common::SlotVector<Vulkan::Image> images;
    const auto make_view = [&](PixelFormat format, GPUVAddr address) {
        VideoCommon::ImageInfo info;
        info.format = format;
        info.type = VideoCommon::ImageType::e2D;
        info.size = {GroupSize, 1, 1};
        info.resources = {1, 1};
        info.layer_stride = GroupSize * 8;
        const auto id = images.insert(runtime, info, address, 0);
        const VideoCommon::ImageViewInfo view_info(VideoCommon::ImageViewType::e2D, format,
                                                   {{0, 0}, {1, 1}});
        return std::make_unique<Vulkan::ImageView>(runtime, view_info, id, images[id], images);
    };
    const auto visibility = make_view(PixelFormat::R32G32_UINT, 0x100000);
    const auto swapped = make_view(PixelFormat::R32G32_UINT, 0x200000);
    Clear(scheduler, visibility->BackingImage()->Handle());
    Clear(scheduler, swapped->BackingImage()->Handle());

    const auto storage = [](Vulkan::ImageView& view, const Shader::ImageDescriptor& desc) {
        return view.StorageView(desc.type, desc.format, desc.is_byte_addressed, desc.read_format);
    };
    const Module rasterizer = Translate(Rasterizer, true);
    REQUIRE(rasterizer.images.size() == 1);
    const std::array written{storage(*visibility, rasterizer.images[0])};
    Dispatch(device, scheduler, rasterizer, written, Groups);

    const Module reader = Translate(Reader, true);
    REQUIRE(reader.images.size() == 2);
    REQUIRE(reader.images[0].cbuf_offset < reader.images[1].cbuf_offset);
    const std::array read{storage(*visibility, reader.images[0]),
                          storage(*swapped, reader.images[1])};
    Dispatch(device, scheduler, reader, read, 1);

    std::array<u64, Texels> nearest{};
    std::array<u32, Texels> highest_primitive{};
    for (u32 i = 0; i < GroupSize * Groups; ++i) {
        const u64 depth = (i * DepthFactor) >> 29 << 29;
        const u32 primitive = i * PrimitiveFactor;
        nearest[i % Texels] = (std::max)(nearest[i % Texels], depth << 32 | primitive);
        highest_primitive[i % Texels] = (std::max)(highest_primitive[i % Texels], primitive);
    }
    const auto direct = Download(allocator, scheduler, visibility->BackingImage()->Handle());
    const auto through_reader = Download(allocator, scheduler, swapped->BackingImage()->Handle());
    for (u32 texel = 0; texel < Texels; ++texel) {
        const u32 primitive = static_cast<u32>(nearest[texel]);
        const u32 depth = static_cast<u32>(nearest[texel] >> 32);
        // Two 32-bit maxima would leave another primitive at this depth.
        REQUIRE(primitive != highest_primitive[texel]);
        CHECK(direct[texel] == std::array{primitive, depth});
        CHECK(through_reader[texel] == std::array{depth, primitive});
    }

    // Any other image was not made for such a view.
    const auto color = make_view(PixelFormat::R16G16B16A16_FLOAT, 0x300000);
    CHECK_THROWS_AS(storage(*color, rasterizer.images[0]), Shader::RuntimeError);
}

TEST_CASE("Ampere capture ends after the helper of a loop that only predicated EXITs leave",
          "[video_core][ampere][capture]") {
    // The shape NVIDIA's compiler gives a loop that takes work from a queue until it is empty and
    // divides on the way: @P0 EXIT; MOV R8, 0x30; CALL.REL.NOINC; BRA loop; RET.REL.NODEC R8.
    // Without the end, whatever follows in memory was read as code.
    const std::array code{
        Instruction{{0x094d, 0, 0x03800000, 0}},
        Instruction{{0x00087802, 0x30, 0x00000f00, 0}},
        Instruction{{0x00007944, 0x10, 0x03c00000, 0}},
        Instruction{{0x7947, 0xffffffc0, 0x0383ffff, 0}},
        Nop,
        Instruction{{0x08007950, 0xffffffa0, 0x03c3ffff, 0}},
        SelfBranch,
        Nop,
        Instruction{{0x00007947, 0x00007946, 0x00007945, 0x00007944}}, // An index buffer
    };
    ProgramCaptureState capture;
    u32 end = 0;
    CaptureResult result = CaptureResult::Continue;
    while (end < code.size() &&
           (result = capture.Observe(code[end], end)) == CaptureResult::Continue) {
        ++end;
    }
    CHECK(result == CaptureResult::Complete);
    CHECK(end == 5);
    const auto lowered = LowerToMaxwell(std::span{code}.first(6));
    INFO(lowered.error);
    REQUIRE(static_cast<bool>(lowered));
    CHECK(lowered.source_size == 6 * sizeof(Instruction));
}
