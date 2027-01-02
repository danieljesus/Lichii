// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/settings.h"
#include "common/slot_vector.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/fire_emblem_upscale.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_fsr3_upscaler.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

using VideoCore::Surface::PixelFormat;

struct ProgramGuard {
    explicit ProgramGuard(u64 program_id) : previous{Settings::GetCurrentProgramID()} {
        Settings::SetCurrentProgramID(program_id);
    }
    ~ProgramGuard() {
        Settings::SetCurrentProgramID(previous);
    }
    const u64 previous;
};

constexpr u32 RenderWidth = 160;
constexpr u32 RenderHeight = 90;
constexpr u32 OutputWidth = 277;
constexpr u32 OutputHeight = 156;
constexpr f32 Pan = 4.0f; ///< Render pixels a frame
constexpr f32 HairLuma = 4.0f;
constexpr f32 WallLuma = 0.4f; ///< At most
constexpr std::array HairColumns{54.0f, 63.0f, 75.0f, 84.0f, 95.0f};
constexpr f32 HairWidth = 1.0f;
constexpr f32 HairSlope = 0.15f; ///< Columns a row

f32 Halton(u32 index, u32 base) {
    f32 result = 0.0f;
    f32 fraction = 1.0f;
    for (; index != 0; index /= base) {
        fraction /= static_cast<f32>(base);
        result += fraction * static_cast<f32>(index % base);
    }
    return result;
}

bool IsHair(f32 x, f32 y) {
    x -= HairSlope * y;
    return std::ranges::any_of(HairColumns,
                               [x](f32 column) { return x >= column && x < column + HairWidth; });
}

u32 PackGrey(f32 luma) {
    const u32 bits = std::bit_cast<u32>(luma);
    const u32 exponent = (bits >> 23) - 112;
    const u32 float11 = (exponent << 6) | ((bits >> 17) & 0x3f);
    const u32 float10 = (exponent << 5) | ((bits >> 18) & 0x1f);
    return float11 | (float11 << 11) | (float10 << 22);
}

f32 UnpackGrey(u32 texel) {
    const u32 green = (texel >> 11) & 0x7ff;
    const u32 exponent = green >> 6;
    const f32 mantissa = static_cast<f32>(green & 0x3f) / 64.0f;
    return exponent == 0 ? std::ldexp(mantissa, -14)
                         : std::ldexp(1.0f + mantissa, static_cast<int>(exponent) - 15);
}

u32 HalfFloat(f32 value) {
    return (std::bit_cast<u32>(value) >> 13) - (112U << 10);
}

struct Harness {
    VideoCore::Tests::VulkanTestDevice test;
    Vulkan::MemoryAllocator allocator{*test.device};
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{*test.device, tracker};
    Vulkan::StagingBufferPool staging{*test.device, allocator, scheduler, nullptr, 8};
    Vulkan::DescriptorPool descriptors{*test.device, scheduler};
    Vulkan::BlitImageHelper blit{*test.device, scheduler, tracker, descriptors};
    Vulkan::RenderPassCache render_passes{*test.device};
    Vulkan::UpdateDescriptorQueue queue{*test.device,
                                        Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE};
    Vulkan::TextureCacheRuntime runtime{*test.device, scheduler,     allocator,   staging,
                                        blit,         render_passes, descriptors, queue};
    Common::SlotVector<Vulkan::Image> images;
};

struct Target {
    Target(Harness& h, PixelFormat format, u32 width, u32 height, GPUVAddr address) {
        VideoCommon::ImageInfo info;
        info.format = format;
        info.type = VideoCommon::ImageType::e2D;
        info.size = {width, height, 1};
        info.resources = {1, 1};
        id = h.images.insert(h.runtime, info, address, address);
        copy = {
            .buffer_offset = 0,
            .buffer_size = size_t{width} * height * sizeof(u32),
            .buffer_row_length = width,
            .buffer_image_height = height,
            .image_subresource = {.base_level = 0, .base_layer = 0, .num_layers = 1},
            .image_offset = {0, 0, 0},
            .image_extent = {width, height, 1},
        };
        h.runtime.TransitionImageLayout(h.images[id]);
        view.emplace(h.runtime, VideoCommon::ImageViewInfo(VideoCommon::ImageViewType::e2D, format),
                     id, h.images[id], h.images);
    }

    void Upload(Harness& h, const std::vector<u32>& texels) {
        const auto map = h.staging.Request(copy.buffer_size, Vulkan::MemoryUsage::Upload);
        std::memcpy(map.mapped_span.data(), texels.data(), copy.buffer_size);
        h.images[id].UploadMemory(map, std::span{&copy, 1});
    }

    std::vector<u32> Download(Harness& h) {
        auto buffer = Vulkan::CreateWrappedBuffer(h.allocator, copy.buffer_size,
                                                  Vulkan::MemoryUsage::Download);
        h.images[id].DownloadMemory(*buffer, 0, std::span{&copy, 1});
        h.scheduler.Finish();
        buffer.Invalidate();
        std::vector<u32> texels(copy.buffer_size / sizeof(u32));
        std::memcpy(texels.data(), buffer.Mapped().data(), copy.buffer_size);
        return texels;
    }

