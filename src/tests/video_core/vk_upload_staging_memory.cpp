// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <tuple>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/engines/maxwell_3d.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/alignment.h"
#include "common/logging.h"
#include "common/memory_numbers.h"
#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "video_core/control/channel_state.h"
#include "video_core/gpu.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/renderer_null/null_rasterizer.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/image_view_info.h"
#include "video_core/texture_cache/util.h"

#include "tests/common/test_log.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/present/fxaa.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_buffer_cache.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace VideoCommon {

struct UploadMemoryTestAccess {
    static ImageId Insert(Vulkan::TextureCache& cache, const ImageInfo& info, GPUVAddr gpu_addr,
                          DAddr cpu_addr) {
        const ImageId id = cache.slot_images.insert(cache.runtime, info, gpu_addr, cpu_addr);
        cache.RegisterImage(id);
        return id;
    }
    static Vulkan::Image& Get(Vulkan::TextureCache& cache, ImageId id) {
        return cache.slot_images[id];
    }
    static const auto& Images(const Vulkan::TextureCache& cache) {
        return cache.slot_images;
    }
    static void Refresh(Vulkan::TextureCache& cache, ImageId id) {
        cache.RefreshContents(cache.slot_images[id], id);
    }
    static u64 Uploads(const Vulkan::TextureCache& cache) {
        return cache.images_uploaded;
    }
    /// As when the cache makes it. The cache only deletes images it knows this way.
    static void RegisterAllocation(Vulkan::TextureCache& cache, ImageId id) {
        const auto alloc = cache.slot_image_allocs.insert();
        cache.slot_image_allocs[alloc].images.push_back(id);
        cache.image_allocs_table.emplace(cache.slot_images[id].gpu_addr, alloc);
    }
    /// As after a draw to all of it.
    static void MarkDrawn(Vulkan::TextureCache& cache, ImageId id) {
        Vulkan::Image& image = cache.slot_images[id];
        image.flags &= ~ImageFlagBits::CpuModified;
        cache.MarkModification(image);
    }
    /// One collector run as if device memory had run out, past the eviction age of every image.
    static void Collect(Vulkan::TextureCache& cache) {
        cache.frame_tick += 1000;
        cache.RunGarbageCollector(true, false);
    }
    static void Track(Vulkan::TextureCache& cache, ImageId id) {
        cache.TrackImage(cache.slot_images[id], id);
    }
    /// Whether a guest read of all of the range asks for the images there.
    static bool ReadsTrap(Vulkan::TextureCache& cache, DAddr addr, u64 size) {
        const bool missing = cache.read_trapped_ranges.Arm(addr, size);
        if (missing) {
            cache.read_trapped_ranges.Subtract(addr, size);
        }
        return !missing;
    }
    /// As a fence's download of the image.
    static void QueueDownload(Vulkan::TextureCache& cache, ImageId id) {
        cache.uncommitted_downloads.push_back({true, 0, id});
    }
    static bool Unmap(Vulkan::TextureCache& cache, GPUVAddr gpu_addr, size_t size) {
        return cache.TryUnmapGPUMemory(cache.current_address_space, gpu_addr, size, true);
    }
    static bool Contains(const Vulkan::TextureCache& cache, ImageId id) {
        return cache.slot_images.contains(id);
    }
    static u64 ImageBytes(Vulkan::TextureCache& cache, ImageId id) {
        return cache.ImageMemoryBytes(cache.slot_images[id]);
    }
    static auto& Regs(Vulkan::TextureCache& cache) {
        return cache.maxwell3d->regs;
    }
    /// The framebuffer of a draw whose targets are looked up from the registers.
    static Vulkan::Framebuffer& Draw(Vulkan::TextureCache& cache) {
        auto& flags = cache.maxwell3d->dirty.flags;
        flags[Dirty::RenderTargets] = true;
        flags[Dirty::RenderTargetControl] = true;
        cache.UpdateRenderTargets(false);
        return *cache.GetFramebuffer();
    }
    static std::vector<Vulkan::Image*> BoundImages(Vulkan::TextureCache& cache) {
        std::vector<Vulkan::Image*> images;
        const auto add = [&](ImageViewId view) {
            if (view) {
                images.push_back(&cache.slot_images[cache.slot_image_views[view].image_id]);
            }
        };
        add(cache.render_targets.color_buffer_ids[0]);
        add(cache.render_targets.depth_buffer_id);
        return images;
    }
    /// As after a draw to all of the bound targets.
    static void MarkTargetsDrawn(Vulkan::TextureCache& cache) {
        for (const ImageViewId view :
             {cache.render_targets.color_buffer_ids[0], cache.render_targets.depth_buffer_id}) {
            MarkDrawn(cache, cache.slot_image_views[view].image_id);
        }
    }
};

} // namespace VideoCommon

namespace {

// The device under test refuses memory, or loses itself when it makes a buffer. The memory
// allocator reports any failed vkAllocateMemory as a lack of memory, so the other error comes from
// the buffer.
std::atomic<bool> no_memory{};
std::atomic<bool> lost_device{};
std::atomic<u32> refusals{};
// Buffers over this size find no memory.
std::atomic<VkDeviceSize> largest_buffer{VK_WHOLE_SIZE};
std::atomic<VkBuffer> release_for_retry{};
// So do images only used for storage, as the ones ASTC is decoded into.
std::atomic<bool> no_storage_images{};
// So do images of this format that are larger than a render target of the guest.
constexpr u32 TargetSize = 512;
std::atomic<VkFormat> no_scaled_copies{};
std::atomic<VkResult> fxaa_failure{};
std::atomic<u32> fxaa_requests{};
// And the images a multisampled one is copied through. Not the sparse ones: those need no memory.
std::atomic<bool> no_msaa_scratch{};
// Or the framebuffer of the draw that copies it can't be made, and this is why.
std::atomic<VkResult> framebuffer_failure{};
// Or there is no memory for one of the next framebuffers: 1 is the first.
std::atomic<u32> refused_framebuffer{};
// Or render passes can't be made, and this is why.
std::atomic<VkResult> render_pass_failure{};
PFN_vkGetDeviceProcAddr get_device_proc_addr{};
PFN_vkAllocateMemory allocate_memory{};
// Image views destroyed: a decode image's go with it.
std::atomic<u32> views_destroyed{};
PFN_vkCreateBuffer create_buffer{};
PFN_vkDestroyBuffer destroy_buffer{};
PFN_vkCreateImage create_image{};
PFN_vkCreateFramebuffer create_framebuffer{};
PFN_vkCreateRenderPass create_render_pass{};
PFN_vkCreateRenderPass2 create_render_pass2{};
PFN_vkDestroyImageView destroy_image_view{};
PFN_vkCmdPipelineBarrier pipeline_barrier{};
PFN_vkCmdCopyBufferToImage copy_buffer_to_image{};
PFN_vkGetPhysicalDeviceFeatures2 get_features{};

// The layout each level and layer of one image is in, from the barriers recorded for it, and how
// many layers each copy of a buffer into it wrote.
struct LayoutWatch {
    VkImage image{};
    u32 levels{};
    u32 layers{};
    std::vector<VkImageLayout> layouts;
    u32 barriers{};
    u32 wrong{};
    std::vector<u32> copied_layers;
};
LayoutWatch watch;

VKAPI_ATTR VkResult VKAPI_CALL AllocateMemory(VkDevice device, const VkMemoryAllocateInfo* info,
                                              const VkAllocationCallbacks* callbacks,
                                              VkDeviceMemory* memory) {
    if (no_memory) {
        ++refusals;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return allocate_memory(device, info, callbacks, memory);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateBuffer(VkDevice device, const VkBufferCreateInfo* info,
                                            const VkAllocationCallbacks* callbacks,
                                            VkBuffer* buffer) {
    if (lost_device) {
        ++refusals;
        return VK_ERROR_DEVICE_LOST;
    }
    if (info->size > largest_buffer) {
        ++refusals;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return create_buffer(device, info, callbacks, buffer);
}

VKAPI_ATTR void VKAPI_CALL DestroyBuffer(VkDevice device, VkBuffer buffer,
                                          const VkAllocationCallbacks* callbacks) {
    destroy_buffer(device, buffer, callbacks);
    if (buffer != VK_NULL_HANDLE && buffer == release_for_retry) {
        release_for_retry = VK_NULL_HANDLE;
        largest_buffer = VK_WHOLE_SIZE;
    }
}

VKAPI_ATTR VkResult VKAPI_CALL CreateImage(VkDevice device, const VkImageCreateInfo* info,
                                           const VkAllocationCallbacks* callbacks, VkImage* image) {
    if (info->format == VK_FORMAT_R16G16B16A16_SFLOAT && fxaa_failure != VK_SUCCESS &&
        fxaa_requests++ != 0) {
        return fxaa_failure;
    }
    if ((no_storage_images && info->usage == VK_IMAGE_USAGE_STORAGE_BIT) ||
        (info->format == no_scaled_copies && info->extent.width > TargetSize)) {
        ++refusals;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    constexpr VkImageUsageFlags attachment =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (no_msaa_scratch && info->samples == VK_SAMPLE_COUNT_1_BIT &&
        (info->flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT) == 0 &&
        ((info->usage & ~attachment) == VK_IMAGE_USAGE_TRANSFER_SRC_BIT ||
         info->usage == (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT))) {
        ++refusals;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return create_image(device, info, callbacks, image);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateFramebuffer(VkDevice device,
                                                 const VkFramebufferCreateInfo* info,
                                                 const VkAllocationCallbacks* callbacks,
                                                 VkFramebuffer* framebuffer) {
    if (refused_framebuffer != 0 && --refused_framebuffer == 0) {
        ++refusals;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    if (framebuffer_failure != VK_SUCCESS) {
        ++refusals;
        return framebuffer_failure;
    }
    return create_framebuffer(device, info, callbacks, framebuffer);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* info,
                                                const VkAllocationCallbacks* callbacks,
                                                VkRenderPass* render_pass) {
    if (render_pass_failure != VK_SUCCESS) {
        ++refusals;
        return render_pass_failure;
    }
    return create_render_pass(device, info, callbacks, render_pass);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateRenderPass2(VkDevice device,
                                                 const VkRenderPassCreateInfo2* info,
                                                 const VkAllocationCallbacks* callbacks,
                                                 VkRenderPass* render_pass) {
    if (render_pass_failure != VK_SUCCESS) {
        ++refusals;
        return render_pass_failure;
    }
    return create_render_pass2(device, info, callbacks, render_pass);
}

VKAPI_ATTR void VKAPI_CALL DestroyImageView(VkDevice device, VkImageView view,
                                            const VkAllocationCallbacks* callbacks) {
    ++views_destroyed;
    destroy_image_view(device, view, callbacks);
}

VKAPI_ATTR void VKAPI_CALL CmdPipelineBarrier(
    VkCommandBuffer cmdbuf, VkPipelineStageFlags src_stages, VkPipelineStageFlags dst_stages,
    VkDependencyFlags flags, u32 num_memory, const VkMemoryBarrier* memory, u32 num_buffers,
    const VkBufferMemoryBarrier* buffers, u32 num_images, const VkImageMemoryBarrier* images) {
    for (u32 i = 0; i < num_images; ++i) {
        const VkImageMemoryBarrier& barrier = images[i];
        if (watch.image == VK_NULL_HANDLE || barrier.image != watch.image) {
            continue;
        }
        ++watch.barriers;
        const VkImageSubresourceRange& range = barrier.subresourceRange;
        for (u32 level = range.baseMipLevel;
             level < watch.levels && level - range.baseMipLevel < range.levelCount; ++level) {
            for (u32 layer = range.baseArrayLayer;
                 layer < watch.layers && layer - range.baseArrayLayer < range.layerCount; ++layer) {
                VkImageLayout& layout = watch.layouts[level * watch.layers + layer];
                if (barrier.oldLayout != VK_IMAGE_LAYOUT_UNDEFINED && barrier.oldLayout != layout) {
                    ++watch.wrong;
                }
                layout = barrier.newLayout;
            }
        }
    }
    pipeline_barrier(cmdbuf, src_stages, dst_stages, flags, num_memory, memory, num_buffers,
                     buffers, num_images, images);
}

VKAPI_ATTR void VKAPI_CALL CmdCopyBufferToImage(VkCommandBuffer cmdbuf, VkBuffer buffer,
                                                VkImage image, VkImageLayout layout,
                                                u32 num_regions, const VkBufferImageCopy* regions) {
    if (watch.image != VK_NULL_HANDLE && image == watch.image) {
        u32 copied = 0;
        for (u32 i = 0; i < num_regions; ++i) {
            copied = (std::max)(copied, regions[i].imageSubresource.layerCount);
        }
        watch.copied_layers.push_back(copied);
    }
    copy_buffer_to_image(cmdbuf, buffer, image, layout, num_regions, regions);
}

// A device that can't sample ASTC or ETC2, like most desktop ones.
VKAPI_ATTR void VKAPI_CALL GetFeaturesWithoutAstc(VkPhysicalDevice physical,
                                                  VkPhysicalDeviceFeatures2* features) {
    get_features(physical, features);
    features->features.textureCompressionASTC_LDR = VK_FALSE;
    features->features.textureCompressionETC2 = VK_FALSE;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char* name) {
    // Without these every barrier goes through vkCmdPipelineBarrier.
    if (std::strcmp(name, "vkCmdPipelineBarrier2") == 0 ||
        std::strcmp(name, "vkCmdPipelineBarrier2KHR") == 0) {
        return nullptr;
    }
    const PFN_vkVoidFunction function = get_device_proc_addr(device, name);
    if (std::strcmp(name, "vkAllocateMemory") == 0) {
        allocate_memory = reinterpret_cast<PFN_vkAllocateMemory>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&AllocateMemory);
    }
    if (std::strcmp(name, "vkCreateBuffer") == 0) {
        create_buffer = reinterpret_cast<PFN_vkCreateBuffer>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&CreateBuffer);
    }
    if (std::strcmp(name, "vkDestroyBuffer") == 0) {
        destroy_buffer = reinterpret_cast<PFN_vkDestroyBuffer>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&DestroyBuffer);
    }
    if (std::strcmp(name, "vkCreateImage") == 0) {
        create_image = reinterpret_cast<PFN_vkCreateImage>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&CreateImage);
    }
    if (std::strcmp(name, "vkCreateFramebuffer") == 0) {
        create_framebuffer = reinterpret_cast<PFN_vkCreateFramebuffer>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&CreateFramebuffer);
    }
    if (std::strcmp(name, "vkCreateRenderPass") == 0) {
        create_render_pass = reinterpret_cast<PFN_vkCreateRenderPass>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&CreateRenderPass);
    }
    if (function != nullptr && (std::strcmp(name, "vkCreateRenderPass2") == 0 ||
                                std::strcmp(name, "vkCreateRenderPass2KHR") == 0)) {
        create_render_pass2 = reinterpret_cast<PFN_vkCreateRenderPass2>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&CreateRenderPass2);
    }
    if (std::strcmp(name, "vkDestroyImageView") == 0) {
        destroy_image_view = reinterpret_cast<PFN_vkDestroyImageView>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&DestroyImageView);
    }
    if (std::strcmp(name, "vkCmdPipelineBarrier") == 0) {
        pipeline_barrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&CmdPipelineBarrier);
    }
    if (std::strcmp(name, "vkCmdCopyBufferToImage") == 0) {
        copy_buffer_to_image = reinterpret_cast<PFN_vkCmdCopyBufferToImage>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(&CmdCopyBufferToImage);
    }
    return function;
}

// Made on the heap: Windows' main stack is 1 MiB. Its device is a second one, because the memory
// allocator takes the device's functions when the device is made.
struct Harness {
    explicit Harness(bool samples_astc = true) {
        if (!samples_astc) {
            get_features = dld.vkGetPhysicalDeviceFeatures2;
            dld.vkGetPhysicalDeviceFeatures2 = &GetFeaturesWithoutAstc;
        }
        get_device_proc_addr = dld.vkGetDeviceProcAddr;
        dld.vkGetDeviceProcAddr = &GetDeviceProcAddr;
        device.emplace(**test.instance, Vulkan::vk::PhysicalDevice(test.device->GetPhysical(), dld),
                       VK_NULL_HANDLE, dld);
        allocator.emplace(*device);
        scheduler.emplace(*device, tracker);
        staging.emplace(*device, *allocator, *scheduler, nullptr, 8);
        descriptors.emplace(*device, *scheduler);
        blit.emplace(*device, *scheduler, tracker, *descriptors);
        render_passes.emplace(*device);
        queue.emplace(*device, Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE);
        runtime.emplace(*device, *scheduler, *allocator, *staging, *blit, *render_passes,
                        *descriptors, *queue);
    }
    ~Harness() {
        no_memory = false;
        lost_device = false;
        largest_buffer = VK_WHOLE_SIZE;
        release_for_retry = VK_NULL_HANDLE;
        no_storage_images = false;
        no_scaled_copies = VK_FORMAT_UNDEFINED;
        fxaa_failure = VK_SUCCESS;
        fxaa_requests = 0;
        no_msaa_scratch = false;
        framebuffer_failure = VK_SUCCESS;
        refused_framebuffer = 0;
        render_pass_failure = VK_SUCCESS;
        watch = {};
    }

    VideoCore::Tests::VulkanTestDevice test;
    Vulkan::vk::InstanceDispatch dld{test.dld};
    std::optional<Vulkan::Device> device;
    std::optional<Vulkan::MemoryAllocator> allocator;
    Vulkan::StateTracker tracker;
    std::optional<Vulkan::Scheduler> scheduler;
    std::optional<Vulkan::StagingBufferPool> staging;
    std::optional<Vulkan::DescriptorPool> descriptors;
    std::optional<Vulkan::BlitImageHelper> blit;
    std::optional<Vulkan::RenderPassCache> render_passes;
    std::optional<Vulkan::UpdateDescriptorQueue> queue;
    std::optional<Vulkan::TextureCacheRuntime> runtime;
};

