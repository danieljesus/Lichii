// SPDX-FileCopyrightText: Copyright 2027 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// A draw that waits for its pipeline's background translation while another thread writes a
// different program over its shader: the lookup goes on with the new program's key, whose pipeline
// earlier draws, queued or recorded, may hold already.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include <catch2/catch_test_macros.hpp>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/engines/maxwell_3d.h"
#include "video_core/control/channel_state.h"
#include "video_core/gpu.h"

#include "common/settings.h"
#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/renderer_null/null_rasterizer.h"
#include "video_core/renderer_vulkan/blit_image.h"
#include "video_core/renderer_vulkan/vk_buffer_cache.h"
#include "video_core/renderer_vulkan/vk_descriptor_buffer.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/renderer_vulkan/vk_render_pass_cache.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/shader_notify.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace Vulkan {
struct PipelineCacheTestAccess {
    using Activity = PipelineCache::AsyncTranslationActivity;

    static void Bind(PipelineCache& cache, Tegra::Engines::Maxwell3D& engine,
                     Tegra::MemoryManager& memory) {
        cache.maxwell3d = &engine;
        cache.gpu_memory = &memory;
        cache.current_address_space = memory.GetID();
    }
    /// Whether the cache still has `pipeline`, in use or waiting for the GPU to be done with it.
    static bool Keeps(const PipelineCache& cache, const GraphicsPipeline* pipeline) {
        const auto holds = [pipeline](const auto& entry) {
            return entry.second.get() == pipeline;
        };
        return std::ranges::any_of(cache.graphics_cache, holds) ||
               std::ranges::any_of(cache.evicted_pipelines, holds);
    }
    static std::size_t Cached(const PipelineCache& cache) {
        return cache.graphics_cache.size();
    }
    static std::size_t Pending(const PipelineCache& cache) {
        return cache.async_runtime_builds.size();
    }
    /// The build of the last key looked up
    static std::pair<VideoCommon::ShaderJobHandle, std::shared_ptr<Activity>> Build(
        const PipelineCache& cache) {
        const auto it = cache.async_runtime_builds.find(cache.graphics_key);
        REQUIRE(it != cache.async_runtime_builds.end());
        return {it->second->job, it->second->activity};
    }
    /// Translations stop at their start while this is held.
    static std::unique_lock<std::mutex> HoldTranslations(PipelineCache& cache) {
        return std::unique_lock{cache.spare_pools_mutex};
    }
};
} // namespace Vulkan

namespace {
using Access = Vulkan::PipelineCacheTestAccess;
using Maxwell = Tegra::Engines::Maxwell3D::Regs;

template <typename Predicate>
void WaitUntil(Predicate&& predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{30};
    while (!predicate()) {
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::microseconds{100});
    }
}

/// The pipeline cache on a Vulkan driver, with one page of guest vertex programs.
struct Harness {
    static constexpr GPUVAddr ProgramRegion = 0x100000;
    static constexpr DAddr DevicePage = 0x200000;
    static constexpr u32 ProgramBytes = 0x50 + 0x20;
    static constexpr std::size_t VertexB = static_cast<std::size_t>(Maxwell::ShaderType::VertexB);

