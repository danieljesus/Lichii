// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"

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

using VideoCore::Surface::PixelFormat;

// Resolution scaling at 2x, and ASTC decoded to RGBA8 where the device has no ASTC, for the
// lifetime of a TestRuntime: set before its runtime copies them, and undone however the test
// ends. Settings has no getter for the recompression override, so it is cleared, as the other
// tests that set it do.
struct ScaleSettings {
    ScaleSettings() {
        Settings::values.resolution_info = {.up_scale = 2, .down_shift = 0, .up_factor = 2.0f,
                                            .down_factor = 0.5f, .active = true};
        Settings::SetAstcRecompressionOverride(Settings::AstcRecompression::Uncompressed);
    }
    ~ScaleSettings() {
        Settings::values.resolution_info = resolution;
        Settings::SetAstcRecompressionOverride(std::nullopt);
    }
    ScaleSettings(const ScaleSettings&) = delete;
    ScaleSettings& operator=(const ScaleSettings&) = delete;
    Settings::ResolutionScalingInfo resolution = Settings::values.resolution_info;
};

// The texture cache runtime of a test device (which skips the test without one). A test that
// makes an image finishes the scheduler before the image goes (a SCOPE_EXIT after it): a scale up
// records its copy, which must run while the images and the pools it uses exist.
struct TestRuntime {
    ScaleSettings settings;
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

// A rescaleable single-level 2D image of `format`, 512 texels a side (over the rescale height
// threshold), whose guest texels or blocks take `bytes` each.
VideoCommon::ImageInfo Rescaleable(PixelFormat format, u32 block, u32 bytes) {
    VideoCommon::ImageInfo info;
    info.format = format;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {512, 512, 1};
    info.resources = {1, 1};
    info.layer_stride = (512 / block) * (512 / block) * bytes;
    info.rescaleable = true;
    return info;
}

// Whether `image` is at 1x and has no scaled copy: what a refused ScaleUp leaves.
bool Unscaled(const Vulkan::Image& image) {
    return False(image.flags & VideoCommon::ImageFlagBits::Rescaled) && !image.HasScaled();
}

// The runtime refuses `info` for scaling (TextureCache::ImageCanRescale asks it), and an image
// of it, should the cache ask anyway, is kept at 1x with nothing made or recorded.
void CheckRefused(TestRuntime& t, const VideoCommon::ImageInfo& info) {
    CHECK_FALSE(t.runtime.CanRescaleFormat(info));
    Vulkan::Image image(t.runtime, info, 0x100000, 0);
    SCOPE_EXIT {
        t.scheduler.Finish();
    };
    REQUIRE_FALSE(image.OutOfMemory());
    const VkImage original = image.Handle();
    CHECK_FALSE(image.ScaleUp());
    CHECK(Unscaled(image));
    CHECK(image.Handle() == original);
    CHECK_FALSE(image.ScaleUp(true));
    CHECK_FALSE(image.ScaleDown());
    CHECK(Unscaled(image));
}

// The runtime lets `info` be scaled, and an image of it scales up and back down.
void CheckScales(TestRuntime& t, const VideoCommon::ImageInfo& info) {
    CHECK(t.runtime.CanRescaleFormat(info));
    Vulkan::Image image(t.runtime, info, 0x100000, 0);
    SCOPE_EXIT {
        t.scheduler.Finish();
    };
    REQUIRE_FALSE(image.OutOfMemory());
    // Out of its undefined layout, as the texture cache leaves a new image before it is used:
    // the scale copy's barrier takes it from the general layout.
    t.runtime.TransitionImageLayout(image);
    const VkImage original = image.Handle();
    CHECK(image.ScaleUp());
    CHECK(True(image.flags & VideoCommon::ImageFlagBits::Rescaled));
    CHECK(image.HasScaled());
    CHECK(image.Handle() != original);
    CHECK(image.ScaleDown());
    CHECK(image.Handle() == original);
}

} // Anonymous namespace

TEST_CASE("A BC1 image is not scaled", "[video_core][vulkan][texture_cache][rescale]") {
    TestRuntime t;
    if (!t.device.IsOptimalBcnSupported()) {
        SKIP("BCn is decoded to RGBA8 on this device, and scales");
    }
    CheckRefused(t, Rescaleable(PixelFormat::BC1_RGBA_UNORM, 4, 8));
}

TEST_CASE("An ASTC image the device holds as ASTC is not scaled",
          "[video_core][vulkan][texture_cache][rescale]") {
    TestRuntime t;
    if (!t.device.IsOptimalAstcSupported()) {
        SKIP("ASTC is decoded on this device");
    }
    CheckRefused(t, Rescaleable(PixelFormat::ASTC_2D_4X4_UNORM, 4, 16));
}

TEST_CASE("An opaque ASTC image made as BC1 is not scaled",
          "[video_core][vulkan][texture_cache][rescale]") {
    TestRuntime t;
    if (!t.device.IsFormatSupported(VK_FORMAT_BC1_RGBA_UNORM_BLOCK,
                                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,
                                    Vulkan::FormatType::Optimal)) {
        SKIP("No BC1 images on this device");
    }
    // Its host format is the BC1 override (ImageInfo::astc_opaque), whatever SurfaceFormat says.
    auto info = Rescaleable(PixelFormat::ASTC_2D_4X4_UNORM, 4, 16);
    info.astc_opaque = true;
    CheckRefused(t, info);
}

TEST_CASE("An ASTC image decoded to RGBA8 is scaled",
          "[video_core][vulkan][texture_cache][rescale]") {
    TestRuntime t;
    if (t.device.IsOptimalAstcSupported()) {
        SKIP("ASTC is native on this device: no image is decoded to RGBA8");
    }
    // The host format decides, not the guest's: decoded, it scales as an RGBA8 image does.
    CheckScales(t, Rescaleable(PixelFormat::ASTC_2D_4X4_UNORM, 4, 16));
}

TEST_CASE("An RGBA8 image is scaled", "[video_core][vulkan][texture_cache][rescale]") {
    TestRuntime t;
    CheckScales(t, Rescaleable(PixelFormat::A8B8G8R8_UNORM, 1, 4));
}