// ASTC is decoded on the GPU and stored as BC3.
struct AstcToBc3 {
    AstcToBc3() {
        Settings::values.accelerate_astc.SetValue(Settings::AstcDecodeMode::Gpu);
        Settings::values.astc_recompression.SetValue(Settings::AstcRecompression::Bc3);
    }
    ~AstcToBc3() {
        Settings::values.accelerate_astc.SetValue(decode);
        Settings::values.astc_recompression.SetValue(recompression);
    }
    const Settings::AstcDecodeMode decode = Settings::values.accelerate_astc.GetValue();
    const Settings::AstcRecompression recompression =
        Settings::values.astc_recompression.GetValue();
};

// Uploads an ASTC array to images of a device that can't sample it. Made on the heap, as Harness.
struct AstcArray {
    AstcArray(VideoCore::Surface::PixelFormat format, u32 size, u32 levels_, u32 layers_)
        : levels{levels_}, layers{layers_} {
        info.format = format;
        info.type = VideoCommon::ImageType::e2D;
        info.size = {size, size, 1};
        info.block = {0, 4, 0};
        info.resources.levels = static_cast<s32>(levels);
        info.resources.layers = static_cast<s32>(layers);
        info.layer_stride = VideoCommon::CalculateLayerStride(info);
        info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
        blocks = Vulkan::MakeBcBlockPlan(info, levels, 16, 0, layers);
        // Blocks of one random color each.
        guest.resize(VideoCommon::CalculateGuestSizeInBytes(info));
        std::mt19937 rng{3369};
        for (size_t i = 0; i < guest.size(); ++i) {
            guest[i] = i % 16 == 0   ? 0xFC
                       : i % 16 == 1 ? 0xFD
                       : i % 16 < 8  ? 0xFF
                                     : static_cast<u8>(rng());
        }
    }

    /// Uploads to `image` with no memory for buffers of more than `largest` bytes.
    void Upload(Vulkan::Image& image, VkDeviceSize largest) {
        auto map = h.runtime->UploadStagingBuffer(guest.size());
        std::memcpy(map.mapped_span.data(), guest.data(), guest.size());
        // Or an earlier upload's buffer would do.
        h.staging->ReleaseMemory();
        image.flags &= ~VideoCommon::ImageFlagBits::CpuModified;
        refusals = 0;
        largest_buffer = largest;
        try {
            h.runtime->AccelerateImageUpload(image, map, VideoCommon::FullUploadSwizzles(info), 0,
                                             0);
        } catch (...) {
            largest_buffer = VK_WHOLE_SIZE;
            throw;
        }
        largest_buffer = VK_WHOLE_SIZE;
    }

    /// The blocks of one layer, uploaded as an image of its own.
    std::vector<u8> UploadAlone(u32 layer, GPUVAddr address) {
        VideoCommon::ImageInfo one = info;
        one.resources.layers = 1;
        const Vulkan::BcBlockPlan plan = Vulkan::MakeBcBlockPlan(one, levels, 16, 0, 1);
        Vulkan::Image image(*h.runtime, one, address, 0);
        auto map = h.runtime->UploadStagingBuffer(info.layer_stride);
        std::memcpy(map.mapped_span.data(), guest.data() + layer * info.layer_stride,
                    info.layer_stride);
        h.runtime->AccelerateImageUpload(image, map, VideoCommon::FullUploadSwizzles(one), 0, 0);
        return Download(image, plan);
    }

    std::vector<u8> Download(Vulkan::Image& image) {
        return Download(image, blocks);
    }

    std::vector<u8> Download(Vulkan::Image& image, const Vulkan::BcBlockPlan& plan) {
        auto map = h.runtime->DownloadStagingBuffer(plan.total, true);
        image.DownloadMemory(map.buffer, map.offset, plan.copies);
        h.scheduler->Finish();
        const std::vector<u8> bytes(map.mapped_span.begin(), map.mapped_span.begin() + plan.total);
        h.runtime->FreeDeferredStagingBuffer(map);
        return bytes;
    }

    void Watch(const Vulkan::Image& image) {
        h.scheduler->Finish();
        watch = {.image = image.Handle(),
                 .levels = levels,
                 .layers = layers,
                 .layouts = std::vector<VkImageLayout>(levels * layers, VK_IMAGE_LAYOUT_UNDEFINED),
                 .barriers = 0,
                 .wrong = 0,
                 .copied_layers = {}};
    }

    const AstcToBc3 settings;
    const u32 levels;
    const u32 layers;
    VideoCommon::ImageInfo info;
    Vulkan::BcBlockPlan blocks;
    std::vector<u8> guest;
    Harness h{false};
};

// A texture cache on the runtime of `h`, with `bytes` in the memory of a guest. Made on the heap,
// as Harness.
struct GuestTextures {
    static constexpr GPUVAddr GpuAddr = 0x100000;
    static constexpr DAddr CpuAddr = 0x10000;

    GuestTextures(Harness& h, std::span<const u8> bytes)
        : size{Common::AlignUp(bytes.size(), 0x10000)} {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(24, 12);
        u8* const backing = physical.GetPointerFromRaw<u8>(0x10000);
        std::memcpy(backing, bytes.data(), bytes.size());
        for (u64 page = 0; page < size / 0x1000; ++page) {
            table.entries.GetAndFault(CpuAddr / 0x1000 + page)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(backing) - CpuAddr);
        }
        process->GetMemory().SetCurrentPageTable(*process);
        asid = device.RegisterProcess(&process->GetMemory());
        device.BindInterface(&rasterizer);
        device.Map(CpuAddr, CpuAddr, size, asid);
        memory = std::make_shared<Tegra::MemoryManager>(system, device, 32, 1ULL << 31, 16);
        memory->BindRasterizer(&rasterizer);
        memory->Map(GpuAddr, CpuAddr, size, Tegra::PTEKind::PITCH, true);
        state.memory_manager = memory.get();
        state.payload.emplace(system, *memory, state);
        cache = std::make_unique<Vulkan::TextureCache>(*h.runtime, device);
        cache->CreateChannel(state);
        cache->BindToChannel(0);
    }
    ~GuestTextures() {
        cache.reset();
        memory.reset();
        device.Unmap(CpuAddr, size);
        device.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }

    const u64 size;
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    std::unique_ptr<Vulkan::TextureCache> cache;
    std::unique_ptr<Kernel::KProcess> process;
    Core::Asid asid{};
    std::shared_ptr<Tegra::MemoryManager> memory;
    Tegra::Control::ChannelState state{0};
};

// Images at another size than the guest's: twice it, unless asked.
struct ScaledImages {
    explicit ScaledImages(bool on, u32 up_scale = 2, u32 down_shift = 0) {
        if (on) {
            const f32 factor = static_cast<f32>(up_scale) / static_cast<f32>(1U << down_shift);
            Settings::values.resolution_info = {.up_scale = up_scale,
                                                .down_shift = down_shift,
                                                .up_factor = factor,
                                                .down_factor = 1.0f / factor,
                                                .active = true,
                                                .downscale = factor < 1.0f};
        }
    }
    ~ScaledImages() {
        Settings::values.resolution_info = info;
    }
    const Settings::ResolutionScalingInfo info = Settings::values.resolution_info;
};

// A depth and stencil image the GPU cleared, in a texture cache. Made on the heap, as Harness.
struct DrawnDepthStencil {
    static constexpr u32 Size = 256;
    using PixelFormat = VideoCore::Surface::PixelFormat;

    DrawnDepthStencil(PixelFormat format, bool scaled)
        : texel{format == PixelFormat::D32_FLOAT_S8_UINT
                    ? std::vector<u32>{std::bit_cast<u32>(1.0f), 0x5A}
                    : std::vector<u32>{format == PixelFormat::S8_UINT_D24_UNORM ? 0xFFFFFF5A
                                                                                : 0x5AFFFFFF}},
          guest_bytes{size_t{Size} * Size * texel.size() * sizeof(u32)}, scale{scaled} {
        VideoCommon::ImageInfo info;
        info.format = format;
        info.type = VideoCommon::ImageType::e2D;
        info.size = {Size, Size, 1};
        info.block = {0, 4, 0};
        info.layer_stride = VideoCommon::CalculateLayerStride(info);
        info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
        REQUIRE(VideoCommon::CalculateGuestSizeInBytes(info) == guest_bytes);
        id = Access::Insert(*guest.cache, info, GuestTextures::GpuAddr, GuestTextures::CpuAddr);
        Access::RegisterAllocation(*guest.cache, id);
        auto& image = Image();
        REQUIRE(image.CanPackDepthStencil() == (format != PixelFormat::D32_FLOAT_S8_UINT));
        h.runtime->TransitionImageLayout(image);
        if (scaled) {
            REQUIRE(image.ScaleUp());
        }
        h.scheduler->RequestOutsideRenderPassOperationContext();
        h.scheduler->Record([handle = image.Handle()](Vulkan::vk::CommandBuffer cmdbuf) {
            cmdbuf.ClearDepthStencilImage(
                handle, VK_IMAGE_LAYOUT_GENERAL, {.depth = 1.0f, .stencil = 0x5A},
                VkImageSubresourceRange{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0,
                                        1, 0, 1});
        });
        Access::MarkDrawn(*guest.cache, id);
        h.scheduler->Finish();
    }

    /// Room for the bytes the guest gets, and none for the larger helper they are made in.
    void RefuseHelper() {
        h.staging->ReleaseMemory();
        refusals = 0;
        largest_buffer = guest_bytes;
    }
    Vulkan::Image& Image() {
        return Access::Get(*guest.cache, id);
    }
    bool Cached() const {
        return Access::Contains(*guest.cache, id);
    }
    bool GuestHolds(const std::vector<u32>& expected) {
        std::vector<u32> words(guest_bytes / sizeof(u32));
        guest.device.ReadBlockUnsafe(GuestTextures::CpuAddr, words.data(), guest_bytes);
        for (size_t i = 0; i < words.size(); ++i) {
            if (words[i] != expected[i % expected.size()]) {
                return false;
            }
        }
        return true;
    }

    using Access = VideoCommon::UploadMemoryTestAccess;
    /// The words of a texel as the guest has them.
    const std::vector<u32> texel;
    const size_t guest_bytes;
    const ScaledImages scale;
    Harness h;
    GuestTextures guest{h, std::vector<u8>(guest_bytes)};
    VideoCommon::ImageId id{};
};

// An image was just scaled by a render pass, which leaves the wait to whoever uses it next.
void WaitForPasses(Vulkan::vk::CommandBuffer cmdbuf) {
    static constexpr VkMemoryBarrier barrier{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
    };
    cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           0, barrier);
}

// An image the GPU cleared, multisampled unless asked, in a texture cache. Made on the heap, as
// Harness.
struct DrawnMultisampled {
    using PixelFormat = VideoCore::Surface::PixelFormat;
    using Access = VideoCommon::UploadMemoryTestAccess;
    static constexpr u32 Size = 256;
    static constexpr size_t GuestBytes = size_t{Size} * Size * 4;
    static constexpr u32 OldWord = 0x11223344;

    DrawnMultisampled(PixelFormat format, bool scaled, u32 samples = 4, u32 up_scale = 2,
                      u32 down_shift = 0)
        : word{format == PixelFormat::D32_FLOAT ? std::bit_cast<u32>(0.5f) : 0xFF0000FF},
          scale{scaled, up_scale, down_shift} {
        VideoCommon::ImageInfo info;
        info.format = format;
        info.type = VideoCommon::ImageType::e2D;
        info.size = {Size, Size, 1};
        info.num_samples = samples;
        info.block = {0, 4, 0};
        info.layer_stride = VideoCommon::CalculateLayerStride(info);
        info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
        REQUIRE(VideoCommon::CalculateGuestSizeInBytes(info) == GuestBytes);
        FillGuest(OldWord);
        id = Access::Insert(*guest.cache, info, GuestTextures::GpuAddr, GuestTextures::CpuAddr);
        Access::RegisterAllocation(*guest.cache, id);
        auto& image = Image();
        h.runtime->TransitionImageLayout(image);
        if (scaled) {
            REQUIRE(image.ScaleUp());
        }
        h.scheduler->RequestOutsideRenderPassOperationContext();
        h.scheduler->Record([handle = image.Handle(), depth = format == PixelFormat::D32_FLOAT](
                                Vulkan::vk::CommandBuffer cmdbuf) {
            WaitForPasses(cmdbuf);
            if (depth) {
                cmdbuf.ClearDepthStencilImage(
                    handle, VK_IMAGE_LAYOUT_GENERAL, {.depth = 0.5f, .stencil = 0},
                    VkImageSubresourceRange{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1});
                return;
            }
            cmdbuf.ClearColorImage(handle, VK_IMAGE_LAYOUT_GENERAL,
                                   VkClearColorValue{.float32 = {1.0f, 0.0f, 0.0f, 1.0f}},
                                   VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1});
        });
        Access::MarkDrawn(*guest.cache, id);
        h.scheduler->Finish();
    }

    void FillGuest(u32 value) {
        const std::vector<u32> words(GuestBytes / sizeof(u32), value);
        guest.device.WriteBlockUnsafe(GuestTextures::CpuAddr, words.data(), GuestBytes);
    }
    bool GuestHolds(u32 value) {
        std::vector<u32> words(GuestBytes / sizeof(u32));
        guest.device.ReadBlockUnsafe(GuestTextures::CpuAddr, words.data(), GuestBytes);
        return std::ranges::all_of(words, [value](u32 texel) { return texel == value; });
    }
    Vulkan::Image& Image() {
        return Access::Get(*guest.cache, id);
    }
    bool Cached() const {
        return Access::Contains(*guest.cache, id);
    }
    /// The image of the guest's size holds something older than the scaled one.
    void ClearOriginal() {
        REQUIRE(Image().ScaleDown(true));
        h.scheduler->RequestOutsideRenderPassOperationContext();
        h.scheduler->Record([handle = Image().Handle()](Vulkan::vk::CommandBuffer cmdbuf) {
            WaitForPasses(cmdbuf);
            cmdbuf.ClearColorImage(handle, VK_IMAGE_LAYOUT_GENERAL,
                                   VkClearColorValue{.float32 = {0.0f, 1.0f, 0.0f, 1.0f}},
                                   VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1});
        });
        REQUIRE(Image().ScaleUp(true));
        h.scheduler->Finish();
    }
    void RefuseScratch() {
        refusals = 0;
        no_msaa_scratch = true;
    }

    const u32 word;
    const ScaledImages scale;
    Harness h;
    // The image, and as many bytes after it to copy from.
    GuestTextures guest{h, std::vector<u8>(GuestBytes * 2)};
    VideoCommon::ImageId id{};
};

// The texels of each layer of a color image in RGBA8, as large as the host has them. All the
// samples of a pixel are taken to be the same.
std::vector<u32> ReadLayers(Harness& h, Vulkan::Image& image, u32 scaled_size, u32 num_layers) {
    const Vulkan::vk::Image resolved = h.allocator->CreateImage(VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_A8B8G8R8_UNORM_PACK32,
        .extent = {scaled_size, scaled_size, 1},
        .mipLevels = 1,
        .arrayLayers = num_layers,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });
    auto map =
        h.runtime->DownloadStagingBuffer(size_t{scaled_size} * scaled_size * 4 * num_layers, true);
    h.scheduler->RequestOutsideRenderPassOperationContext();
    h.scheduler->Record([src = image.Handle(), dst = *resolved, buffer = map.buffer,
                         offset = map.offset, samples = image.info.num_samples, num_layers,
                         scaled_size](Vulkan::vk::CommandBuffer cmdbuf) {
        const VkMemoryBarrier all{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        const VkImageMemoryBarrier general{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = dst,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, num_layers},
        };
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, all, {}, general);
        const VkImageSubresourceLayers layers{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, num_layers};
        if (samples == 1) {
            cmdbuf.CopyImage(src, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_GENERAL,
                             VkImageCopy{layers, {}, layers, {}, {scaled_size, scaled_size, 1}});
        } else {
            cmdbuf.ResolveImage(
                src, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_GENERAL,
                VkImageResolve{layers, {}, layers, {}, {scaled_size, scaled_size, 1}});
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, all);
        cmdbuf.CopyImageToBuffer(
            dst, VK_IMAGE_LAYOUT_GENERAL, buffer,
            VkBufferImageCopy{offset, 0, 0, layers, {}, {scaled_size, scaled_size, 1}});
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0,
                               all);
    });
    h.scheduler->Finish();
    std::vector<u32> texels(size_t{scaled_size} * scaled_size * num_layers);
    std::memcpy(texels.data(), map.mapped_span.data(), texels.size() * sizeof(u32));
    h.runtime->FreeDeferredStagingBuffer(map);
    return texels;
}

// Multisampled images with two layers in a texture cache, each layer cleared to its own word, and
// after them as many bytes to copy from. Made on the heap, as Harness.
struct DrawnLayers {
    using PixelFormat = VideoCore::Surface::PixelFormat;
    using Access = VideoCommon::UploadMemoryTestAccess;
    static constexpr u32 Size = 256;
    static constexpr u32 Layers = 2;
    static constexpr u32 LayerWords = Size * Size;
    static constexpr size_t GuestBytes = size_t{LayerWords} * Layers * 4;
    static constexpr u32 OldWord = 0x11223344;
    // The host has as many samples as the guest, so half as many pixels, and twice that scaled.
    static constexpr u32 ScaledSize = Size;
    using Words = std::array<u32, Layers>;
    static constexpr Words Colors{0xFF0000FF, 0xFFFF0000};
    static constexpr Words OtherColors{0xFF00FF00, 0xFFFFFFFF};
    static constexpr Words Depths{0x3F000000, 0x3F400000}; // 0.5 and 0.75

