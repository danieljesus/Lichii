// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <span>

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "tests/video_core/astc_recompression_override.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

// A 2D ASTC 4x4 image of `size` texels a side and `layers` layers, one level.
VideoCommon::ImageInfo Astc(u32 size, u32 layers, bool opaque) {
    VideoCommon::ImageInfo info;
    info.format = VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {size, size, 1};
    info.resources = {1, static_cast<s32>(layers)};
    info.layer_stride = (size / 4) * (size / 4) * 16;
    info.rescaleable = true;
    info.astc_opaque = opaque;
    return info;
}

// The info Image::ScaleUp makes its scaled image from, at 2x.
VideoCommon::ImageInfo Scaled(VideoCommon::ImageInfo info) {
    info.size.width *= 2;
    info.size.height *= 2;
    return info;
}

bool SameList(std::span<const VkFormat> a, std::span<const VkFormat> b) {
    return std::ranges::equal(a, b);
}

// The memory the driver wants for a sampled 2D image of `size` texels a side and `layers` layers in
// `format`, one level: what an image made in the wrong format would need at least, with whatever
// padding this driver adds. No limit if the driver can't make such an image.
VkDeviceSize DriverBytes(const Vulkan::Device& device, VkFormat format, u32 size, u32 layers) {
    const VkImageCreateInfo ci{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {size, size, 1},
        .mipLevels = 1,
        .arrayLayers = layers,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    const auto& dld = device.GetDispatchLoader();
    const VkDevice logical = *device.GetLogical();
    VkImage image{};
    if (dld.vkCreateImage(logical, &ci, nullptr, &image) != VK_SUCCESS) {
        return VK_WHOLE_SIZE;
    }
    const VkDeviceSize size_bytes = device.GetLogical().GetImageMemoryRequirements(image).size;
    dld.vkDestroyImage(logical, image, nullptr);
    return size_bytes;
}

// The texture cache runtime of a test device (which skips the test without one).
// ASTC is re-compressed as the runtime's default does where the device has no ASTC: opaque ASTC to
// BC1, other ASTC to BC3. The override is set before the runtime is made.
struct TestRuntime {
    VideoCore::Tests::AstcRecompressionOverride recompression{
        Settings::AstcRecompression::Bc3};
    VideoCore::Tests::VulkanTestDevice test;
    Vulkan::Device& device = *test.device;
    Vulkan::MemoryAllocator allocator{device};
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{device, tracker};
    Vulkan::StagingBufferPool staging{device, allocator, scheduler, nullptr, 8};
    Vulkan::DescriptorPool descriptors{device, scheduler};
    Vulkan::BlitImageHelper blit{device, scheduler, tracker, descriptors};
    Vulkan::RenderPassCache render_passes{device};
    Vulkan::UpdateDescriptorQueue queue{device,
                                        Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE};
    Vulkan::TextureCacheRuntime runtime{device, scheduler, allocator, staging, blit,
                                        render_passes, descriptors, queue};
};

} // Anonymous namespace

