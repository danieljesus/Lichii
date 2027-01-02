// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdlib>
#include <cstring>
#include <tuple>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/texture_cache/image_view_info.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {
// layout(local_size_x = 8, local_size_y = 8) in;
// layout(set = 0, binding = 0) uniform writeonly image2D img;
// void main() { imageStore(img, ivec2(gl_GlobalInvocationID.xy), vec4(0.5, 0.25, 0.75, 1.0)); }
constexpr std::array<u32, 175> StoreColorSpirv{
    0x07230203, 0x00010300, 0x0008000b, 0x0000001e, 0x00000000, 0x00020011, 0x00000001,
    0x00020011, 0x00000038, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e,
    0x00000000, 0x0003000e, 0x00000000, 0x00000001, 0x0006000f, 0x00000005, 0x00000004,
    0x6e69616d, 0x00000000, 0x0000000e, 0x00060010, 0x00000004, 0x00000011, 0x00000008,
    0x00000008, 0x00000001, 0x00030047, 0x00000009, 0x00000019, 0x00040047, 0x00000009,
    0x00000021, 0x00000000, 0x00040047, 0x00000009, 0x00000022, 0x00000000, 0x00040047,
    0x0000000e, 0x0000000b, 0x0000001c, 0x00040047, 0x0000001d, 0x0000000b, 0x00000019,
    0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006,
    0x00000020, 0x00090019, 0x00000007, 0x00000006, 0x00000001, 0x00000000, 0x00000000,
    0x00000000, 0x00000002, 0x00000000, 0x00040020, 0x00000008, 0x00000000, 0x00000007,
    0x0004003b, 0x00000008, 0x00000009, 0x00000000, 0x00040015, 0x0000000b, 0x00000020,
    0x00000000, 0x00040017, 0x0000000c, 0x0000000b, 0x00000003, 0x00040020, 0x0000000d,
    0x00000001, 0x0000000c, 0x0004003b, 0x0000000d, 0x0000000e, 0x00000001, 0x00040017,
    0x0000000f, 0x0000000b, 0x00000002, 0x00040015, 0x00000012, 0x00000020, 0x00000001,
    0x00040017, 0x00000013, 0x00000012, 0x00000002, 0x00040017, 0x00000015, 0x00000006,
    0x00000004, 0x0004002b, 0x00000006, 0x00000016, 0x3f000000, 0x0004002b, 0x00000006,
    0x00000017, 0x3e800000, 0x0004002b, 0x00000006, 0x00000018, 0x3f400000, 0x0004002b,
    0x00000006, 0x00000019, 0x3f800000, 0x0007002c, 0x00000015, 0x0000001a, 0x00000016,
    0x00000017, 0x00000018, 0x00000019, 0x0004002b, 0x0000000b, 0x0000001b, 0x00000008,
    0x0004002b, 0x0000000b, 0x0000001c, 0x00000001, 0x0006002c, 0x0000000c, 0x0000001d,
    0x0000001b, 0x0000001b, 0x0000001c, 0x00050036, 0x00000002, 0x00000004, 0x00000000,
    0x00000003, 0x000200f8, 0x00000005, 0x0004003d, 0x00000007, 0x0000000a, 0x00000009,
    0x0004003d, 0x0000000c, 0x00000010, 0x0000000e, 0x0007004f, 0x0000000f, 0x00000011,
    0x00000010, 0x00000010, 0x00000000, 0x00000001, 0x0004007c, 0x00000013, 0x00000014,
    0x00000011, 0x00040063, 0x0000000a, 0x00000014, 0x0000001a, 0x000100fd, 0x00010038,
};

constexpr VkDescriptorSetLayoutBinding StoreColorBinding{
    .binding = 0,
    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
    .descriptorCount = 1,
    .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    .pImmutableSamplers = nullptr,
};

constexpr VkDescriptorUpdateTemplateEntry StoreColorTemplate{
    .dstBinding = 0,
    .dstArrayElement = 0,
    .descriptorCount = 1,
    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
    .offset = 0,
    .stride = sizeof(Vulkan::DescriptorUpdateEntry),
};

class StoreColorPass final : public Vulkan::ComputePass {
public:
    StoreColorPass(const Vulkan::Device& device_, Vulkan::Scheduler& scheduler_,
                   Vulkan::DescriptorPool& descriptor_pool,
                   Vulkan::ComputePassDescriptorQueue& queue_)
        : ComputePass(device_, scheduler_, descriptor_pool, StoreColorBinding, StoreColorTemplate,
                      Vulkan::DescriptorBankInfo{.images = 1, .score = 1}, {}, StoreColorSpirv),
          scheduler{scheduler_}, queue{queue_} {}