    Harness() {
        Settings::values.use_asynchronous_shaders.SetValue(true);
        memory.BindRasterizer(&rasterizer);
        system.Initialize();
        process.emplace(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(24, 12);
        table.entries.GetAndFault(0x10).Store(false, Common::PageType::Memory, 1,
                                              reinterpret_cast<uintptr_t>(page) - 0x10000);
        process->GetMemory().SetCurrentPageTable(*process);
        device_memory.BindInterface(&rasterizer);
        asid = device_memory.RegisterProcess(&process->GetMemory());
        device_memory.Map(DevicePage, 0x10000, 0x1000, asid);
        for (GPUVAddr offset = 0; offset < 0x100000; offset += 0x1000) {
            memory.Map(ProgramRegion + offset, DevicePage, 0x1000, Tegra::PTEKind::PITCH, false);
        }
        std::memset(page, 0, 0x1000);

        auto& regs = maxwell3d.regs;
        regs.program_region.address_high = static_cast<u32>(ProgramRegion >> 32);
        regs.program_region.address_low = static_cast<u32>(ProgramRegion);
        regs.tex_header.address_high = static_cast<u32>(ProgramRegion >> 32);
        regs.tex_header.address_low = static_cast<u32>(ProgramRegion);
        regs.tex_header.limit = 0;
        regs.rasterize_enable = 1;
        cache.emplace(device_memory, *test.device, scheduler, descriptors, guest_queue, ring,
                      render_passes, buffer_cache, texture_cache, notify);
        Access::Bind(*cache, maxwell3d, memory);
    }
    ~Harness() {
        scheduler.Finish();
        cache.reset();
        device_memory.Unmap(DevicePage, 0x1000);
        device_memory.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(&*process);
        Settings::values.use_asynchronous_shaders.SetValue(async_shaders);
        VideoCommon::Nx2FastDraw::g_dynamic_vertex_input = vertex_input;
        VideoCommon::Nx2FastDraw::g_dynamic_vertex_streams = vertex_streams;
        VideoCommon::Nx2FastDraw::g_dynamic_state_mask = state_mask;
    }

    /// Puts a vertex program at `offset`; `variant` changes its code.
    void Write(u32 offset, u32 variant) {
        std::array<u64, ProgramBytes / sizeof(u64)> words{};
        words[0] = 0x0002'0461; // A vertex program
        words[10] = 0x001F8000FC0007E0ULL;
        words[11] = (0x010ULL << 52) | (u64{variant} << 20) | (0xFULL << 12) | (0x7ULL << 16);
        words[12] = 0xE30000000007000FULL; // EXIT
        words[13] = 0xE2400FFFFF87000FULL; // The program's end
        std::memcpy(page + offset, words.data(), sizeof(words));
    }
    void Invalidate(u32 offset) {
        cache->InvalidateRegion(DevicePage + offset, ProgramBytes);
    }
    /// A draw's lookup. Skippable ones don't wait for a pipeline that is still building.
    Vulkan::GraphicsPipeline* Draw(u32 offset, bool skippable) {
        maxwell3d.regs.pipelines[VertexB].offset = offset;
        maxwell3d.draw_manager.draw_state.draw_element_count = skippable ? 300 : 3;
        maxwell3d.dirty.flags[VideoCommon::Dirty::Shaders] = true;
        return cache->CurrentGraphicsPipeline();
    }
    /// A draw at `offset` waits for the pipeline a skipped draw there left building, and the
    /// program `variant` is written over its own meanwhile.
    Vulkan::GraphicsPipeline* DrawWrittenOver(u32 offset, u32 variant,
                                              std::unique_lock<std::mutex> translations) {
        const auto [job, activity] = Access::Build(*cache);
        WaitUntil([&] { return job.Status() == VideoCommon::ShaderJobStatus::Cpu; });
        Vulkan::GraphicsPipeline* drawn{};
        std::jthread gpu_thread{[&] { drawn = Draw(offset, false); }};
        // The lookup has read the stages and found the build it now waits for.
        WaitUntil([&] { return job.Priority() == VideoCommon::ShaderJobPriority::NeedNow; });
        std::jthread cpu_thread{[&] {
            Write(offset, variant);
            Invalidate(offset);
        }};
        WaitUntil([&] { return activity->IsInvalidated(); });
        // The write goes on when the translation ends, and so does the draw. Let the write go
        // first: the draw then always sees the new program.
        activity->MarkCpuDone();
        cpu_thread.join();
        translations.unlock();
        gpu_thread.join();
        return drawn;
    }

    // First: the test skips here without a driver, before anything is changed.
    VideoCore::Tests::VulkanTestDevice test;
    const bool async_shaders = Settings::values.use_asynchronous_shaders.GetValue();
    // What a pipeline cache tells the whole process about its device's dynamic state
    const bool vertex_input = VideoCommon::Nx2FastDraw::g_dynamic_vertex_input;
    const bool vertex_streams = VideoCommon::Nx2FastDraw::g_dynamic_vertex_streams;
    const u8 state_mask = VideoCommon::Nx2FastDraw::g_dynamic_state_mask;
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    Tegra::MemoryManager memory{system, device_memory, 32, 1ULL << 31, 16};
    std::optional<Kernel::KProcess> process;
    u8* const page = physical.GetPointerFromRaw<u8>(0x10000);
    Core::Asid asid{};
    Tegra::Engines::Maxwell3D maxwell3d{memory};

    Vulkan::MemoryAllocator allocator{*test.device};
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{*test.device, tracker};
    Vulkan::StagingBufferPool staging{*test.device, allocator, scheduler, nullptr, 1};
    Vulkan::DescriptorPool descriptors{*test.device, scheduler};
    Vulkan::GuestDescriptorQueue guest_queue{*test.device, 0x10000};
    Vulkan::ComputePassDescriptorQueue pass_queue{*test.device, 0x10000};
    Vulkan::DescriptorBufferRing ring{*test.device, allocator};
    Vulkan::BlitImageHelper blit{*test.device, scheduler, tracker, descriptors};
    Vulkan::RenderPassCache render_passes{*test.device};
    Vulkan::TextureCacheRuntime texture_runtime{*test.device,  scheduler,   allocator, staging,
                                                blit,          render_passes, descriptors,
                                                pass_queue};
    Vulkan::TextureCache texture_cache{texture_runtime, device_memory};
    Vulkan::BufferCacheRuntime buffer_runtime{*test.device, allocator,   scheduler,  staging,
                                              guest_queue,  pass_queue,  descriptors};
    Vulkan::BufferCache buffer_cache{device_memory, buffer_runtime};
    VideoCore::ShaderNotify notify;
    std::optional<Vulkan::PipelineCache> cache;
};

constexpr u32 First = 1;
constexpr u32 Second = 2;
} // Anonymous namespace