    DrawnLayers() {
        const std::vector<u32> words(GuestBytes / sizeof(u32), OldWord);
        guest.device.WriteBlockUnsafe(GuestTextures::CpuAddr, words.data(), GuestBytes);
    }

    VideoCommon::ImageId Add(PixelFormat format) {
        VideoCommon::ImageInfo info;
        info.format = format;
        info.type = VideoCommon::ImageType::e2D;
        info.size = {Size, Size, 1};
        info.resources.layers = Layers;
        info.num_samples = 4;
        info.block = {0, 4, 0};
        info.layer_stride = VideoCommon::CalculateLayerStride(info);
        info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
        REQUIRE(VideoCommon::CalculateGuestSizeInBytes(info) == GuestBytes);
        const auto id =
            Access::Insert(*guest.cache, info, GuestTextures::GpuAddr, GuestTextures::CpuAddr);
        Access::RegisterAllocation(*guest.cache, id);
        h.runtime->TransitionImageLayout(Image(id));
        return id;
    }
    /// Scales it up without the views and framebuffers that the draws in both directions use: the
    /// next one that needs them makes them.
    void ScaleUpWithoutViews(VideoCommon::ImageId id) {
        refusals = 0;
        refused_framebuffer = 1;
        REQUIRE_FALSE(Image(id).ScaleUp());
        REQUIRE(refusals == 1);
        REQUIRE(Image(id).ScaleUp(true));
    }
    void Draw(VideoCommon::ImageId id, const Words& words) {
        const bool depth = Image(id).info.format == PixelFormat::D32_FLOAT;
        h.scheduler->RequestOutsideRenderPassOperationContext();
        h.scheduler->Record(
            [handle = Image(id).Handle(), depth, words](Vulkan::vk::CommandBuffer cmdbuf) {
                WaitForPasses(cmdbuf);
                for (u32 layer = 0; layer < Layers; ++layer) {
                    const auto channel = [word = words[layer]](u32 shift) {
                        return static_cast<f32>((word >> shift) & 0xFF) / 255.0f;
                    };
                    if (depth) {
                        cmdbuf.ClearDepthStencilImage(
                            handle, VK_IMAGE_LAYOUT_GENERAL,
                            {.depth = std::bit_cast<f32>(words[layer]), .stencil = 0},
                            VkImageSubresourceRange{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1});
                        continue;
                    }
                    cmdbuf.ClearColorImage(
                        handle, VK_IMAGE_LAYOUT_GENERAL,
                        VkClearColorValue{
                            .float32 = {channel(0), channel(8), channel(16), channel(24)}},
                        VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1});
                }
                WaitForPasses(cmdbuf);
            });
        Access::MarkDrawn(*guest.cache, id);
        h.scheduler->Finish();
    }
    Vulkan::Image& Image(VideoCommon::ImageId id) {
        return Access::Get(*guest.cache, id);
    }
    /// How many texels of the host's image aren't the word of their layer.
    std::ptrdiff_t Wrong(VideoCommon::ImageId id, const Words& words) {
        const u32 size = Image(id).IsRescaled() ? ScaledSize : ScaledSize / 2;
        return Wrong(ReadLayers(h, Image(id), size, Layers), words);
    }
    static std::ptrdiff_t Wrong(std::span<const u32> texels, const Words& words) {
        const size_t count = texels.size() / Layers;
        std::ptrdiff_t wrong = std::ssize(texels);
        for (u32 layer = 0; layer < Layers; ++layer) {
            wrong -= std::ranges::count(texels.subspan(layer * count, count), words[layer]);
        }
        return wrong;
    }
    /// The same of guest memory.
    std::ptrdiff_t GuestWrong(const Words& words) {
        std::vector<u32> texels(GuestBytes / sizeof(u32));
        guest.device.ReadBlockUnsafe(GuestTextures::CpuAddr, texels.data(), GuestBytes);
        return Wrong(texels, words);
    }

    const ScaledImages scale{true};
    Harness h;
    GuestTextures guest{h, std::vector<u8>(GuestBytes * 2)};
};

// The engine that copies between the guest's memory and the cached images.
struct DmaEngine {
    DmaEngine(Harness& h, GuestTextures& guest)
        : guest_queue{*h.device, 0x10000}, pass_queue{*h.device, 0x1000},
          runtime{*h.device,   *h.allocator, *h.scheduler,  *h.staging,
                  guest_queue, pass_queue,   *h.descriptors},
          buffers{std::make_unique<Vulkan::BufferCache>(guest.device, runtime)},
          dma{*buffers, *guest.cache, *h.scheduler} {
        buffers->CreateChannel(guest.state);
        buffers->BindToChannel(0);
    }

    Vulkan::GuestDescriptorQueue guest_queue;
    Vulkan::ComputePassDescriptorQueue pass_queue;
    Vulkan::BufferCacheRuntime runtime;
    std::unique_ptr<Vulkan::BufferCache> buffers;
    Vulkan::AccelerateDMA dma;
};

// DMA copies between a drawn image and the bytes after it.
struct DmaToDrawn : DmaEngine {
    using Drawn = DrawnMultisampled;
    static constexpr u32 Word = 0x55667788;

    explicit DmaToDrawn(Drawn& drawn) : DmaEngine{drawn.h, drawn.guest} {
        const std::vector<u32> words(Drawn::GuestBytes / sizeof(u32), Word);
        drawn.guest.device.WriteBlockUnsafe(GuestTextures::CpuAddr + Drawn::GuestBytes,
                                            words.data(), Drawn::GuestBytes);
    }

    /// A square of `size` texels, to `origin` in both directions.
    bool CopyIn(u32 origin, u32 size) {
        return dma.BufferToImage({.length_x = size, .length_y = size}, Buffer(size), Image(origin));
    }
    bool CopyIn(VkRect2D area) {
        auto image = Image(0);
        image.params.origin.x.Assign(static_cast<u32>(area.offset.x));
        image.params.origin.y.Assign(static_cast<u32>(area.offset.y));
        auto buffer = Buffer(area.extent.width);
        buffer.height = area.extent.height;
        return dma.BufferToImage({.length_x = area.extent.width, .length_y = area.extent.height},
                                 buffer, image);
    }
    bool CopyOut() {
        return dma.ImageToBuffer({.length_x = Drawn::Size, .length_y = Drawn::Size}, Image(0),
                                 Buffer(Drawn::Size));
    }

    static Tegra::DMA::ImageOperand Image(u32 origin) {
        Tegra::DMA::ImageOperand operand{.bytes_per_pixel = 4,
                                         .params = {.block_size = {},
                                                    .width = Drawn::Size,
                                                    .height = Drawn::Size,
                                                    .depth = 1,
                                                    .layer = 0,
                                                    .origin = {}},
                                         .address = GuestTextures::GpuAddr};
        operand.params.block_size.height.Assign(4);
        operand.params.origin.x.Assign(origin);
        operand.params.origin.y.Assign(origin);
        return operand;
    }
    static Tegra::DMA::BufferOperand Buffer(u32 size) {
        return {.pitch = size * 4,
                .width = size,
                .height = size,
                .address = GuestTextures::GpuAddr + Drawn::GuestBytes};
    }
};

// The scaled image of a drawn one in RGBA8, bit by bit. The samples of a multisampled one are the
// texels of an image they are drawn from and to.
struct ScaledTexels {
    using Drawn = DrawnMultisampled;
    explicit ScaledTexels(Drawn& drawn_)
        : drawn{drawn_},
          texels{drawn.h.allocator->CreateImage(VkImageCreateInfo{
              .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
              .pNext = nullptr,
              .flags = 0,
              .imageType = VK_IMAGE_TYPE_2D,
              .format = VK_FORMAT_A8B8G8R8_UNORM_PACK32,
              .extent = {size, size, 1},
              .mipLevels = 1,
              .arrayLayers = 1,
              .samples = VK_SAMPLE_COUNT_1_BIT,
              .tiling = VK_IMAGE_TILING_OPTIMAL,
              .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
              .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
              .queueFamilyIndexCount = 0,
              .pQueueFamilyIndices = nullptr,
              .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
          })} {
        Record([image = *texels](Vulkan::vk::CommandBuffer cmdbuf) {
            cmdbuf.PipelineBarrier(
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                VkImageMemoryBarrier{
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = 0,
                    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = image,
                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                });
        });
    }

    void Write(const std::vector<u32>& words) {
        auto map = drawn.h.runtime->UploadStagingBuffer(bytes, true);
        std::memcpy(map.mapped_span.data(), words.data(), bytes);
        Record([buffer = map.buffer, region = Region(map.offset),
                image = *texels](Vulkan::vk::CommandBuffer cmdbuf) {
            cmdbuf.CopyBufferToImage(buffer, image, VK_IMAGE_LAYOUT_GENERAL, region);
        });
        Copy(false);
        drawn.h.scheduler->Finish();
        drawn.h.runtime->FreeDeferredStagingBuffer(map);
    }

    std::vector<u32> Read() {
        auto map = drawn.h.runtime->DownloadStagingBuffer(bytes, true);
        Copy(true);
        Record([buffer = map.buffer, region = Region(map.offset),
                image = *texels](Vulkan::vk::CommandBuffer cmdbuf) {
            cmdbuf.CopyImageToBuffer(image, VK_IMAGE_LAYOUT_GENERAL, buffer, region);
        });
        drawn.h.scheduler->Finish();
        std::vector<u32> words(bytes / sizeof(u32));
        std::memcpy(words.data(), map.mapped_span.data(), bytes);
        drawn.h.runtime->FreeDeferredStagingBuffer(map);
        return words;
    }

    const u32 size = Settings::values.resolution_info.ScaleUp(Drawn::Size);
    const size_t bytes = size_t{size} * size * sizeof(u32);

private:
    VkBufferImageCopy Region(VkDeviceSize offset) const {
        return {.bufferOffset = offset,
                .bufferRowLength = 0,
                .bufferImageHeight = 0,
                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .imageOffset = {0, 0, 0},
                .imageExtent = {size, size, 1}};
    }

    /// Everything before is done and seen, and what comes next waits for it.
    template <typename Func>
    void Record(Func func) {
        drawn.h.scheduler->RequestOutsideRenderPassOperationContext();
        drawn.h.scheduler->Record([func](Vulkan::vk::CommandBuffer cmdbuf) {
            static constexpr VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT |
                                 VK_ACCESS_HOST_READ_BIT,
            };
            constexpr VkPipelineStageFlags all =
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT;
            cmdbuf.PipelineBarrier(all, all, 0, barrier);
            func(cmdbuf);
            cmdbuf.PipelineBarrier(all, all, 0, barrier);
        });
    }

    void Copy(bool from_image) {
        REQUIRE(drawn.Image().IsRescaled());
        const VkImage image = drawn.Image().Handle();
        const VkImage src = from_image ? image : *texels;
        const VkImage dst = from_image ? *texels : image;
        const u32 samples = drawn.Image().info.num_samples;
        if (samples == 1) {
            Record([src, dst, size = size](Vulkan::vk::CommandBuffer cmdbuf) {
                cmdbuf.CopyImage(src, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_GENERAL,
                                 VkImageCopy{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                             .srcOffset = {0, 0, 0},
                                             .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                             .dstOffset = {0, 0, 0},
                                             .extent = {size, size, 1}});
            });
            return;
        }
        // In pixels of the image that is drawn into.
        const u32 extent = from_image ? size : size / 2;
        const VideoCommon::ImageCopy copy{.src_subresource = {},
                                          .dst_subresource = {},
                                          .src_offset = {},
                                          .dst_offset = {},
                                          .extent = {extent, extent, 1}};
        const auto format = Drawn::PixelFormat::A8B8G8R8_UNORM;
        drawn.h.blit->CopyMSAA(*drawn.h.render_passes, dst, format, src, format, samples,
                               std::span{&copy, 1}, from_image);
    }

    Drawn& drawn;
    Vulkan::vk::Image texels;
};

// The errors logged while it is there.
struct ErrorLines {
    ErrorLines() {
        Tests::InitializeTestLog();
        Common::Log::SetGlobalFilter(Common::Log::Filter{Common::Log::Level::Error});
        Common::Log::SetRingCapacity(0);
        Common::Log::SetRingCapacity(256);
    }
    ~ErrorLines() {
        Common::Log::SetRingCapacity(0);
        Common::Log::Filter filter;
        filter.ParseFilterString(Settings::values.log_filter.GetValue());
        Common::Log::SetGlobalFilter(filter);
    }
    static auto Count(std::string_view text) {
        return std::ranges::count_if(Common::Log::ReadRing(0), [text](const auto& line) {
            return line.text.find(text) != std::string::npos;
        });
    }
};

} // Anonymous namespace

TEST_CASE("FXAA keeps the source when its second image gets no memory",
          "[video_core][vulkan][upload_staging_memory][fxaa]") {
    const auto h = std::make_unique<Harness>();
    const auto& device = *h->device;
    auto& allocator = *h->allocator;
    auto& scheduler = *h->scheduler;
    constexpr VkExtent2D extent{64, 32};
    constexpr auto format = VK_FORMAT_R8G8B8A8_UNORM;
    auto input = Vulkan::CreateWrappedImage(allocator, extent, format);
    auto view = Vulkan::CreateWrappedImageView(device, input, format);
    const std::vector<u8> pixels(extent.width * extent.height * 4, 128);
    Vulkan::UploadImage(device, allocator, scheduler, input, extent, format, pixels);
    scheduler.Finish();
    const auto result = GENERATE(VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                                 VK_ERROR_DEVICE_LOST);
    CAPTURE(result);
    views_destroyed = 0;
    fxaa_failure = result;
    if (result == VK_ERROR_DEVICE_LOST) {
        try {
            Vulkan::FXAA pass(device, allocator, 2, extent);
            FAIL("Device loss must propagate");
        } catch (const Vulkan::vk::Exception& error) {
            CHECK(error.GetResult() == result);
        }
        return;
    }
    Vulkan::FXAA pass(device, allocator, 2, extent);
    REQUIRE(fxaa_requests >= 2);
    CHECK(views_destroyed == 1);
    const u32 requests = fxaa_requests;
    VkImage image = *input;
    VkImageView image_view = *view;
    for (size_t i = 0; i < 2; ++i) {
        pass.Draw(device, scheduler, i, &image, &image_view);
        CHECK(image == *input);
        CHECK(image_view == *view);
    }
    CHECK(fxaa_requests == requests);
    fxaa_failure = VK_SUCCESS;
    Vulkan::FXAA next(device, allocator, 2, extent);
    next.Draw(device, scheduler, 1, &image, &image_view);
    scheduler.Finish();
    CHECK(image != *input);
    CHECK(image_view != *view);
}

TEST_CASE("An upload buffer without memory is logged, but not at every try",
          "[video_core][vulkan][upload_staging_memory]") {
    const auto h = std::make_unique<Harness>();
    Tests::InitializeTestLog();
    Common::Log::SetGlobalFilter(Common::Log::Filter{Common::Log::Level::Error});
    Common::Log::SetRingCapacity(0);
    Common::Log::SetRingCapacity(256);
    SCOPE_EXIT {
        Common::Log::SetRingCapacity(0);
        Common::Log::Filter filter;
        filter.ParseFilterString(Settings::values.log_filter.GetValue());
        Common::Log::SetGlobalFilter(filter);
    };
    const auto lines = [](size_t size) {
        const std::string text = fmt::format("No memory for a {} byte staging buffer", size);
        return std::ranges::count_if(Common::Log::ReadRing(0), [&](const auto& line) {
            return line.text.find(text) != std::string::npos;
        });
    };
    constexpr size_t Small = 24 << 20;
    constexpr size_t Large = 48 << 20;
    no_memory = true;
    for (int i = 0; i < 3; ++i) {
        CHECK_THROWS_AS(h->runtime->UploadStagingBuffer(Small), std::bad_alloc);
        CHECK(lines(Small) == 1);
    }
    CHECK_THROWS_AS(h->runtime->UploadStagingBuffer(Large), std::bad_alloc);
    CHECK(lines(Large) == 1);
}

TEST_CASE("An upload buffer the device has no memory for is a std::bad_alloc",
          "[video_core][vulkan][upload_staging_memory]") {
    // More than the stream buffer holds (at most 16 MiB with the harness's divisor of 8), or it
    // would stand in for the buffer.
    constexpr size_t Size = 24 << 20;
    const auto h = std::make_unique<Harness>();
    const bool deferred = GENERATE(false, true);
    CAPTURE(deferred);
    refusals = 0;

    SECTION("no device memory") {
        no_memory = true;
        CHECK_THROWS_AS(h->runtime->UploadStagingBuffer(Size, deferred), std::bad_alloc);
        CHECK(refusals != 0);
        // With memory again, the next try gets it.
        no_memory = false;
        auto buffer = h->runtime->UploadStagingBuffer(Size, deferred);
        CHECK(buffer.mapped_span.size() >= Size);
        if (deferred) {
            h->runtime->FreeDeferredStagingBuffer(buffer);
        }
    }
    SECTION("another failure") {
        lost_device = true;
        try {
            static_cast<void>(h->runtime->UploadStagingBuffer(Size, deferred));
            FAIL("The buffer was made");
        } catch (const Vulkan::vk::Exception& exception) {
            CHECK(exception.GetResult() == VK_ERROR_DEVICE_LOST);
        }
        CHECK(refusals != 0);
    }
}