TEST_CASE("Opaque ASTC gets BC1 host formats at both sizes and so does an image made scaled",
          "[video_core][vulkan][texture_cache]") {
    TestRuntime t;
    if (!t.device.IsFormatSupported(VK_FORMAT_BC1_RGBA_UNORM_BLOCK,
                                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,
                                    Vulkan::FormatType::Optimal)) {
        SKIP("No BC1 images on this device");
    }
    const auto info = Astc(256, 1, true);
    const auto unscaled = Vulkan::ChooseImageHostFormats(t.runtime, info);
    const auto scaled = Vulkan::ChooseImageHostFormats(t.runtime, Scaled(info));
    CHECK(unscaled.format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
    CHECK(unscaled.format_override == VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
    CHECK(unscaled.texel_bytes == 8);
    CHECK(scaled.format == unscaled.format);
    CHECK(scaled.format_override == unscaled.format_override);
    CHECK(SameList(scaled.view_formats, unscaled.view_formats));

    // An image made in those formats at the scaled size is BC1: 8 bytes a 4x4 block.
    Vulkan::Image image(t.runtime, Scaled(info), 0x100000, 0);
    REQUIRE_FALSE(image.OutOfMemory());
    CHECK(image.CreatedFormat() == VK_FORMAT_BC1_RGBA_UNORM_BLOCK);
    CHECK(image.CreatedTexelBytes() == 8);
    CHECK(SameList(image.ViewFormats(), unscaled.view_formats));
}

TEST_CASE("A huge ASTC array gets RGBA8 host formats at its size and at its scaled size",
          "[video_core][vulkan][texture_cache]") {
    TestRuntime t;
    if (t.device.IsOptimalAstcSupported()) {
        SKIP("ASTC is native on this device: no array is decoded to RGBA8");
    }
    // 80 layers of 2048x2048 RGBA8 is over the 1 GiB the decode limit counts.
    const auto info = Astc(2048, 80, false);
    const auto unscaled = Vulkan::ChooseImageHostFormats(t.runtime, info);
    const auto scaled = Vulkan::ChooseImageHostFormats(t.runtime, Scaled(info));
    CHECK(unscaled.format == VK_FORMAT_A8B8G8R8_UNORM_PACK32);
    CHECK(unscaled.texel_bytes == 4);
    CHECK(scaled.format == unscaled.format);
    CHECK(scaled.format_override == unscaled.format_override);
    CHECK(SameList(scaled.view_formats, unscaled.view_formats));
}

TEST_CASE("The host formats of an ASTC array can change with its size",
          "[video_core][vulkan][texture_cache]") {
    TestRuntime t;
    if (t.device.IsOptimalAstcSupported()) {
        SKIP("ASTC is native on this device: no array is decoded to RGBA8");
    }
    // 20 layers of 2048x2048 RGBA8 is 320 MiB, under the limit; at 2x it is 1.25 GiB, over it.
    // Image::ScaleUp asks with the unscaled info, so the scaled image of such an array keeps the
    // original's format (BC3 here), not RGBA8.
    const auto info = Astc(2048, 20, false);
    const auto unscaled = Vulkan::ChooseImageHostFormats(t.runtime, info);
    const auto scaled = Vulkan::ChooseImageHostFormats(t.runtime, Scaled(info));
    CHECK_FALSE(unscaled.format_override.has_value());
    CHECK(scaled.format_override == VK_FORMAT_A8B8G8R8_UNORM_PACK32);
}

TEST_CASE("The scaled copy of opaque ASTC is made as BC1",
          "[video_core][vulkan][texture_cache]") {
    TestRuntime t;
    if (!t.device.IsFormatSupported(VK_FORMAT_BC1_RGBA_UNORM_BLOCK,
                                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,
                                    Vulkan::FormatType::Optimal)) {
        SKIP("No BC1 images on this device");
    }
    // What Image::ScaleUp makes its scaled image with: the image's own info and the scaled size.
    const auto info = Astc(256, 1, true);
    VideoCommon::TransientImageReuseKey key{};
    const Vulkan::vk::Image scaled = Vulkan::MakeScaledImage(t.runtime, info, Scaled(info), key);
    REQUIRE(scaled);
    // BC1, 8 bytes a 4x4 block: under what this driver needs for BC3 (16 bytes a block, as ASTC),
    // which SurfaceFormat picks for the guest format. The image doesn't say its format.
    const VkMemoryRequirements requirements =
        t.device.GetLogical().GetImageMemoryRequirements(*scaled);
    CHECK(requirements.size < DriverBytes(t.device, VK_FORMAT_BC3_UNORM_BLOCK, 512, 1));
}

TEST_CASE("The scaled copy of an ASTC array keeps the format chosen for its unscaled size",
          "[video_core][vulkan][texture_cache]") {
    TestRuntime t;
    if (t.device.IsOptimalAstcSupported()) {
        SKIP("ASTC is native on this device: no array is decoded to RGBA8");
    }
    // 65 layers of 1024x1024 RGBA8 is 260 MiB, under the 1 GiB the decode limit counts, so the
    // image is BC3; at 2x it is 1040 MiB, over it. Asked with the scaled size, the choice would
    // be RGBA8 (4 bytes a texel, 1040 MiB); the scaled copy stays BC3 (16 bytes a 4x4 block,
    // 260 MiB), the format the image's views and CreatedFormat say. This makes and backs a real
    // image of about 260 MiB.
    const auto info = Astc(1024, 65, false);
    VideoCommon::TransientImageReuseKey key{};
    const Vulkan::vk::Image scaled = Vulkan::MakeScaledImage(t.runtime, info, Scaled(info), key);
    REQUIRE(scaled);
    const VkMemoryRequirements requirements =
        t.device.GetLogical().GetImageMemoryRequirements(*scaled);
    CHECK(requirements.size < DriverBytes(t.device, VK_FORMAT_A8B8G8R8_UNORM_PACK32, 2048, 65));
}