TEST_CASE("A program written back while a draw waits keeps the pipeline earlier draws use",
          "[video_core][vulkan][pipeline_replaced]") {
    const auto h = std::make_unique<Harness>();
    h->Write(0, First);
    Vulkan::GraphicsPipeline* const queued = h->Draw(0, false);
    REQUIRE(queued != nullptr);

    h->Write(0, Second);
    h->Invalidate(0);
    auto translations = Access::HoldTranslations(*h->cache);
    REQUIRE(h->Draw(0, true) == nullptr);
    REQUIRE(Access::Pending(*h->cache) == 1);

    Vulkan::GraphicsPipeline* const drawn = h->DrawWrittenOver(0, First, std::move(translations));
    // No frame ended and nothing was submitted since the first draw.
    CHECK(Access::Keeps(*h->cache, queued));
    CHECK(drawn == queued);
    CHECK(Access::Cached(*h->cache) == 1);
}

TEST_CASE("A build that ends later keeps the pipeline of its key that a draw uses already",
          "[video_core][vulkan][pipeline_replaced]") {
    constexpr u32 Other = 0x800;
    const auto h = std::make_unique<Harness>();
    h->Write(0, Second);
    h->Write(Other, First);
    auto translations = Access::HoldTranslations(*h->cache);
    REQUIRE(h->Draw(0, true) == nullptr);
    REQUIRE(h->Draw(Other, true) == nullptr);
    REQUIRE(Access::Pending(*h->cache) == 2);
    REQUIRE(h->Draw(0, true) == nullptr);

    // The program at Other, still building, is written over the one the draw waits for.
    Vulkan::GraphicsPipeline* const queued = h->DrawWrittenOver(0, First, std::move(translations));
    REQUIRE(queued != nullptr);
    WaitUntil([&] {
        h->cache->TickFrame(false);
        return Access::Pending(*h->cache) == 0;
    });
    // The GPU has run nothing since the draw.
    CHECK(Access::Keeps(*h->cache, queued));
    CHECK(Access::Cached(*h->cache) == 1);
}