TEST_CASE("A staging buffer the device has no memory for is nothing, or an exception",
          "[video_core][vulkan][upload_staging_memory]") {
    constexpr size_t Size = 24 << 20;
    const auto h = std::make_unique<Harness>();
    const auto usage = GENERATE(Vulkan::MemoryUsage::DeviceLocal, Vulkan::MemoryUsage::Download);
    const bool deferred = GENERATE(false, true);
    CAPTURE(usage, deferred);
    refusals = 0;
    no_memory = true;
    CHECK_FALSE(h->staging->TryRequest(Size, usage, deferred));
    CHECK(refusals != 0);
    Common::MemoryNumbers::ForgetRefused();
    CHECK_THROWS_AS(h->staging->Request(Size, usage, deferred), Vulkan::vk::Exception);
    // An automatic report has the size of the buffer that was refused, a power of two.
    const auto refusal = Common::MemoryNumbers::LastRefusal();
    REQUIRE(refusal);
    CHECK(refusal->refused_pc.value_or(0) + refusal->refused_graphics.value_or(0) == 32 << 20);
    Common::MemoryNumbers::ForgetRefused();
    no_memory = false;
    auto buffer = h->staging->TryRequest(Size, usage, deferred);
    REQUIRE(buffer);
    CHECK(buffer->buffer != VK_NULL_HANDLE);
    if (deferred) {
        h->staging->FreeDeferred(*buffer);
    }
}

TEST_CASE("Guest buffer recovery releases arena uploads only after their stamp completes",
          "[video_core][vulkan][vulkan_buffer_oom]") {
    const bool previous = Settings::values.render_thread.GetValue();
    Settings::values.render_thread.SetValue(true);
    SCOPE_EXIT {
        Settings::values.render_thread.SetValue(previous);
        Common::MemoryNumbers::ForgetRefused();
    };
    const auto h = std::make_unique<Harness>();
    if (!h->scheduler->BufferArenaEnabled()) {
        SKIP("Buffer arena disabled or unsupported");
    }
    Vulkan::GuestDescriptorQueue guest_queue{*h->device, 0x10000};
    Vulkan::ComputePassDescriptorQueue pass_queue{*h->device, 0x1000};
    Vulkan::BufferCacheRuntime runtime{*h->device, *h->allocator, *h->scheduler, *h->staging,
                                       guest_queue, pass_queue, *h->descriptors};
    constexpr size_t Size = (10 << 20) + (320 << 10);
    const auto upload = runtime.UploadStagingBuffer(16 << 20);
    release_for_retry = upload.buffer;
    largest_buffer = Size - 1;
    const auto create = [&] { return Vulkan::Buffer(runtime, 0x100000, Size, false); };
    const u64 tick = h->scheduler->CurrentTick();
    REQUIRE_THROWS_AS(create(), Vulkan::vk::Exception);
    REQUIRE(release_for_retry.load() == upload.buffer);
    REQUIRE(h->scheduler->CurrentTick() == tick);

    runtime.Arena().TickFrame();
    h->scheduler->Flush();
    const u64 epoch = h->scheduler->RecordingEpoch();
    refusals = 0;
    const auto buffer = create();
    CHECK(refusals != 0);
    CHECK(release_for_retry.load() == VK_NULL_HANDLE);
    CHECK(h->scheduler->RecordingEpoch() == epoch);
    constexpr size_t Bytes = 4096;
    const auto readback = h->allocator->CreateBuffer(
        {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
         .size = Bytes,
         .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
         .sharingMode = VK_SHARING_MODE_EXCLUSIVE},
        Vulkan::MemoryUsage::Download);
    runtime.ClearBuffer(buffer.Handle(), Size - Bytes, Bytes, 0x5a5a5a5a);
    const VideoCommon::BufferCopy copy{Size - Bytes, 0, Bytes};
    runtime.CopyBuffer(*readback, buffer.Handle(), {&copy, 1}, true, false);
    runtime.FinishForHostRead();
    readback.Invalidate();
    REQUIRE(readback.Mapped().size() == Bytes);
    CHECK(std::ranges::all_of(readback.Mapped(), [](u8 b) { return b == 0x5a; }));
}