    VideoCommon::ImageId id;
    VideoCommon::BufferImageCopy copy;
    std::optional<Vulkan::ImageView> view;
};

/// Average lumas as shares of the hairs'.
struct Result {
    f32 hair;  ///< On the hairs
    f32 stray; ///< On the wall next to them, over what the wall can have
};

Result Measure(const std::vector<u32>& texels) {
    f32 hair = 0.0f;
    f32 stray = 0.0f;
    u32 num_hair = 0;
    u32 num_stray = 0;
    for (u32 y = 20; y < OutputHeight - 20; ++y) {
        for (u32 x = 0; x < OutputWidth; ++x) {
            const f32 row = (static_cast<f32>(y) + 0.5f) * RenderHeight / OutputHeight;
            const f32 column =
                (static_cast<f32>(x) + 0.5f) * RenderWidth / OutputWidth - HairSlope * row;
            const auto within = [column](f32 margin) {
                return std::ranges::any_of(HairColumns, [&](f32 first) {
                    return column > first - margin && column < first + HairWidth + margin;
                });
            };
            const f32 luma = UnpackGrey(texels[size_t{y} * OutputWidth + x]);
            if (within(0.0f)) {
                hair += luma;
                ++num_hair;
            } else if (!within(1.5f) && within(5.0f)) {
                stray += (std::max)(luma - WallLuma, 0.0f);
                ++num_stray;
            }
        }
    }
    return {.hair = hair / static_cast<f32>(num_hair) / HairLuma,
            .stray = stray / static_cast<f32>(num_stray) / HairLuma};
}

} // Anonymous namespace

// Both games have 24-bit depth, in opposite directions. FSR gives a pixel the motion of the nearest
// surface around it: with the direction wrong, thin hair gets the motion of the wall behind it.
TEST_CASE("Thin hair stays whole in FSR 3.1 while the wall behind it moves",
          "[video_core][vulkan][temporal_upscale]") {
    namespace FE = VideoCommon::FireEmblemUpscale;
    const bool near_is_large = GENERATE(true, false);
    CAPTURE(near_is_large);
    const ProgramGuard program{near_is_large ? FE::DuskbloodsProgramId : FE::FastFusionProgramId};
    Harness h;
    if (!Vulkan::Fsr3Upscaler::IsSupported(*h.test.device)) {
        SKIP("No FSR 3.1 on this device");
    }
    Target color(h, PixelFormat::B10G11R11_FLOAT, RenderWidth, RenderHeight, 0x10000000);
    Target motion(h, PixelFormat::R16G16_FLOAT, RenderWidth, RenderHeight, 0x20000000);
    Target depth(h, PixelFormat::D24_UNORM_S8_UINT, RenderWidth, RenderHeight, 0x30000000);
    Target output(h, PixelFormat::B10G11R11_FLOAT, OutputWidth, OutputHeight, 0x40000000);
    Vulkan::Framebuffer framebuffer(h.runtime, &*output.view, nullptr,
                                    VkExtent2D{OutputWidth, OutputHeight}, false);

    std::vector<u32> color_texels(RenderWidth * RenderHeight);
    std::vector<u32> motion_texels(color_texels.size());
    std::vector<u32> depth_texels(color_texels.size());
    // In output pixels, to the previous position
    const u32 wall_motion = HalfFloat(Pan * static_cast<f32>(OutputWidth) / RenderWidth);
    const u32 hair_depth = near_is_large ? 0x0c0000 : 0xffffff - 0x0c0000;
    const u32 wall_depth = near_is_large ? 0x020000 : 0xffffff - 0x020000;
    for (u32 frame = 0; frame < 40; ++frame) {
        const std::array jitter{Halton(frame % 24 + 1, 2) - 0.5f, Halton(frame % 24 + 1, 3) - 0.5f};
        for (u32 y = 0; y < RenderHeight; ++y) {
            for (u32 x = 0; x < RenderWidth; ++x) {
                const size_t i = size_t{y} * RenderWidth + x;
                const f32 column = static_cast<f32>(x) + 0.5f - jitter[0];
                const bool hair = IsHair(column, static_cast<f32>(y) + 0.5f - jitter[1]);
                const bool stripe =
                    std::fmod(column + Pan * static_cast<f32>(frame), 24.0f) < 12.0f;
                color_texels[i] = PackGrey(hair ? HairLuma : stripe ? WallLuma : 0.1f);
                motion_texels[i] = hair ? 0 : wall_motion;
                depth_texels[i] = hair ? hair_depth : wall_depth;
            }
        }
        color.Upload(h, color_texels);
        motion.Upload(h, motion_texels);
        depth.Upload(h, depth_texels);
        REQUIRE(h.runtime.TemporalUpscale(&framebuffer, *output.view, *color.view, *motion.view,
                                          &*depth.view, {RenderWidth, RenderHeight}, jitter,
                                          {1.0f / OutputWidth, 1.0f / OutputHeight}, true));
        h.scheduler.Finish();
    }
    const auto [hair, stray] = Measure(output.Download(h));
    // 0.72 and 0.0007 with the right direction, 0.18 and 0.0027 with the wrong one
    CHECK(hair > 0.5f);
    CHECK(stray < 0.0015f);
}