    void Store(VkImageView view) {
        queue.Acquire(scheduler, 1);
        queue.AddImage(view);
        const void* const descriptor_data{queue.UpdateData()};
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([this, descriptor_data](Vulkan::vk::CommandBuffer cmdbuf) {
            const VkDescriptorSet set = descriptor_allocator.Commit();
            device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptor_data);
            cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
            cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmdbuf.Dispatch(1, 1, 1);
        });
    }

private:
    Vulkan::Scheduler& scheduler;
    Vulkan::ComputePassDescriptorQueue& queue;
};
} // Anonymous namespace

TEST_CASE("A typeless storage view is made for each texture type it is bound as",
          "[video_core][vulkan][texture_cache]") {
    VideoCore::Tests::VulkanTestDevice test;
    auto& device = *test.device;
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

    VideoCommon::ImageInfo info;
    info.format = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {64, 64, 1};
    info.resources = {1, 4};
    info.layer_stride = 64 * 64 * 4;
    Vulkan::Image image(runtime, info, 0x100000, 0);
    REQUIRE_FALSE(image.OutOfMemory());

    const VideoCommon::ImageViewInfo view_info(VideoCommon::ImageViewType::e2DArray, info.format,
                                               {{0, 0}, {1, 4}});
    Vulkan::ImageView view(runtime, view_info, VideoCommon::ImageId{}, image);

    // Shaders declare the dimension of a surface access themselves: one may store to layer 0 of
    // an array as a 2D image while another reads the whole array.
    const VkImageView as_2d =
        view.StorageView(Shader::TextureType::Color2D, Shader::ImageFormat::Typeless, false);
    const VkImageView as_array =
        view.StorageView(Shader::TextureType::ColorArray2D, Shader::ImageFormat::Typeless, false);
    REQUIRE(as_2d != VK_NULL_HANDLE);
    REQUIRE(as_array != VK_NULL_HANDLE);
    CHECK(as_2d != as_array);
    CHECK(view.StorageView(Shader::TextureType::Color2D, Shader::ImageFormat::Typeless, false) == as_2d);
}

TEST_CASE("A shader's typeless store to an sRGB image keeps the values it wrote",
          "[video_core][vulkan][texture_cache]") {
    using VideoCore::Surface::PixelFormat;
    VideoCore::Tests::VulkanTestDevice test;
    auto& device = *test.device;
    const auto [format, linear, texel] = GENERATE(
        std::tuple{PixelFormat::A8B8G8R8_SRGB, VK_FORMAT_A8B8G8R8_UNORM_PACK32,
                   std::array<int, 4>{0x80, 0x40, 0xbf, 0xff}},
        std::tuple{PixelFormat::B8G8R8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM,
                   std::array<int, 4>{0xbf, 0x40, 0x80, 0xff}});
    if (!device.IsKhrImageFormatListSupported() ||
        !device.IsFormatSupported(linear, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT,
                                  Vulkan::FormatType::Optimal)) {
        SKIP("The device cannot store to the linear format");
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

    VideoCommon::ImageInfo info;
    info.format = format;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {8, 8, 1};
    info.layer_stride = 8 * 8 * 4;
    Vulkan::Image image(runtime, info, 0x100000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    runtime.TransitionImageLayout(image);
    const VideoCommon::ImageViewInfo view_info(VideoCommon::ImageViewType::e2D, info.format, {});
    Vulkan::ImageView view(runtime, view_info, VideoCommon::ImageId{}, image);

    StoreColorPass pass(device, scheduler, descriptors, queue);
    pass.Store(
        view.StorageView(Shader::TextureType::Color2D, Shader::ImageFormat::Typeless, false));

    const auto map = runtime.DownloadStagingBuffer(info.layer_stride);
    const VideoCommon::BufferImageCopy copy{
        .buffer_offset = 0,
        .buffer_size = info.layer_stride,
        .buffer_row_length = 8,
        .buffer_image_height = 8,
        .image_subresource = {0, 0, 1},
        .image_offset = {0, 0, 0},
        .image_extent = {8, 8, 1},
    };
    image.DownloadMemory(map, std::array{copy});
    scheduler.Record([](Vulkan::vk::CommandBuffer cmdbuf) {
        static constexpr VkMemoryBarrier host_read{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                               host_read);
    });
    scheduler.Finish();

    std::array<u8, 4> stored{};
    std::memcpy(stored.data(), map.mapped_span.data(), stored.size());
    for (size_t channel = 0; channel < stored.size(); ++channel) {
        INFO("channel " << channel);
        // 0.5 may round either way.
        CHECK(std::abs(int{stored[channel]} - texel[channel]) <= 1);
    }
}