TEST_CASE("An ASTC array is transcoded in the batches the device has memory for",
          "[video_core][vulkan][upload_staging_memory]") {
    const auto array =
        std::make_unique<AstcArray>(VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM, 256, 9, 7);
    REQUIRE_FALSE(array->h.device->IsOptimalAstcSupported());

    Vulkan::Image whole(*array->h.runtime, array->info, 0x100000, 0);
    array->Watch(whole);
    array->Upload(whole, VK_WHOLE_SIZE);
    const std::vector<u8> expected = array->Download(whole);
    CHECK(refusals == 0);
    CHECK(watch.barriers != 0);
    CHECK(watch.copied_layers == std::vector<u32>{7});
    CHECK(watch.wrong == 0);

    // A layer's blocks take 87 KiB, in a buffer of 128 KiB.
    Vulkan::Image image(*array->h.runtime, array->info, 0x900000, 0);
    array->Watch(image);
    std::vector<u32> batches;
    SECTION("two layers at a time") {
        batches = {2, 2, 2, 1};
        array->Upload(image, 256 << 10);
        CHECK(refusals != 0);
        CHECK(False(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    }
    SECTION("one layer at a time") {
        batches = {1, 1, 1, 1, 1, 1, 1};
        array->Upload(image, 128 << 10);
        CHECK(refusals != 0);
        CHECK(False(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    }
    SECTION("not even one, until a later try") {
        // The texture cache keeps an image whose upload throws this for a later one.
        CHECK_THROWS_AS(array->Upload(image, 64 << 10), std::bad_alloc);
        CHECK(refusals != 0);
        batches = {7};
        array->Upload(image, VK_WHOLE_SIZE);
        CHECK(False(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    }
    CHECK(array->Download(image) == expected);
    CHECK(watch.wrong == 0);
    CHECK(watch.copied_layers == batches);
}

TEST_CASE("An ASTC array decoded a layer at a time asks for one layer's blocks",
          "[video_core][vulkan][upload_staging_memory]") {
    // A layer's decode takes 85 MiB of the 128 MiB a batch may, and its blocks 16 MiB.
    const auto array =
        std::make_unique<AstcArray>(VideoCore::Surface::PixelFormat::ASTC_2D_8X8_UNORM, 4096, 1, 2);
    REQUIRE_FALSE(array->h.device->IsOptimalAstcSupported());
    Vulkan::Image image(*array->h.runtime, array->info, 0x100000, 0);
    array->Watch(image);
    array->Upload(image, 16 << 20);
    CHECK(refusals == 0);
    CHECK(False(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    const std::vector<u8> bytes = array->Download(image);
    CHECK(watch.wrong == 0);
    CHECK(watch.copied_layers == std::vector<u32>{1, 1});
    // Each layer has the blocks it gets as an image of its own.
    const std::vector<u8> first = array->UploadAlone(0, 0x10000000);
    const std::vector<u8> second = array->UploadAlone(1, 0x20000000);
    CHECK(first != second);
    REQUIRE(bytes.size() == first.size() + second.size());
    CHECK(std::equal(first.begin(), first.end(), bytes.begin()));
    CHECK(std::equal(second.begin(), second.end(), bytes.begin() + first.size()));
}

TEST_CASE("The texture cache keeps an ASTC array without memory for a layer, and uploads it later",
          "[video_core][vulkan][upload_staging_memory]") {
    using Access = VideoCommon::UploadMemoryTestAccess;
    const auto array =
        std::make_unique<AstcArray>(VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM, 256, 9, 7);
    REQUIRE_FALSE(array->h.device->IsOptimalAstcSupported());

    const auto guest = std::make_unique<GuestTextures>(array->h, array->guest);
    auto& cache = *guest->cache;
    const auto id =
        Access::Insert(cache, array->info, GuestTextures::GpuAddr, GuestTextures::CpuAddr);
    auto& image = Access::Get(cache, id);
    REQUIRE(True(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    array->Watch(image);

    // The guest's bytes fit in the stream buffer, and a layer's blocks take 128 KiB. The fused pass
    // needs no decode image, but the whole array's blocks in one buffer.
    const bool no_decode_image = GENERATE(false, true);
    CAPTURE(no_decode_image);
    refusals = 0;
    largest_buffer = (no_decode_image ? 128 : 64) << 10;
    no_storage_images = no_decode_image;
    CHECK_NOTHROW(Access::Refresh(cache, id));
    largest_buffer = VK_WHOLE_SIZE;
    no_storage_images = false;
    CHECK(refusals != 0);
    CHECK(Access::Uploads(cache) == 0);
    CHECK(True(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    array->h.scheduler->Finish();
    CHECK(watch.copied_layers.empty());
    CHECK(std::ranges::all_of(
        watch.layouts, [](VkImageLayout layout) { return layout == VK_IMAGE_LAYOUT_GENERAL; }));

    Access::Refresh(cache, id);
    CHECK(Access::Uploads(cache) == 1);
    CHECK(False(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    const std::vector<u8> bytes = array->Download(image);
    CHECK(watch.copied_layers == std::vector<u32>{7});
    CHECK(watch.wrong == 0);
    // Only now: before, it would leave a decode image to borrow.
    Vulkan::Image whole(*array->h.runtime, array->info, 0x900000, 0);
    array->Upload(whole, VK_WHOLE_SIZE);
    CHECK(bytes == array->Download(whole));
}

TEST_CASE("An ASTC array whose second batch fails keeps what the first one uses",
          "[video_core][vulkan][upload_staging_memory]") {
    using Access = VideoCommon::UploadMemoryTestAccess;
    const auto array =
        std::make_unique<AstcArray>(VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM, 256, 9, 7);
    REQUIRE_FALSE(array->h.device->IsOptimalAstcSupported());
    const auto upload_whole = [&array] {
        Vulkan::Image whole(*array->h.runtime, array->info, 0x900000, 0);
        array->Upload(whole, VK_WHOLE_SIZE);
        return array->Download(whole);
    };
    // The failed transcode makes its decode image, or takes the one an earlier transcode left.
    const bool new_decode_image = GENERATE(true, false);
    CAPTURE(new_decode_image);
    if (!new_decode_image) {
        upload_whole();
        array->h.staging->ReleaseMemory();
    }

    const auto guest = std::make_unique<GuestTextures>(array->h, array->guest);
    auto& cache = *guest->cache;
    const auto id =
        Access::Insert(cache, array->info, GuestTextures::GpuAddr, GuestTextures::CpuAddr);
    auto& image = Access::Get(cache, id);
    array->Watch(image);

    // Room for two layers' blocks. The first two layers are recorded when the lack of memory comes.
    largest_buffer = 256 << 10;
    array->h.runtime->before_transcode_group = [](u32 first_layer) {
        if (first_layer != 0) {
            throw std::bad_alloc{};
        }
    };
    views_destroyed = 0;
    CHECK_NOTHROW(Access::Refresh(cache, id));
    array->h.runtime->before_transcode_group = nullptr;
    CHECK(True(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    // Nothing is submitted yet, so nothing that the commands use may be gone.
    CHECK(views_destroyed == 0);
    array->h.scheduler->Finish();
    CHECK(watch.copied_layers == std::vector<u32>{2});
    CHECK(std::ranges::all_of(
        watch.layouts, [](VkImageLayout layout) { return layout == VK_IMAGE_LAYOUT_GENERAL; }));

    // The block buffer went back to the pool, which can free it now that the GPU is done.
    CHECK(array->h.staging->CachedBytes(Vulkan::MemoryUsage::DeviceLocal) != 0);
    array->h.staging->ReleaseMemory();
    CHECK(array->h.staging->CachedBytes(Vulkan::MemoryUsage::DeviceLocal) == 0);
    // The next try uploads all the layers.
    Access::Refresh(cache, id);
    CHECK(False(image.flags & VideoCommon::ImageFlagBits::CpuModified));
    largest_buffer = VK_WHOLE_SIZE;
    const std::vector<u8> bytes = array->Download(image);
    CHECK(watch.copied_layers == std::vector<u32>{2, 2, 2, 2, 1});
    CHECK(watch.wrong == 0);
    CHECK(bytes == upload_whole());
}

TEST_CASE("An ASTC array whose first batch fails leaves no decode image without a layout",
          "[video_core][vulkan][upload_staging_memory]") {
    const auto array =
        std::make_unique<AstcArray>(VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM, 256, 9, 7);
    REQUIRE_FALSE(array->h.device->IsOptimalAstcSupported());
    Vulkan::Image image(*array->h.runtime, array->info, 0x100000, 0);
    // The first upload makes the decode image, and fails before a command uses it. If it stayed,
    // the next one would take it for an image that has a layout.
    const VkDeviceSize largest = GENERATE(VkDeviceSize{256 << 10}, VK_WHOLE_SIZE);
    CAPTURE(largest);
    array->h.runtime->before_transcode_group = [](u32) { throw std::bad_alloc{}; };
    views_destroyed = 0;
    CHECK_THROWS_AS(array->Upload(image, largest), std::bad_alloc);
    array->h.runtime->before_transcode_group = nullptr;
    CHECK(views_destroyed != 0);

    array->Upload(image, largest);
    const std::vector<u8> bytes = array->Download(image);
    Vulkan::Image whole(*array->h.runtime, array->info, 0x900000, 0);
    array->Upload(whole, VK_WHOLE_SIZE);
    CHECK(bytes == array->Download(whole));
}

TEST_CASE("An ASTC upload without memory leaves an earlier one's decode image alone",
          "[video_core][vulkan][upload_staging_memory]") {
    const auto array =
        std::make_unique<AstcArray>(VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM, 256, 9, 7);
    REQUIRE_FALSE(array->h.device->IsOptimalAstcSupported());
    std::vector<u8> expected;
    {
        Vulkan::Image whole(*array->h.runtime, array->info, 0x900000, 0);
        array->Upload(whole, VK_WHOLE_SIZE);
        expected = array->Download(whole);
    }
    Vulkan::Image first(*array->h.runtime, array->info, 0x100000, 0);
    Vulkan::Image second(*array->h.runtime, array->info, 0x500000, 0);
    array->Upload(first, 128 << 10);

    // The second borrows the first one's decode image, which the GPU may still be reading, and
    // finds no memory for its blocks. Upload waits for what is submitted, but the first one's last
    // encode is recorded after its submit, so it is still in the open tick.
    views_destroyed = 0;
    CHECK_THROWS_AS(array->Upload(second, 64 << 10), std::bad_alloc);
    CHECK(refusals != 0);
    CHECK(views_destroyed == 0);
    CHECK(array->Download(first) == expected);

    array->Upload(second, VK_WHOLE_SIZE);
    CHECK(array->Download(second) == expected);
}

TEST_CASE("An image moved to device memory keeps its contents",
          "[video_core][vulkan][host_placement]") {
    const bool scaled = GENERATE(false, true);
    CAPTURE(scaled);
    const auto drawn = std::make_unique<DrawnDepthStencil>(
        VideoCore::Surface::PixelFormat::D32_FLOAT_S8_UINT, scaled);
    const VkImage host_image = drawn->Image().Handle();
    const Vulkan::Image old = drawn->Image().MoveToDeviceMemory();
    CHECK(old.Handle() == host_image);
    CHECK(drawn->Image().Handle() != host_image);
    CHECK(drawn->Image().IsRescaled() == scaled);
    drawn->guest.cache->DownloadMemory(GuestTextures::CpuAddr, drawn->guest_bytes);
    CHECK(drawn->GuestHolds(drawn->texel));
}

TEST_CASE("The collector keeps a depth and stencil image it has no memory to pack",
          "[video_core][vulkan][collector_writeback]") {
    using Access = VideoCommon::UploadMemoryTestAccess;
    using VideoCore::Surface::PixelFormat;
    const auto format = GENERATE(PixelFormat::S8_UINT_D24_UNORM, PixelFormat::D24_UNORM_S8_UINT);
    const bool scaled = GENERATE(false, true);
    CAPTURE(format, scaled);
    const auto drawn = std::make_unique<DrawnDepthStencil>(format, scaled);
    auto& cache = *drawn->guest.cache;

    drawn->RefuseHelper();
    REQUIRE_NOTHROW(Access::Collect(cache));
    CHECK(refusals != 0);
    REQUIRE(drawn->Cached());
    CHECK(True(drawn->Image().flags & VideoCommon::ImageFlagBits::GpuModified));
    CHECK(drawn->Image().IsRescaled() == scaled);
    CHECK(drawn->GuestHolds({0}));

    largest_buffer = VK_WHOLE_SIZE;
    Access::Collect(cache);
    CHECK_FALSE(drawn->Cached());
    CHECK(drawn->GuestHolds(drawn->texel));
    // Both buffers went back to the pool.
    drawn->h.scheduler->Finish();
    drawn->h.staging->ReleaseMemory();
    CHECK(drawn->h.staging->CachedBytes(Vulkan::MemoryUsage::DeviceLocal) == 0);
    CHECK(drawn->h.staging->CachedBytes(Vulkan::MemoryUsage::Download) == 0);
}

TEST_CASE("The collector writes a D32S8 image back without memory for its scratch",
          "[video_core][vulkan][collector_writeback]") {
    using Access = VideoCommon::UploadMemoryTestAccess;
    const bool scaled = GENERATE(false, true);
    CAPTURE(scaled);
    const auto drawn = std::make_unique<DrawnDepthStencil>(
        VideoCore::Surface::PixelFormat::D32_FLOAT_S8_UINT, scaled);
    drawn->RefuseHelper();
    REQUIRE_NOTHROW(Access::Collect(*drawn->guest.cache));
    CHECK(refusals != 0);
    CHECK_FALSE(drawn->Cached());
    CHECK(drawn->GuestHolds(drawn->texel));
}

TEST_CASE("A guest read of a depth and stencil image without memory to pack it is an error",
          "[video_core][vulkan][collector_writeback]") {
    const auto drawn = std::make_unique<DrawnDepthStencil>(
        VideoCore::Surface::PixelFormat::D24_UNORM_S8_UINT, false);
    auto& cache = *drawn->guest.cache;
    SECTION("without memory") {
        drawn->RefuseHelper();
        // Not a quiet return: the reader would take the old bytes for the image's.
        CHECK_THROWS_AS(
            cache.DownloadMemory(GuestTextures::CpuAddr, drawn->guest_bytes),
            Vulkan::vk::Exception);
        CHECK(refusals != 0);
        CHECK(drawn->GuestHolds({0}));
    }
    SECTION("with memory") {
        cache.DownloadMemory(GuestTextures::CpuAddr, drawn->guest_bytes);
        CHECK(drawn->GuestHolds(drawn->texel));
    }
}

TEST_CASE("The collector keeps a multisampled image it has no memory to copy out",
          "[video_core][vulkan][collector_writeback][msaa_scratch]") {
    using Drawn = DrawnMultisampled;
    const auto format =
        GENERATE(Drawn::PixelFormat::A8B8G8R8_UNORM, Drawn::PixelFormat::D32_FLOAT);
    const bool scaled = GENERATE(false, true);
    CAPTURE(format, scaled);
    const auto drawn = std::make_unique<Drawn>(format, scaled);
    auto& cache = *drawn->guest.cache;

    drawn->RefuseScratch();
    REQUIRE_NOTHROW(Drawn::Access::Collect(cache));
    CHECK(refusals != 0);
    REQUIRE(drawn->Cached());
    CHECK(True(drawn->Image().flags & VideoCommon::ImageFlagBits::GpuModified));
    CHECK(drawn->Image().IsRescaled() == scaled);
    CHECK(drawn->GuestHolds(Drawn::OldWord));

    no_msaa_scratch = false;
    Drawn::Access::Collect(cache);
    CHECK_FALSE(drawn->Cached());
    // Scaling a multisampled image back doesn't keep its contents yet, with or without memory.
    if (!scaled) {
        CHECK(drawn->GuestHolds(drawn->word));
    }
}

TEST_CASE("A guest read of a multisampled image without memory to copy it out is tried again",
          "[video_core][vulkan][msaa_scratch]") {
    using Drawn = DrawnMultisampled;
    using VideoCommon::ImageFlagBits;
    const auto format =
        GENERATE(Drawn::PixelFormat::A8B8G8R8_UNORM, Drawn::PixelFormat::D32_FLOAT);
    CAPTURE(format);
    const auto drawn = std::make_unique<Drawn>(format, false);
    auto& cache = *drawn->guest.cache;
    const auto read = [&cache] { cache.DownloadMemory(GuestTextures::CpuAddr, Drawn::GuestBytes); };
    const auto traps = [&cache] {
        return Drawn::Access::ReadsTrap(cache, GuestTextures::CpuAddr, Drawn::GuestBytes);
    };
    SECTION("without memory") {
        drawn->Image().flags &= ~ImageFlagBits::GpuModified;
        Drawn::Access::Track(cache, drawn->id);
        Drawn::Access::MarkDrawn(cache, drawn->id);
        REQUIRE(traps());
        const ErrorLines lines;
        drawn->RefuseScratch();
        for (u32 i = 0; i < 3; ++i) {
            refusals = 0;
            REQUIRE_NOTHROW(read());
            CHECK(refusals != 0);
        }
        CHECK(lines.Count("multisampled image") == 1);
        CHECK(drawn->GuestHolds(Drawn::OldWord));
        CHECK(True(drawn->Image().flags & ImageFlagBits::GpuModified));

        // The guest's reads leave the image alone for a while.
        cache.TickFrame();
        CHECK_FALSE(traps());
        for (u32 frame = 0; frame < 60; ++frame) {
            cache.TickFrame();
        }
        CHECK(traps());
        no_msaa_scratch = false;
        read();
        CHECK_FALSE(traps());
    }
    SECTION("with memory") {
        read();
    }
    CHECK(False(drawn->Image().flags & ImageFlagBits::GpuModified));
    CHECK(drawn->GuestHolds(drawn->word));
}

TEST_CASE("A multisampled image read late doesn't land over one drawn after it",
          "[video_core][vulkan][msaa_scratch]") {
    using Drawn = DrawnMultisampled;
    const auto drawn = std::make_unique<Drawn>(Drawn::PixelFormat::A8B8G8R8_UNORM, false);
    auto& h = drawn->h;
    auto& cache = *drawn->guest.cache;
    VideoCommon::ImageInfo info = drawn->Image().info;
    info.num_samples = 1;
    const auto newer =
        Drawn::Access::Insert(cache, info, GuestTextures::GpuAddr, GuestTextures::CpuAddr);
    Drawn::Access::RegisterAllocation(cache, newer);
    auto& image = Drawn::Access::Get(cache, newer);
    h.runtime->TransitionImageLayout(image);
    h.scheduler->RequestOutsideRenderPassOperationContext();
    h.scheduler->Record([handle = image.Handle()](Vulkan::vk::CommandBuffer cmdbuf) {
        cmdbuf.ClearColorImage(handle, VK_IMAGE_LAYOUT_GENERAL,
                               VkClearColorValue{.float32 = {0.0f, 1.0f, 0.0f, 1.0f}},
                               VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1});
    });
    Drawn::Access::MarkDrawn(cache, newer);
    constexpr u32 NewerWord = 0xFF00FF00;

    drawn->RefuseScratch();
    REQUIRE_NOTHROW(cache.DownloadMemory(GuestTextures::CpuAddr, Drawn::GuestBytes));
    CHECK(refusals != 0);
    CHECK(drawn->GuestHolds(NewerWord));
    no_msaa_scratch = false;
    cache.DownloadMemory(GuestTextures::CpuAddr, Drawn::GuestBytes);
    CHECK(drawn->GuestHolds(NewerWord));
}

TEST_CASE("A fence's download of a multisampled image without memory leaves guest memory",
          "[video_core][vulkan][msaa_scratch]") {
    using Drawn = DrawnMultisampled;
    const auto drawn = std::make_unique<Drawn>(Drawn::PixelFormat::A8B8G8R8_UNORM, false);
    auto& cache = *drawn->guest.cache;
    const auto flush = [&] {
        Drawn::Access::QueueDownload(cache, drawn->id);
        cache.CommitAsyncFlushes();
        drawn->h.scheduler->Finish();
        cache.PopAsyncFlushes();
    };
    drawn->RefuseScratch();
    REQUIRE_NOTHROW(flush());
    CHECK(refusals != 0);
    CHECK(drawn->GuestHolds(Drawn::OldWord));
    CHECK(True(drawn->Image().flags & VideoCommon::ImageFlagBits::GpuModified));
    no_msaa_scratch = false;
    flush();
    CHECK(drawn->GuestHolds(drawn->word));
}

TEST_CASE("Remapping part of a multisampled image without memory leaves guest memory",
          "[video_core][vulkan][msaa_scratch]") {
    using Drawn = DrawnMultisampled;
    const auto drawn = std::make_unique<Drawn>(Drawn::PixelFormat::A8B8G8R8_UNORM, false);
    auto& cache = *drawn->guest.cache;
    const bool refused = GENERATE(true, false);
    CAPTURE(refused);
    refusals = 0;
    no_msaa_scratch = refused;
    REQUIRE_NOTHROW(Drawn::Access::Unmap(cache, GuestTextures::GpuAddr, Drawn::GuestBytes / 2));
    CHECK((refusals != 0) == refused);
    CHECK(drawn->GuestHolds(refused ? Drawn::OldWord : drawn->word));
    CHECK(False(drawn->Image().flags & VideoCommon::ImageFlagBits::GpuModified));
}

TEST_CASE("A multisampled upload without memory to copy it in is tried again",
          "[video_core][vulkan][msaa_scratch]") {
    using Drawn = DrawnMultisampled;
    using VideoCommon::ImageFlagBits;
    const bool scaled = GENERATE(false, true);
    CAPTURE(scaled);
    const auto drawn = std::make_unique<Drawn>(Drawn::PixelFormat::A8B8G8R8_UNORM, scaled);
    auto& cache = *drawn->guest.cache;
    constexpr u32 NewWord = 0x55667788;
    drawn->FillGuest(NewWord);
    drawn->Image().flags &= ~ImageFlagBits::GpuModified;
    drawn->Image().flags |= ImageFlagBits::CpuModified;

    drawn->RefuseScratch();
    REQUIRE_NOTHROW(Drawn::Access::Refresh(cache, drawn->id));
    CHECK(refusals != 0);
    CHECK(True(drawn->Image().flags & ImageFlagBits::CpuModified));
    CHECK(drawn->Image().IsRescaled() == scaled);
    CHECK(Drawn::Access::Uploads(cache) == 0);

    no_msaa_scratch = false;
    Drawn::Access::Refresh(cache, drawn->id);
    CHECK(False(drawn->Image().flags & ImageFlagBits::CpuModified));
    CHECK(Drawn::Access::Uploads(cache) == 1);
    // What the image holds now, read back over other bytes.
    drawn->FillGuest(Drawn::OldWord);
    Drawn::Access::MarkDrawn(cache, drawn->id);
    cache.DownloadMemory(GuestTextures::CpuAddr, Drawn::GuestBytes);
    // As above, scaling it back doesn't keep that.
    if (!scaled) {
        CHECK(drawn->GuestHolds(NewWord));
    }
}

TEST_CASE("A render pass that the driver refuses is asked for again",
          "[video_core][vulkan][upload_refused]") {
    const auto h = std::make_unique<Harness>();
    Vulkan::RenderPassKey key{};
    key.color_formats.fill(VideoCore::Surface::PixelFormat::Invalid);
    key.color_formats[0] = VideoCore::Surface::PixelFormat::A8B8G8R8_UNORM;
    key.depth_format = VideoCore::Surface::PixelFormat::Invalid;
    key.samples = VK_SAMPLE_COUNT_1_BIT;
    render_pass_failure = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    CHECK_THROWS_AS(h->render_passes->Get(key), Vulkan::vk::Exception);
    CHECK_THROWS_AS(h->render_passes->Get(key), Vulkan::vk::Exception);
    render_pass_failure = VK_SUCCESS;
    const VkRenderPass made = h->render_passes->Get(key);
    CHECK(made != VK_NULL_HANDLE);
    CHECK(h->render_passes->Get(key) == made);
}

TEST_CASE("A DMA copy into a multisampled image without memory is left to the engine",
          "[video_core][vulkan][msaa_scratch]") {
    using Drawn = DrawnMultisampled;
    const auto drawn = std::make_unique<Drawn>(Drawn::PixelFormat::A8B8G8R8_UNORM, false);
    auto& cache = *drawn->guest.cache;
    DmaToDrawn dma{*drawn};

    drawn->RefuseScratch();
    bool copied = true;
    REQUIRE_NOTHROW(copied = dma.CopyIn(0, Drawn::Size));
    CHECK(refusals != 0);
    CHECK_FALSE(copied);

    // The image still holds what was drawn.
    no_msaa_scratch = false;
    cache.DownloadMemory(GuestTextures::CpuAddr, Drawn::GuestBytes);
    CHECK(drawn->GuestHolds(drawn->word));

    Drawn::Access::MarkDrawn(cache, drawn->id);
    CHECK(dma.CopyIn(0, Drawn::Size));
    cache.DownloadMemory(GuestTextures::CpuAddr, Drawn::GuestBytes);
    CHECK(drawn->GuestHolds(DmaToDrawn::Word));
    drawn->h.scheduler->Finish();
}

TEST_CASE("A DMA copy into part of a multisampled image without memory is skipped",
          "[video_core][vulkan][msaa_scratch]") {
    using Drawn = DrawnMultisampled;
    using VideoCommon::ImageFlagBits;
    const auto drawn = std::make_unique<Drawn>(Drawn::PixelFormat::A8B8G8R8_UNORM, false);
    auto& cache = *drawn->guest.cache;
    DmaToDrawn dma{*drawn};
    const u32 origin = GENERATE(0U, Drawn::Size / 2);
    CAPTURE(origin);

    SECTION("the image holds what was drawn") {
        const ErrorLines lines;
        drawn->RefuseScratch();
        bool copied = false;
        REQUIRE_NOTHROW(copied = dma.CopyIn(origin, Drawn::Size / 2));
        CHECK(refusals != 0);
        // Or the engine would write guest memory over what was drawn around the copy.
        CHECK(copied);
        CHECK(lines.Count("multisampled image") == 1);
        CHECK(drawn->GuestHolds(Drawn::OldWord));
        CHECK(False(drawn->Image().flags & ImageFlagBits::CpuModified));

        no_msaa_scratch = false;
        cache.DownloadMemory(GuestTextures::CpuAddr, Drawn::GuestBytes);
        CHECK(drawn->GuestHolds(drawn->word));
    }
    SECTION("guest memory is newer") {
        drawn->Image().flags |= ImageFlagBits::CpuModified;
        drawn->RefuseScratch();
        bool copied = true;
        REQUIRE_NOTHROW(copied = dma.CopyIn(origin, Drawn::Size / 2));
        CHECK(refusals != 0);
        CHECK_FALSE(copied);
        CHECK(True(drawn->Image().flags & ImageFlagBits::CpuModified));
    }
    drawn->h.scheduler->Finish();
}

TEST_CASE("A DMA copy into a multisampled image without memory for its render pass keeps it",
          "[video_core][vulkan][msaa_partial_upload]") {
    using Drawn = DrawnMultisampled;
    const bool whole = GENERATE(false, true);
    const VkResult failure = GENERATE(VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_OUT_OF_HOST_MEMORY);
    CAPTURE(whole, failure);
    const auto drawn = std::make_unique<Drawn>(Drawn::PixelFormat::A8B8G8R8_UNORM, false);
    DmaToDrawn dma{*drawn};
    const u32 origin = whole ? 0 : Drawn::Size / 2;
    refusals = 0;
    render_pass_failure = failure;
    bool copied = false;
    REQUIRE_NOTHROW(copied = dma.CopyIn(origin, Drawn::Size - origin));
    CHECK(refusals != 0);
    // The engine makes the whole one.
    CHECK(copied == !whole);
    render_pass_failure = VK_SUCCESS;
    drawn->guest.cache->DownloadMemory(GuestTextures::CpuAddr, Drawn::GuestBytes);
    CHECK(drawn->GuestHolds(drawn->word));
    drawn->h.scheduler->Finish();
}

TEST_CASE("A DMA copy into part of a multisampled image writes its own samples there",
          "[video_core][vulkan][msaa_partial_upload]") {
    using Drawn = DrawnMultisampled;
    const auto drawn = std::make_unique<Drawn>(Drawn::PixelFormat::A8B8G8R8_UNORM, false);
    auto& cache = *drawn->guest.cache;
    DmaToDrawn dma{*drawn};
    // Whole pixels, then ones that start inside of a pixel, and less than one.
    const VkRect2D area = GENERATE(VkRect2D{{0, 0}, {128, 128}}, VkRect2D{{128, 128}, {128, 128}},
                                   VkRect2D{{1, 0}, {64, 64}}, VkRect2D{{0, 1}, {64, 64}},
                                   VkRect2D{{0, 0}, {1, 64}}, VkRect2D{{0, 0}, {64, 1}});
    const u32 left = static_cast<u32>(area.offset.x);
    const u32 top = static_cast<u32>(area.offset.y);
    const auto [width, height] = area.extent;
    CAPTURE(left, top, width, height);
    std::vector<u32> source(size_t{width} * height);
    std::ranges::generate(source, [word = 0x80000000U]() mutable { return word++; });
    drawn->guest.device.WriteBlockUnsafe(GuestTextures::CpuAddr + Drawn::GuestBytes, source.data(),
                                         source.size() * sizeof(u32));
    REQUIRE(dma.CopyIn(area));

    cache.DownloadMemory(GuestTextures::CpuAddr, Drawn::GuestBytes);
    std::vector<u8> swizzled(Drawn::GuestBytes);
    drawn->guest.device.ReadBlockUnsafe(GuestTextures::CpuAddr, swizzled.data(), swizzled.size());
    std::vector<u32> texels(Drawn::Size * Drawn::Size);
    static_cast<void>(VideoCommon::UnswizzleImage(
        *drawn->guest.memory, GuestTextures::GpuAddr, drawn->Image().info, swizzled,
        std::span{reinterpret_cast<u8*>(texels.data()), texels.size() * sizeof(u32)}));
    // How many samples of the pixel of (x, y) the copy has. Only whole pixels are drawn, so one
    // with some of them can hold anything.
    const auto samples_in_copy = [&](u32 x, u32 y) {
        const auto in = [](u32 at, u32 begin, u32 size) { return at - begin < size ? 1U : 0U; };
        const u32 columns = in(x & ~1U, left, width) + in(x | 1U, left, width);
        return columns * (in(y & ~1U, top, height) + in(y | 1U, top, height));
    };
    u32 wrong = 0;
    u32 wrong_around = 0;
    for (u32 i = 0; i < texels.size(); ++i) {
        const u32 x = i % Drawn::Size;
        const u32 y = i / Drawn::Size;
        const u32 copied = samples_in_copy(x, y);
        if (copied == 4) {
            wrong += texels[i] != source[(y - top) * width + (x - left)];
        } else if (copied == 0) {
            wrong_around += texels[i] != drawn->word;
        }
    }
    CHECK(wrong == 0);
    CHECK(wrong_around == 0);
    drawn->h.scheduler->Finish();
}

TEST_CASE("A DMA copy out of a multisampled image without memory writes nothing",
          "[video_core][vulkan][msaa_scratch]") {
    using Drawn = DrawnMultisampled;
    const auto drawn = std::make_unique<Drawn>(Drawn::PixelFormat::A8B8G8R8_UNORM, false);
    auto& cache = *drawn->guest.cache;
    DmaToDrawn dma{*drawn};
    drawn->Image().info.dma_downloaded = true;

    drawn->RefuseScratch();
    REQUIRE_NOTHROW(dma.CopyOut());
    CHECK(refusals != 0);
    CHECK_FALSE(cache.HasUncommittedFlushes());
    CHECK(True(drawn->Image().flags & VideoCommon::ImageFlagBits::GpuModified));

    no_msaa_scratch = false;
    CHECK(dma.CopyOut());
    REQUIRE(cache.HasUncommittedFlushes());
    cache.CommitAsyncFlushes();
    drawn->h.scheduler->Finish();
    cache.PopAsyncFlushes();
    std::vector<u32> words(Drawn::GuestBytes / sizeof(u32));
    drawn->guest.device.ReadBlockUnsafe(GuestTextures::CpuAddr + Drawn::GuestBytes, words.data(),
                                        Drawn::GuestBytes);
    CHECK(std::ranges::all_of(words, [&](u32 texel) { return texel == drawn->word; }));
}

TEST_CASE("A DMA copy into part of a scaled image leaves the rest of it as it was drawn",
          "[video_core][vulkan][scaled_partial_upload]") {
    using Drawn = DrawnMultisampled;
    struct Square {
        u32 origin; ///< In both directions
        u32 size;
    };
    const u32 samples = GENERATE(1U, 4U);
    const auto copies =
        GENERATE(std::vector<Square>{{0, 128}}, std::vector<Square>{{128, 128}},
                 std::vector<Square>{{0, 32}, {32, 32}, {80, 16}, {120, 8}, {192, 64}, {4, 8}},
                 std::vector<Square>{{0, Drawn::Size}});
    const bool whole = copies.front().size == Drawn::Size;
    CAPTURE(samples, copies.size(), copies.front().origin, copies.front().size);
    const auto drawn = std::make_unique<Drawn>(Drawn::PixelFormat::A8B8G8R8_UNORM, true, samples);
    DmaToDrawn dma{*drawn};
    // What the copies take: other words for each texel, but not where all of the image is scaled
    // with a filter.
    std::vector<u32> source(Drawn::Size * Drawn::Size, DmaToDrawn::Word);
    if (!whole) {
        std::ranges::generate(source, [word = 0x80000000U]() mutable { return word++; });
    }
    drawn->guest.device.WriteBlockUnsafe(GuestTextures::CpuAddr + Drawn::GuestBytes, source.data(),
                                         Drawn::GuestBytes);
    drawn->ClearOriginal();
    ScaledTexels scaled{*drawn};
    std::vector<u32> expected(size_t{scaled.size} * scaled.size);
    std::ranges::generate(expected, [word = 0x40000000U]() mutable { return word++; });
    scaled.Write(expected);
    REQUIRE((scaled.Read() == expected));

    // The guest's sample that one of the scaled image shows.
    const u32 pixel = samples == 4 ? 2 : 1;
    const auto guest_of = [pixel](u32 at) { return at / pixel / 2 * pixel + at % pixel; };
    std::vector<bool> copied(expected.size());
    for (const Square& copy : copies) {
        REQUIRE(dma.CopyIn(copy.origin, copy.size));
        for (u32 i = 0; i < expected.size(); ++i) {
            const u32 x = guest_of(i % scaled.size) - copy.origin;
            const u32 y = guest_of(i / scaled.size) - copy.origin;
            if (x < copy.size && y < copy.size) {
                expected[i] = source[y * copy.size + x];
                copied[i] = true;
            }
        }
    }
    REQUIRE(drawn->Image().IsRescaled());
    const std::vector<u32> actual = scaled.Read();
    u32 wrong = 0;
    u32 wrong_around = 0;
    u32 older_around = 0;
    for (size_t i = 0; i < actual.size(); ++i) {
        if (copied[i]) {
            wrong += actual[i] != expected[i];
        } else {
            wrong_around += actual[i] != expected[i];
            older_around += actual[i] == 0xFF00FF00;
        }
    }
    INFO(fmt::format("Around the copies, {} samples hold what was there before the draw",
                     older_around));
    CHECK(wrong == 0);
    CHECK(wrong_around == 0);
    drawn->h.scheduler->Finish();
}

TEST_CASE("DMA copies side by side into a scaled image leave no gap between them",
          "[video_core][vulkan][scaled_partial_upload]") {
    using Drawn = DrawnMultisampled;
    const u32 samples = GENERATE(1U, 4U);
    const auto [up_scale, down_shift] =
        GENERATE(std::pair{3U, 2U}, std::pair{5U, 2U}, std::pair{3U, 1U}); // 0.75x, 1.25x and 1.5x
    CAPTURE(samples, up_scale, down_shift);
    const auto drawn = std::make_unique<Drawn>(Drawn::PixelFormat::A8B8G8R8_UNORM, true, samples,
                                               up_scale, down_shift);
    DmaToDrawn dma{*drawn};
    std::vector<u32> source(Drawn::Size * Drawn::Size);
    std::ranges::generate(source, [word = 0x80000000U]() mutable { return word++; });
    drawn->guest.device.WriteBlockUnsafe(GuestTextures::CpuAddr + Drawn::GuestBytes, source.data(),
                                         Drawn::GuestBytes);
    drawn->ClearOriginal();
    ScaledTexels scaled{*drawn};
    std::vector<u32> before(size_t{scaled.size} * scaled.size);
    std::ranges::generate(before, [word = 0x40000000U]() mutable { return word++; });
    scaled.Write(before);

    // In pixels. At 1.5x the first ones, and at 0.75x and 1.25x the second ones, have edges through
    // the centre of a pixel of the scaled image.
    struct Edges {
        std::array<u32, 3> columns;
        std::array<u32, 2> rows;
    };
    const auto [columns, rows] = GENERATE(Edges{{5, 51, 84}, {3, 49}}, Edges{{5, 50, 82}, {3, 46}});
    CAPTURE(columns[1]);
    const u32 pixel = samples == 4 ? 2 : 1;
    for (size_t i = 0; i < 2; ++i) {
        REQUIRE(dma.CopyIn(
            VkRect2D{{static_cast<s32>(columns[i] * pixel), static_cast<s32>(rows[0] * pixel)},
                     {(columns[i + 1] - columns[i]) * pixel, (rows[1] - rows[0]) * pixel}}));
    }
    REQUIRE(drawn->Image().IsRescaled());
    const std::vector<u32> actual = scaled.Read();
    const f32 factor = Settings::values.resolution_info.up_factor;
    // The first pixel of the scaled image with its centre at a guest's pixel or after it.
    const auto scale = [factor](u32 at) {
        return static_cast<u32>(std::ceil(static_cast<f32>(at) * factor - 0.5f));
    };
    // Whether a pixel of the scaled image, on one axis, shows one of the guest's next to its place.
    const auto is_near = [factor](u32 at, u32 guest) {
        return std::abs((static_cast<f32>(at) + 0.5f) / factor - (static_cast<f32>(guest) + 0.5f)) <
               2.0f;
    };
    // Whether a pixel of the scaled image has its centre at the end of the copies, on one axis. It
    // may show the last one of the guest's or the next.
    const auto is_at_end = [up_scale, down_shift](u32 at, u32 end) {
        return (2 * at + 1) << down_shift == 2 * end * up_scale;
    };
    u32 wrong = 0;
    u32 wrong_around = 0;
    u32 at_end = 0;
    for (u32 i = 0; i < actual.size(); ++i) {
        const u32 x = i % scaled.size;
        const u32 y = i / scaled.size;
        const u32 column = x / pixel;
        const u32 row = y / pixel;
        const bool last_column = is_at_end(column, columns[2]);
        const bool last_row = is_at_end(row, rows[1]);
        if (column < scale(columns[0]) || (column >= scale(columns[2]) && !last_column) ||
            row < scale(rows[0]) || (row >= scale(rows[1]) && !last_row)) {
            wrong_around += actual[i] != before[i];
            continue;
        }
        if (last_column || last_row) {
            ++at_end;
            if (actual[i] == before[i]) {
                continue;
            }
        }
        const size_t copy = column < scale(columns[1]) ? 0 : 1;
        const u32 width = (columns[copy + 1] - columns[copy]) * pixel;
        const u32 word = actual[i] - source[0];
        const u32 guest_x = columns[copy] * pixel + word % width;
        const u32 guest_y = rows[0] * pixel + word / width;
        wrong += word >= width * (rows[1] - rows[0]) * pixel || guest_x % pixel != x % pixel ||
                 guest_y % pixel != y % pixel || !is_near(column, guest_x / pixel) ||
                 !is_near(row, guest_y / pixel) ||
                 (last_column && guest_x / pixel != columns[2] - 1) ||
                 (last_row && guest_y / pixel != rows[1] - 1);
    }
    // They have them only at the scales given above.
    CHECK((at_end != 0) == ((down_shift == 1) == (rows[1] == 49)));
    CHECK(wrong == 0);
    CHECK(wrong_around == 0);
    drawn->h.scheduler->Finish();
}

TEST_CASE("A DMA copy of part of a pixel leaves a scaled image as it was drawn",
          "[video_core][vulkan][scaled_partial_upload]") {
    using Drawn = DrawnMultisampled;
    // At 1.5x, the second pixel starts at the centre of a scaled one.
    const auto drawn = std::make_unique<Drawn>(Drawn::PixelFormat::A8B8G8R8_UNORM, true, 4, 3, 1);
    DmaToDrawn dma{*drawn};
    drawn->ClearOriginal();
    ScaledTexels scaled{*drawn};
    std::vector<u32> before(size_t{scaled.size} * scaled.size);
    std::ranges::generate(before, [word = 0x40000000U]() mutable { return word++; });
    scaled.Write(before);
    // In samples: one column and one row, at the start of a pixel.
    for (const VkRect2D& rect :
         {VkRect2D{{2, 0}, {1, Drawn::Size}}, VkRect2D{{0, 2}, {Drawn::Size, 1}}}) {
        CAPTURE(rect.offset.x, rect.offset.y);
        REQUIRE(dma.CopyIn(rect));
        REQUIRE(drawn->Image().IsRescaled());
        const std::vector<u32> actual = scaled.Read();
        u32 changed = 0;
        for (size_t i = 0; i < actual.size(); ++i) {
            changed += actual[i] != before[i];
        }
        CHECK(changed == 0);
        scaled.Write(before);
    }
    drawn->h.scheduler->Finish();
}

TEST_CASE("A copy into a scaled image gives what scaling all of the image would",
          "[video_core][vulkan][scaled_partial_upload]") {
    struct Scale {
        u32 up_scale;
        u32 down_shift;
    };
    const auto [up_scale, down_shift] =
        GENERATE(Scale{1, 2}, Scale{1, 1}, Scale{3, 2}, Scale{5, 2}, Scale{3, 1}, Scale{2, 0});
    // Not all sizes are scaled to a whole number of texels.
    const auto [width, height] = GENERATE(std::pair{16U, 12U}, std::pair{13U, 11U});
    CAPTURE(up_scale, down_shift, width, height);
    const ScaledImages scale{true, up_scale, down_shift};
    const auto h = std::make_unique<Harness>();
    VideoCommon::ImageInfo info;
    info.format = VideoCore::Surface::PixelFormat::R32_UINT; // Scaled without a filter
    info.type = VideoCommon::ImageType::e2D;
    info.size = {width, height, 1};
    Vulkan::Image image(*h->runtime, info, 0x10000000, 0);
    REQUIRE_FALSE(image.OutOfMemory());

    u32 next_word = 0x1000;
    std::vector<u32> guest(size_t{width} * height); ///< What was uploaded, not what the image has
    const auto upload = [&](std::span<const VkRect2D> rects, bool keeps_scaled) {
        std::vector<u32> words;
        std::vector<VideoCommon::BufferImageCopy> copies;
        for (const VkRect2D& rect : rects) {
            const u32 texels = rect.extent.width * rect.extent.height;
            copies.push_back({
                .buffer_offset = words.size() * sizeof(u32),
                .buffer_size = texels * sizeof(u32),
                .buffer_row_length = rect.extent.width,
                .buffer_image_height = rect.extent.height,
                .image_subresource = {0, 0, 1},
                .image_offset = {rect.offset.x, rect.offset.y, 0},
                .image_extent = {rect.extent.width, rect.extent.height, 1},
            });
            for (u32 i = 0; i < texels; ++i) {
                const u32 x = rect.offset.x + i % rect.extent.width;
                const u32 y = rect.offset.y + i / rect.extent.width;
                guest[size_t{y} * width + x] = next_word;
                words.push_back(next_word++);
            }
        }
        const auto map =
            h->staging->Request(words.size() * sizeof(u32), Vulkan::MemoryUsage::Upload);
        std::memcpy(map.mapped_span.data(), words.data(), words.size() * sizeof(u32));
        image.UploadMemory(map.buffer, map.offset, copies, keeps_scaled);
    };
    const u32 scaled_width = Settings::values.resolution_info.ScaleUp(width);
    const u32 scaled_height = Settings::values.resolution_info.ScaleUp(height);
    const auto read_scaled = [&] {
        REQUIRE(image.IsRescaled());
        const size_t bytes = size_t{scaled_width} * scaled_height * sizeof(u32);
        const auto map = h->staging->Request(bytes, Vulkan::MemoryUsage::Download);
        h->scheduler->RequestOutsideRenderPassOperationContext();
        h->scheduler->Record([from = image.Handle(), buffer = map.buffer, offset = map.offset,
                              scaled_width, scaled_height](Vulkan::vk::CommandBuffer cmdbuf) {
            WaitForPasses(cmdbuf);
            cmdbuf.CopyImageToBuffer(from, VK_IMAGE_LAYOUT_GENERAL, buffer,
                                     VkBufferImageCopy{
                                         .bufferOffset = offset,
                                         .bufferRowLength = 0,
                                         .bufferImageHeight = 0,
                                         .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                         .imageOffset = {0, 0, 0},
                                         .imageExtent = {scaled_width, scaled_height, 1},
                                     });
            static constexpr VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                                   barrier);
        });
        h->scheduler->Finish();
        std::vector<u32> words(size_t{scaled_width} * scaled_height);
        std::memcpy(words.data(), map.mapped_span.data(), bytes);
        return words;
    };

    std::vector<std::vector<VkRect2D>> uploads;
    for (u32 i = 0; i < width * height; ++i) {
        uploads.push_back({{{static_cast<s32>(i % width), static_cast<s32>(i / width)}, {1, 1}}});
    }
    std::mt19937 random{1224};
    const auto below = [&random](u32 end) { return static_cast<u32>(random() % end); };
    for (u32 i = 0; i < 200; ++i) {
        std::vector<VkRect2D>& rects = uploads.emplace_back();
        for (u32 rect = 0; rect <= i % 3; ++rect) {
            const u32 x = below(width);
            const u32 y = below(height);
            rects.push_back({{static_cast<s32>(x), static_cast<s32>(y)},
                             {1 + below(width - x), 1 + below(height - y)}});
        }
    }
    const VkRect2D whole{{0, 0}, {width, height}};
    uploads.push_back({whole});
    upload(std::span{&whole, 1}, false);
    REQUIRE(image.ScaleUp());
    // Where the centre of a scaled texel is on the edge of two of the guest's, a driver may show
    // either.
    const auto on_edge = [](u32 at, u32 size, u32 scaled_size) {
        return (2 * at + 1) * size % (2 * scaled_size) == 0;
    };
    // The first and the last of the guest's texels that touch the centre of a scaled one.
    const auto touching = [&on_edge](u32 at, u32 size, u32 scaled_size) {
        const s32 last = static_cast<s32>((2 * at + 1) * size / (2 * scaled_size));
        return std::pair{on_edge(at, size, scaled_size) ? last - 1 : last, last};
    };
    // The edges of a copy are taken to whole texels, so its scale isn't exactly the image's, and a
    // scaled texel can show the one next to the right one. Not at 0.5x and 2x.
    const s32 allowed = down_shift == 0 || (up_scale == 1 && down_shift == 1) ? 0 : 1;
    u32 wrong_single = 0; ///< In copies of a texel
    u32 wrong_place = 0;  ///< Written and shouldn't, or the other way round
    u32 wrong_texel = 0;
    u32 wrong_word = 0;    ///< With a word that none of the guest's texels at its centre has
    u32 wrong_aligned = 0; ///< In copies whose edges are at whole texels of the scaled image
    const auto is_aligned = [](u32 start, u32 length, u32 size, u32 scaled_size) {
        return start * scaled_size % size == 0 && (start + length) * scaled_size % size == 0;
    };
    // Whether a scaled texel has its centre in one of the guest's, or on its edge.
    const auto shows = [](u32 at, u32 texel, u32 size, u32 scaled_size) {
        const u32 centre = (2 * at + 1) * size;
        return centre >= texel * 2 * scaled_size && centre <= (texel + 1) * 2 * scaled_size;
    };
    for (size_t copy = 0; copy < uploads.size(); ++copy) {
        // Nothing is left of the copy before.
        upload(std::span{&whole, 1}, false);
        const u32 first_word = next_word;
        upload(uploads[copy], true);
        const std::vector<u32> actual = read_scaled();
        REQUIRE(image.ScaleDown(true));
        REQUIRE(image.ScaleUp());
        const std::vector<u32> expected = read_scaled();
        // The guest's texel that a word was written to, and the rectangle it was in.
        const auto place = [&](u32 word) {
            u32 at = word - first_word;
            for (const VkRect2D& rect : uploads[copy]) {
                const u32 texels = rect.extent.width * rect.extent.height;
                if (at < texels) {
                    return std::tuple{rect.offset.x + static_cast<s32>(at % rect.extent.width),
                                      rect.offset.y + static_cast<s32>(at / rect.extent.width),
                                      rect};
                }
                at -= texels;
            }
            return std::tuple{-100, -100, VkRect2D{}};
        };
        for (size_t i = 0; i < actual.size(); ++i) {
            // Alone: a rectangle over another one shows its words too, at a scale of its own.
            if (actual[i] >= first_word && uploads[copy].size() == 1) {
                const auto [x, y, rect] = place(actual[i]);
                const u32 at_x = static_cast<u32>(i) % scaled_width;
                const u32 at_y = static_cast<u32>(i) / scaled_width;
                wrong_aligned +=
                    (is_aligned(rect.offset.x, rect.extent.width, width, scaled_width) &&
                     !shows(at_x, x, width, scaled_width)) ||
                    (is_aligned(rect.offset.y, rect.extent.height, height, scaled_height) &&
                     !shows(at_y, y, height, scaled_height));
            }
            const u32 column = static_cast<u32>(i) % scaled_width;
            const u32 row = static_cast<u32>(i) / scaled_width;
            // By what was uploaded: the image scaled again only shows this one's words. One texel
            // further is allowed in the words of a copy whose edges aren't at whole texels of
            // the scaled image in that direction.
            s32 more_x = 0;
            s32 more_y = 0;
            if (actual[i] >= first_word) {
                const VkRect2D rect = std::get<2>(place(actual[i]));
                more_x =
                    is_aligned(rect.offset.x, rect.extent.width, width, scaled_width) ? 0 : allowed;
                more_y = is_aligned(rect.offset.y, rect.extent.height, height, scaled_height)
                             ? 0
                             : allowed;
            }
            const auto [left, right] = touching(column, width, scaled_width);
            const auto [top, bottom] = touching(row, height, scaled_height);
            bool found = false;
            for (s32 y = (std::max)(top - more_y, 0);
                 y <= (std::min)(bottom + more_y, static_cast<s32>(height) - 1); ++y) {
                for (s32 x = (std::max)(left - more_x, 0);
                     x <= (std::min)(right + more_x, static_cast<s32>(width) - 1); ++x) {
                    found |= guest[size_t(y) * width + x] == actual[i];
                }
            }
            wrong_word += !found;
            if (on_edge(column, width, scaled_width) || on_edge(row, height, scaled_height)) {
                continue;
            }
            if (actual[i] == expected[i]) {
                continue;
            }
            wrong_single += copy < width * height;
            if (actual[i] < first_word || expected[i] < first_word) {
                ++wrong_place;
                continue;
            }
            const auto [x, y, rect] = place(actual[i]);
            const auto [wanted_x, wanted_y, wanted_rect] = place(expected[i]);
            wrong_texel += std::abs(x - wanted_x) > allowed || std::abs(y - wanted_y) > allowed;
        }
    }
    INFO(fmt::format(
        "Wrong texels: {} in copies of a texel, {} that only one of the two wrote, {} "
        "with a texel too far from the right one, {} in aligned copies, {} with another word",
        wrong_single, wrong_place, wrong_texel, wrong_aligned, wrong_word));
    CHECK(wrong_single == 0);
    CHECK(wrong_place == 0);
    CHECK(wrong_texel == 0);
    CHECK(wrong_aligned == 0);
    CHECK(wrong_word == 0);
}

TEST_CASE("A DMA copy into a scaled image without memory leaves it as it was drawn",
          "[video_core][vulkan][scaled_partial_upload]") {
    using Drawn = DrawnMultisampled;
    const bool whole = GENERATE(false, true);
    // Refused before the image is touched, or with the one of the guest's size in use.
    const bool scratch = GENERATE(true, false);
    const VkResult failure =
        scratch ? VK_SUCCESS : GENERATE(VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_OUT_OF_HOST_MEMORY);
    CAPTURE(whole, scratch, failure);
    const auto drawn = std::make_unique<Drawn>(Drawn::PixelFormat::A8B8G8R8_UNORM, true);
    DmaToDrawn dma{*drawn};
    drawn->ClearOriginal();
    ScaledTexels scaled{*drawn};
    std::vector<u32> words(size_t{scaled.size} * scaled.size);
    std::ranges::generate(words, [word = 0x40000000U]() mutable { return word++; });
    scaled.Write(words);

    const u32 origin = whole ? 0 : Drawn::Size / 2;
    refusals = 0;
    no_msaa_scratch = scratch;
    framebuffer_failure = failure;
    bool copied = false;
    REQUIRE_NOTHROW(copied = dma.CopyIn(origin, Drawn::Size - origin));
    CHECK(refusals != 0);
    // The engine makes the whole one.
    CHECK(copied == !whole);
    no_msaa_scratch = false;
    framebuffer_failure = VK_SUCCESS;
    REQUIRE(drawn->Image().IsRescaled());
    CHECK((scaled.Read() == words));

    if (whole) {
        REQUIRE(dma.CopyIn(0, Drawn::Size));
        REQUIRE(drawn->Image().IsRescaled());
        CHECK(std::ranges::all_of(scaled.Read(),
                                  [](u32 texel) { return texel == DmaToDrawn::Word; }));
    }
    drawn->h.scheduler->Finish();
}

TEST_CASE("Every layer of a scaled target keeps its contents",
          "[video_core][vulkan][scale_layers]") {
    using Access = VideoCommon::UploadMemoryTestAccess;
    const u32 samples = GENERATE(4U, 1U);
    static constexpr u32 Size = 512;
    static constexpr u32 Layers = 2;
    static constexpr u32 LayerWords = Size * Size;
    static constexpr u32 LayerBytes = LayerWords * 4;
    static constexpr u32 Uploaded[Layers]{0xFF0000FF, 0xFF00FF00};
    static constexpr u32 Drawn[Layers]{0xFFFF0000, 0xFFFFFFFF};
    static constexpr f32 DrawnDepth[Layers]{0.625f, 0.875f};
    CAPTURE(samples);
    const ScaledImages scale{true};
    const auto h = std::make_unique<Harness>();
    // A color target with two layers, and a depth target with as many after it.
    std::vector<u32> words(size_t{LayerWords} * Layers * 2);
    // And room after them to copy from.
    std::vector<u32> memory;
    for (u32 layer = 0; layer < Layers; ++layer) {
        std::fill_n(words.begin() + layer * LayerWords, LayerWords, Uploaded[layer]);
        std::fill_n(words.begin() + (Layers + layer) * LayerWords, LayerWords,
                    std::bit_cast<u32>(0.25f * static_cast<f32>(layer + 1)));
    }
    memory = words;
    memory.resize(words.size() + LayerWords);
    const auto guest = std::make_unique<GuestTextures>(
        *h, std::span{reinterpret_cast<const u8*>(memory.data()), memory.size() * sizeof(u32)});
    auto& regs = Access::Regs(*guest->cache);
    const u32 pixel = samples == 4 ? 2 : 1;
    regs.anti_alias_samples_mode =
        samples == 4 ? Tegra::Texture::MsaaMode::Msaa2x2 : Tegra::Texture::MsaaMode::Msaa1x1;
    regs.rt_control.count.Assign(1);
    regs.rt[0].address_low = static_cast<u32>(GuestTextures::GpuAddr);
    regs.rt[0].width = Size;
    regs.rt[0].height = Size;
    regs.rt[0].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
    regs.rt[0].tile_mode.block_height.Assign(2);
    regs.rt[0].depth.Assign(Layers);
    regs.rt[0].array_pitch = LayerBytes / 4;
    regs.zeta_enable = 1;
    regs.zeta.address_low = static_cast<u32>(GuestTextures::GpuAddr) + LayerBytes * Layers;
    regs.zeta.format = Tegra::DepthFormat::Z32_FLOAT;
    regs.zeta.tile_mode.block_height.Assign(2);
    regs.zeta.array_pitch = LayerBytes / 4;
    regs.zeta_size.width = Size;
    regs.zeta_size.height = Size;
    regs.zeta_size.depth.Assign(Layers);
    regs.surface_clip.width.Assign(Size / pixel);
    regs.surface_clip.height.Assign(Size / pixel);
    Access::Draw(*guest->cache);
    const auto bound = Access::BoundImages(*guest->cache);
    REQUIRE(bound.size() == 2);
    for (const Vulkan::Image* const image : bound) {
        REQUIRE(image->info.num_samples == samples);
        REQUIRE(image->info.resources.layers == static_cast<s32>(Layers));
        // The cache scaled them, as for any draw.
        REQUIRE(image->IsRescaled());
    }
    h->scheduler->Finish();

    Vulkan::Image& color = *bound[0];
    const u32 scaled_size = Size * 2 / pixel;
    const u32 count = scaled_size * scaled_size;
    const auto read_layers = [&] { return ReadLayers(*h, color, scaled_size, Layers); };
    const auto check = [](const char* what, std::span<const u32> texels, u32 layer, u32 wanted) {
        const auto wrong = std::ssize(texels) - std::ranges::count(texels, wanted);
        INFO(fmt::format("{}, layer {}: {} of {} wrong, the first is {:#010x}, not {:#010x}", what,
                         layer, wrong, texels.size(), texels.front(), wanted));
        CHECK(wrong == 0);
    };
    const auto check_color = [&](const char* what, const u32(&wanted)[Layers]) {
        const std::vector<u32> texels = read_layers();
        for (u32 layer = 0; layer < Layers; ++layer) {
            check(what, std::span{texels}.subspan(size_t{layer} * count, count), layer,
                  wanted[layer]);
        }
    };
    check_color("Scaled up", Uploaded);

    // Each layer of the scaled images is drawn with something else.
    h->scheduler->RequestOutsideRenderPassOperationContext();
    h->scheduler->Record([handle = color.Handle(),
                          depth = bound[1]->Handle()](Vulkan::vk::CommandBuffer cmdbuf) {
        const VkMemoryBarrier all{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        for (u32 layer = 0; layer < Layers; ++layer) {
            const auto channel = [layer](u32 shift) {
                return static_cast<f32>((Drawn[layer] >> shift) & 0xFF) / 255.0f;
            };
            cmdbuf.ClearColorImage(
                handle, VK_IMAGE_LAYOUT_GENERAL,
                VkClearColorValue{.float32 = {channel(0), channel(8), channel(16), channel(24)}},
                VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1});
            cmdbuf.ClearDepthStencilImage(
                depth, VK_IMAGE_LAYOUT_GENERAL, {.depth = DrawnDepth[layer], .stencil = 0},
                VkImageSubresourceRange{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1});
        }
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, all);
    });
    Access::MarkTargetsDrawn(*guest->cache);
    check_color("Drawn", Drawn);

    SECTION("read by the guest") {
        std::ranges::fill(words, 0xEEEEEEEE);
        guest->device.WriteBlockUnsafe(GuestTextures::CpuAddr, words.data(), words.size() * 4);
        guest->cache->DownloadMemory(GuestTextures::CpuAddr, words.size() * 4);
        guest->device.ReadBlockUnsafe(GuestTextures::CpuAddr, words.data(), words.size() * 4);
        for (u32 layer = 0; layer < Layers; ++layer) {
            check("Color read back", std::span{words}.subspan(layer * LayerWords, LayerWords),
                  layer, Drawn[layer]);
            check("Depth read back",
                  std::span{words}.subspan((Layers + layer) * LayerWords, LayerWords), layer,
                  std::bit_cast<u32>(DrawnDepth[layer]));
        }
    }
    SECTION("copied into") {
        // A DMA copy of the first bytes of the depth target into the corner of a layer.
        static constexpr u32 Copied = 128;
        const u32 into = GENERATE(0U, 1U);
        CAPTURE(into);
        DmaEngine dma{*h, *guest};
        Tegra::DMA::ImageOperand image{.bytes_per_pixel = 4,
                                       .params = {.block_size = {},
                                                  .width = Size,
                                                  .height = Size,
                                                  .depth = 1,
                                                  .layer = 0,
                                                  .origin = {}},
                                       .address = GuestTextures::GpuAddr + into * LayerBytes};
        image.params.block_size.height.Assign(2);
        static constexpr u32 Word = 0xFF00FFFF;
        const std::vector<u32> source(Copied * Copied, Word);
        const u64 after = u64{LayerBytes} * Layers * 2;
        guest->device.WriteBlockUnsafe(GuestTextures::CpuAddr + after, source.data(),
                                       source.size() * 4);
        REQUIRE(dma.dma.BufferToImage({.length_x = Copied, .length_y = Copied},
                                      {.pitch = Copied * 4,
                                       .width = Copied,
                                       .height = Copied,
                                       .address = GuestTextures::GpuAddr + after},
                                      image));
        REQUIRE(color.IsRescaled());
        const std::vector<u32> texels = read_layers();
        const u32 square = Copied * 2 / pixel;
        for (u32 layer = 0; layer < Layers; ++layer) {
            u32 wrong = 0;
            u32 wrong_around = 0;
            for (u32 i = 0; i < count; ++i) {
                const bool inside =
                    layer == into && i % scaled_size < square && i / scaled_size < square;
                const bool differs =
                    texels[size_t{layer} * count + i] != (inside ? Word : Drawn[layer]);
                wrong += inside && differs;
                wrong_around += !inside && differs;
            }
            CAPTURE(layer);
            CHECK(wrong == 0);
            CHECK(wrong_around == 0);
        }
    }
    h->scheduler->Finish();
}

TEST_CASE("A guest read of a scaled image without memory to scale it down is tried again",
          "[video_core][vulkan][scale_layers]") {
    using VideoCommon::ImageFlagBits;
    using PixelFormat = DrawnLayers::PixelFormat;
    const auto format = GENERATE(PixelFormat::A8B8G8R8_UNORM, PixelFormat::D32_FLOAT);
    CAPTURE(format);
    const auto& words =
        format == PixelFormat::D32_FLOAT ? DrawnLayers::Depths : DrawnLayers::Colors;
    const auto drawn = std::make_unique<DrawnLayers>();
    auto& cache = *drawn->guest.cache;
    const auto id = drawn->Add(format);
    drawn->ScaleUpWithoutViews(id);
    drawn->Draw(id, words);
    const auto& image = drawn->Image(id);

    refusals = 0;
    refused_framebuffer = 1;
    REQUIRE_NOTHROW(cache.DownloadMemory(GuestTextures::CpuAddr, DrawnLayers::GuestBytes));
    CHECK(refusals == 1);
    CHECK(image.IsRescaled());
    CHECK(True(image.flags & ImageFlagBits::GpuModified));
    CHECK(drawn->GuestWrong({DrawnLayers::OldWord, DrawnLayers::OldWord}) == 0);

    cache.DownloadMemory(GuestTextures::CpuAddr, DrawnLayers::GuestBytes);
    CHECK(image.IsRescaled());
    CHECK(False(image.flags & ImageFlagBits::GpuModified));
    CHECK(drawn->GuestWrong(words) == 0);
    drawn->h.scheduler->Finish();
}

TEST_CASE("A newer alias isn't copied into an image without memory to scale it down",
          "[video_core][vulkan][scale_layers]") {
    using Drawn = DrawnLayers;
    const auto drawn = std::make_unique<Drawn>();
    auto& cache = *drawn->guest.cache;
    // The scaled image refused to scale before, so it goes back to the guest's size for the alias.
    const auto scaled = drawn->Add(Drawn::PixelFormat::A8B8G8R8_UNORM);
    const auto alias = drawn->Add(Drawn::PixelFormat::A8B8G8R8_UNORM);
    REQUIRE(AddImageAlias(drawn->Image(scaled), drawn->Image(alias), scaled, alias));
    drawn->ScaleUpWithoutViews(scaled);
    drawn->Draw(scaled, Drawn::Colors);
    drawn->Draw(alias, Drawn::OtherColors);

    refusals = 0;
    refused_framebuffer = 1;
    CHECK_THROWS_AS(cache.PrepareImage(scaled, false, false), std::bad_alloc);
    CHECK(refusals == 1);
    CHECK(drawn->Image(scaled).IsRescaled());
    CHECK(drawn->Wrong(scaled, Drawn::Colors) == 0);
    CHECK(drawn->Wrong(alias, Drawn::OtherColors) == 0);
    drawn->h.scheduler->Finish();
}

TEST_CASE("A DMA copy into a layer without memory to scale it up is reported",
          "[video_core][vulkan][scaled_partial_upload]") {
    using Drawn = DrawnLayers;
    static constexpr u32 Word = 0xFF00FFFF;
    const auto drawn = std::make_unique<Drawn>();
    const auto id = drawn->Add(Drawn::PixelFormat::A8B8G8R8_UNORM);
    drawn->ScaleUpWithoutViews(id);
    drawn->Draw(id, Drawn::Colors);
    const std::vector<u32> source(Drawn::LayerWords, Word);
    drawn->guest.device.WriteBlockUnsafe(GuestTextures::CpuAddr + Drawn::GuestBytes, source.data(),
                                         source.size() * sizeof(u32));
    DmaEngine dma{drawn->h, drawn->guest};
    const auto copy_in = [&] {
        Tegra::DMA::ImageOperand image{.bytes_per_pixel = 4,
                                       .params = {.block_size = {},
                                                  .width = Drawn::Size,
                                                  .height = Drawn::Size,
                                                  .depth = 1,
                                                  .layer = 0,
                                                  .origin = {}},
                                       .address = GuestTextures::GpuAddr + Drawn::LayerWords * 4};
        image.params.block_size.height.Assign(4);
        return dma.dma.BufferToImage({.length_x = Drawn::Size, .length_y = Drawn::Size},
                                     {.pitch = Drawn::Size * 4,
                                      .width = Drawn::Size,
                                      .height = Drawn::Size,
                                      .address = GuestTextures::GpuAddr + Drawn::GuestBytes},
                                     image);
    };
    // The first framebuffer copies the samples into the image of the guest's size.
    const ErrorLines lines;
    refusals = 0;
    refused_framebuffer = 2;
    bool copied = false;
    REQUIRE_NOTHROW(copied = copy_in());
    CHECK(copied);
    CHECK(refusals == 1);
    CHECK(lines.Count("copy into") == 1);
    CHECK(drawn->Image(id).IsRescaled());
    CHECK(drawn->Wrong(id, Drawn::Colors) == 0);

    CHECK(copy_in());
    CHECK(drawn->Image(id).IsRescaled());
    CHECK(drawn->Wrong(id, {Drawn::Colors[0], Word}) == 0);
    drawn->h.scheduler->Finish();
}

TEST_CASE("A DMA copy into a scaled image passes on that the device is lost",
          "[video_core][vulkan][scaled_partial_upload]") {
    using Drawn = DrawnMultisampled;
    const bool whole = GENERATE(false, true);
    CAPTURE(whole);
    const auto drawn = std::make_unique<Drawn>(Drawn::PixelFormat::A8B8G8R8_UNORM, true);
    DmaToDrawn dma{*drawn};
    drawn->ClearOriginal();
    ScaledTexels scaled{*drawn};
    std::vector<u32> words(size_t{scaled.size} * scaled.size);
    std::ranges::generate(words, [word = 0x40000000U]() mutable { return word++; });
    scaled.Write(words);

    const u32 origin = whole ? 0 : Drawn::Size / 2;
    framebuffer_failure = VK_ERROR_DEVICE_LOST;
    CHECK_THROWS_AS(dma.CopyIn(origin, Drawn::Size - origin), Vulkan::vk::Exception);
    framebuffer_failure = VK_SUCCESS;
    REQUIRE(drawn->Image().IsRescaled());
    CHECK((scaled.Read() == words));
    drawn->h.scheduler->Finish();
}

// A compute shader that stores into an R16 image by bytes writes to an R32 copy of it, and the copy
// is copied back over the image.
TEST_CASE("An R16 image without memory for its R32 copy keeps its contents",
          "[video_core][vulkan][upload_staging_memory]") {
    using Access = VideoCommon::UploadMemoryTestAccess;
    using VideoCore::Surface::PixelFormat;
    constexpr u32 Size = 512;
    constexpr size_t GuestBytes = size_t{Size} * Size * 2;
    constexpr u16 Half = 0x3800;
    const auto h = std::make_unique<Harness>();
    const auto guest = std::make_unique<GuestTextures>(*h, std::vector<u8>(GuestBytes));
    auto& cache = *guest->cache;
    VideoCommon::ImageInfo info;
    info.format = PixelFormat::R16_FLOAT;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {Size, Size, 1};
    info.block = {0, 4, 0};
    info.layer_stride = VideoCommon::CalculateLayerStride(info);
    info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
    REQUIRE(VideoCommon::CalculateGuestSizeInBytes(info) == GuestBytes);
    const auto id = Access::Insert(cache, info, GuestTextures::GpuAddr, GuestTextures::CpuAddr);
    Access::RegisterAllocation(cache, id);
    auto& image = Access::Get(cache, id);
    h->runtime->TransitionImageLayout(image);
    h->scheduler->RequestOutsideRenderPassOperationContext();
    h->scheduler->Record([handle = image.Handle()](Vulkan::vk::CommandBuffer cmdbuf) {
        cmdbuf.ClearColorImage(handle, VK_IMAGE_LAYOUT_GENERAL,
                               VkClearColorValue{.float32 = {0.5f, 0.0f, 0.0f, 0.0f}},
                               VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1});
    });
    Access::MarkDrawn(cache, id);
    h->scheduler->Finish();
    const Vulkan::ImageView view(
        *h->runtime,
        VideoCommon::ImageViewInfo(VideoCommon::ImageViewType::e2D, PixelFormat::R16_FLOAT,
                                   {{0, 0}, {1, 1}}),
        id, image, Access::Images(cache));

    const bool refused = GENERATE(true, false);
    CAPTURE(refused);
    // Device buffers have memory blocks of their own. With one there, the buffer the copies go
    // through needs no new memory, but the R32 image does once the images' blocks are full.
    const auto buffer = h->allocator->CreateBuffer(
        {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
         .size = 0x100,
         .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
         .sharingMode = VK_SHARING_MODE_EXCLUSIVE},
        Vulkan::MemoryUsage::DeviceLocal);
    std::vector<Vulkan::vk::Image> images;
    if (refused) {
        refusals = 0;
        no_memory = true;
        while (auto filler = h->allocator->TryCreateImage(
                   {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                    .imageType = VK_IMAGE_TYPE_2D,
                    .format = VK_FORMAT_R32_UINT,
                    .extent = {Size / 2, Size, 1},
                    .mipLevels = 1,
                    .arrayLayers = 1,
                    .samples = VK_SAMPLE_COUNT_1_BIT,
                    .tiling = VK_IMAGE_TILING_OPTIMAL,
                    .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                             VK_IMAGE_USAGE_TRANSFER_DST_BIT})) {
            images.push_back(std::move(filler));
        }
        REQUIRE(refusals != 0);
    }
    std::optional<Vulkan::ByteAddressedShadow> shadow;
    REQUIRE_NOTHROW(shadow = h->runtime->CreateByteAddressedShadow(view));
    no_memory = false;
    CHECK(shadow.has_value() == !refused);
    if (shadow) {
        h->scheduler->RequestOutsideRenderPassOperationContext();
        h->scheduler->Record([copy = *shadow](Vulkan::vk::CommandBuffer cmdbuf) {
            Vulkan::TextureCacheRuntime::CopyByteAddressedShadow(cmdbuf, copy, false);
            Vulkan::TextureCacheRuntime::CopyByteAddressedShadow(cmdbuf, copy, true);
        });
        h->runtime->RetireByteAddressedShadow(*shadow);
        h->scheduler->Finish();
    }
    cache.DownloadMemory(GuestTextures::CpuAddr, GuestBytes);
    std::vector<u16> texels(GuestBytes / sizeof(u16));
    guest->device.ReadBlockUnsafe(GuestTextures::CpuAddr, texels.data(), GuestBytes);
    CAPTURE(texels[0]);
    CHECK(std::ranges::all_of(texels, [](u16 texel) { return texel == Half; }));
}

TEST_CASE("ETC2 and EAC images hold decoded texels on a device that can't sample them",
          "[video_core][vulkan][upload_staging_memory]") {
    using VideoCore::Surface::PixelFormat;
    struct Case {
        PixelFormat guest;
        PixelFormat host;
    };
    const auto [guest_format, host_format] = GENERATE(
        Case{PixelFormat::ETC2_RGB_UNORM, PixelFormat::A8B8G8R8_UNORM},
        Case{PixelFormat::ETC2_RGB_PTA_UNORM, PixelFormat::A8B8G8R8_UNORM},
        Case{PixelFormat::ETC2_RGBA_UNORM, PixelFormat::A8B8G8R8_UNORM},
        Case{PixelFormat::ETC2_RGB_SRGB, PixelFormat::A8B8G8R8_SRGB},
        Case{PixelFormat::ETC2_RGB_PTA_SRGB, PixelFormat::A8B8G8R8_SRGB},
        Case{PixelFormat::ETC2_RGBA_SRGB, PixelFormat::A8B8G8R8_SRGB},
        Case{PixelFormat::EAC_R11_UNORM, PixelFormat::R16_UNORM},
        Case{PixelFormat::EAC_R11_SNORM, PixelFormat::R16_SNORM},
        Case{PixelFormat::EAC_R11G11_UNORM, PixelFormat::R16G16_UNORM},
        Case{PixelFormat::EAC_R11G11_SNORM, PixelFormat::R16G16_SNORM});
    CAPTURE(guest_format);
    const auto h = std::make_unique<Harness>(false);
    REQUIRE_FALSE(h->device->IsOptimalEtc2Supported());

    VideoCommon::ImageInfo info;
    info.format = guest_format;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {150, 93, 1};
    info.block = {0, 2, 0};
    info.resources = {3, 2};
    info.layer_stride = VideoCommon::CalculateLayerStride(info);
    info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
    std::vector<u8> guest(VideoCommon::CalculateGuestSizeInBytes(info));
    std::mt19937 rng{2};
    std::ranges::generate(guest, [&] { return static_cast<u8>(rng()); });
    const auto textures = std::make_unique<GuestTextures>(*h, guest);

    std::vector<u8> blocks(VideoCommon::CalculateUnswizzledSizeBytes(info));
    auto copies = VideoCommon::UnswizzleImage(*textures->memory, GuestTextures::GpuAddr, info,
                                              guest, blocks);
    std::vector<u8> expected(VideoCommon::CalculateConvertedSizeBytes(info));
    VideoCommon::ConvertImage(blocks, info, expected, copies);

    using Access = VideoCommon::UploadMemoryTestAccess;
    auto& cache = *textures->cache;
    const auto id = Access::Insert(cache, info, GuestTextures::GpuAddr, GuestTextures::CpuAddr);
    Access::Refresh(cache, id);
    CHECK(Access::Uploads(cache) == 1);
    Vulkan::Image& image = Access::Get(cache, id);
    CHECK(image.HostFormat() == host_format);
    CHECK(Access::ImageBytes(cache, id) == Common::AlignUp(expected.size(), 1024));
    const VideoCommon::ImageViewInfo view_info(VideoCommon::ImageViewType::e2DArray, guest_format,
                                               {{0, 0}, {3, 2}});
    const Vulkan::ImageView view(*h->runtime, view_info, id, image);
    CHECK(view.Handle(Shader::TextureType::ColorArray2D) != VK_NULL_HANDLE);

    auto map = h->runtime->DownloadStagingBuffer(expected.size(), true);
    image.DownloadMemory(map.buffer, map.offset, copies);
    h->scheduler->Finish();
    CHECK(std::memcmp(map.mapped_span.data(), expected.data(), expected.size()) == 0);
    h->runtime->FreeDeferredStagingBuffer(map);
}

TEST_CASE("Render targets keep the guest's size when a scaled copy gets no memory",
          "[video_core][vulkan][texture_cache][rescaling]") {
    using Access = VideoCommon::UploadMemoryTestAccess;
    struct Case {
        bool has_color;
        Tegra::DepthFormat depth;
        VkFormat refused;
    };
    const auto [has_color, depth, refused] =
        GENERATE(Case{true, Tegra::DepthFormat::Z32_FLOAT, VK_FORMAT_A8B8G8R8_UNORM_PACK32},
                 Case{true, Tegra::DepthFormat::Z32_FLOAT, VK_FORMAT_D32_SFLOAT},
                 // A shadow map
                 Case{false, Tegra::DepthFormat::Z16_UNORM, VK_FORMAT_D16_UNORM});
    const bool without_memory = GENERATE(true, false);
    CAPTURE(has_color, refused, without_memory);
    const auto previous = Settings::values.resolution_info;
    SCOPE_EXIT {
        Settings::values.resolution_info = previous;
    };
    Settings::values.resolution_info = {
        .up_scale = 2, .up_factor = 2.0f, .down_factor = 0.5f, .active = true};

    // Every word is a depth between 0 and 1, as a float or as two integers.
    constexpr u32 TargetBytes = TargetSize * TargetSize * 4;
    std::vector<f32> guest(TargetBytes * 2 / sizeof(f32));
    std::mt19937 rng{2694};
    std::ranges::generate(guest, [&] { return static_cast<f32>(rng() % 0xFFFF) / 0xFFFF; });
    const std::span guest_bytes{reinterpret_cast<const u8*>(guest.data()), TargetBytes * 2};
    const auto h = std::make_unique<Harness>();
    const auto textures = std::make_unique<GuestTextures>(*h, guest_bytes);
    auto& cache = *textures->cache;

    auto& regs = Access::Regs(cache);
    if (has_color) {
        regs.rt_control.count.Assign(1);
        regs.rt[0].address_low = static_cast<u32>(GuestTextures::GpuAddr);
        regs.rt[0].width = regs.rt[0].height = TargetSize;
        regs.rt[0].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
        regs.rt[0].tile_mode.block_height.Assign(4);
        regs.rt[0].depth.Assign(1);
    }
    regs.zeta_enable = 1;
    regs.zeta.address_low = static_cast<u32>(GuestTextures::GpuAddr) + TargetBytes;
    regs.zeta.format = depth;
    regs.zeta.tile_mode.block_height.Assign(4);
    regs.zeta_size.width = regs.zeta_size.height = TargetSize;
    regs.zeta_size.depth.Assign(1);
    regs.surface_clip.width.Assign(TargetSize);
    regs.surface_clip.height.Assign(TargetSize);

    no_scaled_copies = without_memory ? refused : VK_FORMAT_UNDEFINED;
    refusals = 0;
    const u32 size = without_memory ? TargetSize : TargetSize * 2;
    u32 asked = 0;
    for (u32 draw = 0; draw < 3; ++draw) {
        CAPTURE(draw);
        const Vulkan::Framebuffer& framebuffer = Access::Draw(cache);
        CHECK(framebuffer.RenderArea().width == size);
        CHECK(framebuffer.RenderArea().height == size);
        CHECK(framebuffer.IsRescaled() == !without_memory);
        const auto images = Access::BoundImages(cache);
        REQUIRE(images.size() == (has_color ? 2 : 1));
        for (const Vulkan::Image* image : images) {
            CHECK(image->IsRescaled() == !without_memory);
        }
        if (draw == 0) {
            asked = refusals;
            CHECK((asked != 0) == without_memory);
        }
        // The later draws don't ask again.
        CHECK(refusals == asked);
        h->scheduler->Finish();
        cache.TickFrame();
    }
    if (!without_memory) {
        return;
    }
    for (Vulkan::Image* const image : Access::BoundImages(cache)) {
        std::vector<u8> expected(image->unswizzled_size_bytes);
        const auto copies = VideoCommon::UnswizzleImage(
            *textures->memory, image->gpu_addr, image->info,
            guest_bytes.subspan(image->gpu_addr - GuestTextures::GpuAddr, image->guest_size_bytes),
            expected);
        auto map = h->runtime->DownloadStagingBuffer(expected.size(), true);
        image->DownloadMemory(map.buffer, map.offset, copies);
        h->scheduler->Finish();
        CHECK(std::memcmp(map.mapped_span.data(), expected.data(), expected.size()) == 0);
        h->runtime->FreeDeferredStagingBuffer(map);
    }
}

TEST_CASE("Render targets keep the guest's size with stencil that can't be scaled",
          "[video_core][vulkan][texture_cache][rescaling]") {
    using Access = VideoCommon::UploadMemoryTestAccess;
    // Both have four samples: no blit can scale them, and the draw that scales color can't write
    // stencil alone.
    constexpr u32 Pixels = TargetSize / 2;
    constexpr u32 ColorBytes = TargetSize * TargetSize * 4;
    const ScaledImages scale{true};
    const auto h = std::make_unique<Harness>();
    const auto textures = std::make_unique<GuestTextures>(*h, std::vector<u8>(ColorBytes * 2));
    auto& cache = *textures->cache;

    auto& regs = Access::Regs(cache);
    regs.anti_alias_samples_mode = Tegra::Texture::MsaaMode::Msaa2x2;
    regs.rt_control.count.Assign(1);
    regs.rt[0].address_low = static_cast<u32>(GuestTextures::GpuAddr);
    regs.rt[0].width = regs.rt[0].height = TargetSize;
    regs.rt[0].format = Tegra::RenderTargetFormat::A8B8G8R8_UNORM;
    regs.rt[0].tile_mode.block_height.Assign(4);
    regs.rt[0].depth.Assign(1);
    regs.zeta.address_low = static_cast<u32>(GuestTextures::GpuAddr) + ColorBytes;
    regs.zeta.format = Tegra::DepthFormat::S8_UINT;
    regs.zeta.tile_mode.block_height.Assign(4);
    regs.zeta_size.width = regs.zeta_size.height = TargetSize;
    regs.zeta_size.depth.Assign(1);
    regs.surface_clip.width.Assign(Pixels);
    regs.surface_clip.height.Assign(Pixels);

    const bool has_stencil = GENERATE(true, false);
    CAPTURE(has_stencil);
    regs.zeta_enable = has_stencil ? 1 : 0;
    // Color alone is scaled from the second frame it is drawn in
    for (u32 draw = 0; draw < 3; ++draw) {
        CAPTURE(draw);
        const bool scaled = !has_stencil && draw != 0;
        const Vulkan::Framebuffer& framebuffer = Access::Draw(cache);
        CHECK(framebuffer.RenderArea().width == (scaled ? Pixels * 2 : Pixels));
        CHECK(framebuffer.RenderArea().height == (scaled ? Pixels * 2 : Pixels));
        CHECK(framebuffer.IsRescaled() == scaled);
        const auto images = Access::BoundImages(cache);
        REQUIRE(images.size() == (has_stencil ? 2 : 1));
        for (const Vulkan::Image* image : images) {
            CHECK(image->info.num_samples == 4);
            CHECK(image->IsRescaled() == scaled);
            // Nor was a scaled copy made that isn't used
            CHECK(image->HasScaled() == scaled);
        }
        if (has_stencil) {
            CHECK(images[1]->info.format == VideoCore::Surface::PixelFormat::S8_UINT);
            // Its own refusal, which the cache looks at before it asks for a scaled copy again
            CHECK(images[1]->scale_refused);
        }
        h->scheduler->Finish();
        cache.TickFrame();
    }
}
