// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef HAS_LSFG
#include <atomic>
#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "video_core/renderer_vulkan/present/optical_flow_frame_gen.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

TEST_CASE("Optical Flow updates luma without searching on skipped frames",
          "[video_core][optical_flow]") {
    using namespace Vulkan;
    VideoCore::Tests::VulkanTestDevice test;
    auto& device = *test.device;
    MemoryAllocator allocator{device};
    StateTracker tracker;
    Scheduler scheduler{device, tracker};
    constexpr VkExtent2D size{64, 64};
    constexpr auto format = VK_FORMAT_R8G8B8A8_UNORM;
    OpticalFlowFrameGen flow{device, allocator, size, format};
    auto image = allocator.CreateImage({
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {size.width, size.height, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
    });
    scheduler.Record([source = *image](vk::CommandBuffer cmdbuf) {
        constexpr VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, VkImageMemoryBarrier{
                                      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                      .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                      .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                      .image = source,
                                      .subresourceRange = range,
                                  });
        cmdbuf.ClearColorImage(source, VK_IMAGE_LAYOUT_GENERAL, {}, range);
    });
    scheduler.Finish();

    auto& dispatch = const_cast<vk::DeviceDispatch&>(device.GetDispatchLoader());
    static PFN_vkCmdDispatch original;
    static std::atomic<u32> calls;
    original = dispatch.vkCmdDispatch;
    SCOPE_EXIT {
        dispatch.vkCmdDispatch = original;
    };
    dispatch.vkCmdDispatch = [](VkCommandBuffer cmd, u32 x, u32 y, u32 z) {
        ++calls;
        original(cmd, x, y, z);
    };
    const auto process = [&](u64 count, bool generate) {
        calls = 0;
        flow.Process(scheduler, *image, count, generate);
        scheduler.Finish();
        CHECK(flow.IsReady() == generate);
        return calls.load();
    };
    const u32 luma = process(0, false);
    REQUIRE(luma > 0);
    const u32 with_search = process(1, true);
    REQUIRE(with_search > luma);
    CHECK(process(2, false) == luma);
    CHECK(process(3, false) == luma);
    CHECK(process(4, true) == with_search);
}
#endif
