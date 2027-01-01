// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <optional>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "common/logging.h"
#include "common/settings.h"
#include "core/device_memory.h"
#include "tests/common/committed_guest_memory.h"
#include "tests/common/test_log.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/present.h"
#include "video_core/renderer_vulkan/present/filters.h"
#include "video_core/renderer_vulkan/present/layer.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace {

using Settings::ScalingFilter;

/// Captures log lines for the test and restores the ring and filter afterwards.
struct ScopedLogRing {
    ScopedLogRing() {
        Tests::InitializeTestLog();
        Common::Log::SetGlobalFilter(Common::Log::Filter{Common::Log::Level::Trace});
        Common::Log::SetRingCapacity(0);
        Common::Log::SetRingCapacity(64);
    }
    ~ScopedLogRing() {
        Common::Log::SetRingCapacity(0);
        Common::Log::Filter filter;
        filter.ParseFilterString(Settings::values.log_filter.GetValue());
        Common::Log::SetGlobalFilter(filter);
    }
};

int CountLog(std::string_view first, std::string_view second = {}) {
    int count = 0;
    for (const auto& line : Common::Log::ReadRing(0)) {
        if (line.text.find(first) != std::string::npos &&
            (second.empty() || line.text.find(second) != std::string::npos)) {
            ++count;
        }
    }
    return count;
}

/// Refuses selected vkCreateGraphicsPipelines calls and counts the objects released through the
/// device dispatch, so a test can check both the refusal and the cleanup.
class PipelineInjector {
public:
    explicit PipelineInjector(Vulkan::Device& device)
        : dispatch{const_cast<Vulkan::vk::DeviceDispatch&>(device.GetDispatchLoader())} {
        original_create = dispatch.vkCreateGraphicsPipelines;
        original_destroy_pipeline = dispatch.vkDestroyPipeline;
        original_destroy_image_view = dispatch.vkDestroyImageView;
        original_destroy_framebuffer = dispatch.vkDestroyFramebuffer;
        original_destroy_render_pass = dispatch.vkDestroyRenderPass;
        original_destroy_sampler = dispatch.vkDestroySampler;
        original_destroy_shader_module = dispatch.vkDestroyShaderModule;
        original_destroy_descriptor_pool = dispatch.vkDestroyDescriptorPool;
        original_destroy_descriptor_set_layout = dispatch.vkDestroyDescriptorSetLayout;
        original_destroy_pipeline_layout = dispatch.vkDestroyPipelineLayout;
        dispatch.vkCreateGraphicsPipelines = &CreateGraphicsPipelines;
        dispatch.vkDestroyPipeline = &DestroyPipeline;
        dispatch.vkDestroyImageView = &DestroyImageView;
        dispatch.vkDestroyFramebuffer = &DestroyFramebuffer;
        dispatch.vkDestroyRenderPass = &DestroyRenderPass;
        dispatch.vkDestroySampler = &DestroySampler;
        dispatch.vkDestroyShaderModule = &DestroyShaderModule;
        dispatch.vkDestroyDescriptorPool = &DestroyDescriptorPool;
        dispatch.vkDestroyDescriptorSetLayout = &DestroyDescriptorSetLayout;
        dispatch.vkDestroyPipelineLayout = &DestroyPipelineLayout;
        Reset();
    }

    ~PipelineInjector() {
        dispatch.vkCreateGraphicsPipelines = original_create;
        dispatch.vkDestroyPipeline = original_destroy_pipeline;
        dispatch.vkDestroyImageView = original_destroy_image_view;
        dispatch.vkDestroyFramebuffer = original_destroy_framebuffer;
        dispatch.vkDestroyRenderPass = original_destroy_render_pass;
        dispatch.vkDestroySampler = original_destroy_sampler;
        dispatch.vkDestroyShaderModule = original_destroy_shader_module;
        dispatch.vkDestroyDescriptorPool = original_destroy_descriptor_pool;
        dispatch.vkDestroyDescriptorSetLayout = original_destroy_descriptor_set_layout;
        dispatch.vkDestroyPipelineLayout = original_destroy_pipeline_layout;
    }

    /// Refuse the 1-based `call`th pipeline creation, or every call when `call` is 0.
    void FailOnCall(int call, VkResult result) {
        Reset();
        fail_on_call = call;
        fail_result = result;
    }

    static inline int create_calls{};
    static inline int pipelines_destroyed{};
    static inline int image_views_destroyed{};
    static inline int framebuffers_destroyed{};
    static inline int render_passes_destroyed{};
    static inline int samplers_destroyed{};
    static inline int shader_modules_destroyed{};
    static inline int descriptor_pools_destroyed{};
    static inline int descriptor_set_layouts_destroyed{};
    static inline int pipeline_layouts_destroyed{};

private:
    static void Reset() {
        create_calls = 0;
        pipelines_destroyed = 0;
        image_views_destroyed = 0;
        framebuffers_destroyed = 0;
        render_passes_destroyed = 0;
        samplers_destroyed = 0;
        shader_modules_destroyed = 0;
        descriptor_pools_destroyed = 0;
        descriptor_set_layouts_destroyed = 0;
        pipeline_layouts_destroyed = 0;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL CreateGraphicsPipelines(
        VkDevice device, VkPipelineCache cache, u32 count,
        const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* allocator,
        VkPipeline* pipelines) {
        ++create_calls;
        if (fail_on_call == 0 || create_calls == fail_on_call) {
            return fail_result;
        }
        return original_create(device, cache, count, infos, allocator, pipelines);
    }

    static VKAPI_ATTR void VKAPI_CALL DestroyPipeline(VkDevice device, VkPipeline pipeline,
                                                      const VkAllocationCallbacks* allocator) {
        ++pipelines_destroyed;
        original_destroy_pipeline(device, pipeline, allocator);
    }
    static VKAPI_ATTR void VKAPI_CALL DestroyImageView(VkDevice device, VkImageView view,
                                                       const VkAllocationCallbacks* allocator) {
        ++image_views_destroyed;
        original_destroy_image_view(device, view, allocator);
    }
    static VKAPI_ATTR void VKAPI_CALL DestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer,
                                                         const VkAllocationCallbacks* allocator) {
        ++framebuffers_destroyed;
        original_destroy_framebuffer(device, framebuffer, allocator);
    }
    static VKAPI_ATTR void VKAPI_CALL DestroyRenderPass(VkDevice device, VkRenderPass render_pass,
                                                        const VkAllocationCallbacks* allocator) {
        ++render_passes_destroyed;
        original_destroy_render_pass(device, render_pass, allocator);
    }
    static VKAPI_ATTR void VKAPI_CALL DestroySampler(VkDevice device, VkSampler sampler,
                                                     const VkAllocationCallbacks* allocator) {
        ++samplers_destroyed;
        original_destroy_sampler(device, sampler, allocator);
    }
    static VKAPI_ATTR void VKAPI_CALL DestroyShaderModule(VkDevice device,
                                                          VkShaderModule module,
                                                          const VkAllocationCallbacks* allocator) {
        ++shader_modules_destroyed;
        original_destroy_shader_module(device, module, allocator);
    }
    static VKAPI_ATTR void VKAPI_CALL DestroyDescriptorPool(VkDevice device, VkDescriptorPool pool,
                                                            const VkAllocationCallbacks* allocator) {
        ++descriptor_pools_destroyed;
        original_destroy_descriptor_pool(device, pool, allocator);
    }
    static VKAPI_ATTR void VKAPI_CALL DestroyDescriptorSetLayout(
        VkDevice device, VkDescriptorSetLayout layout, const VkAllocationCallbacks* allocator) {
        ++descriptor_set_layouts_destroyed;
        original_destroy_descriptor_set_layout(device, layout, allocator);
    }
    static VKAPI_ATTR void VKAPI_CALL DestroyPipelineLayout(
        VkDevice device, VkPipelineLayout layout, const VkAllocationCallbacks* allocator) {
        ++pipeline_layouts_destroyed;
        original_destroy_pipeline_layout(device, layout, allocator);
    }

    Vulkan::vk::DeviceDispatch& dispatch;
    static inline PFN_vkCreateGraphicsPipelines original_create{};
    static inline PFN_vkDestroyPipeline original_destroy_pipeline{};
    static inline PFN_vkDestroyImageView original_destroy_image_view{};
    static inline PFN_vkDestroyFramebuffer original_destroy_framebuffer{};
    static inline PFN_vkDestroyRenderPass original_destroy_render_pass{};
    static inline PFN_vkDestroySampler original_destroy_sampler{};
    static inline PFN_vkDestroyShaderModule original_destroy_shader_module{};
    static inline PFN_vkDestroyDescriptorPool original_destroy_descriptor_pool{};
    static inline PFN_vkDestroyDescriptorSetLayout original_destroy_descriptor_set_layout{};
    static inline PFN_vkDestroyPipelineLayout original_destroy_pipeline_layout{};
    static inline int fail_on_call{};
    static inline VkResult fail_result{VK_ERROR_UNKNOWN};
};

} // Anonymous namespace

TEST_CASE("A refused scaling filter stays on Bilinear until the player picks another",
          "[video_core][window_filter]") {
    ScopedLogRing log;
    Vulkan::ScalingFilterFallback fallback;

    CHECK(fallback.Resolve(ScalingFilter::Fsr) == ScalingFilter::Fsr);
    fallback.Refuse(ScalingFilter::Fsr, VK_ERROR_UNKNOWN);
    CHECK(fallback.Refused());
    CHECK(CountLog("Scaling filter Fsr", "VK_ERROR_UNKNOWN") == 1);

    // The same selection keeps using Bilinear and does not log or refuse again.
    CHECK(fallback.Resolve(ScalingFilter::Fsr) == ScalingFilter::Bilinear);
    CHECK(fallback.Resolve(ScalingFilter::Fsr) == ScalingFilter::Bilinear);
    CHECK(CountLog("Scaling filter") == 1);

    // Picking another filter clears the refusal, so picking Fsr again tries it again.
    CHECK(fallback.Resolve(ScalingFilter::Lanczos) == ScalingFilter::Lanczos);
    CHECK_FALSE(fallback.Refused());
    CHECK(fallback.Resolve(ScalingFilter::Fsr) == ScalingFilter::Fsr);

    fallback.Refuse(ScalingFilter::Fsr, VK_ERROR_OUT_OF_DEVICE_MEMORY);
    CHECK(fallback.Resolve(ScalingFilter::Fsr) == ScalingFilter::Bilinear);
    CHECK(CountLog("VK_ERROR_OUT_OF_DEVICE_MEMORY") == 1);
    CHECK(CountLog("Scaling filter") == 2);
}

TEST_CASE("A refused scaling filter pipeline falls back to Bilinear",
          "[video_core][vulkan][window_filter]") {
    ScopedLogRing log;
    VideoCore::Tests::VulkanTestDevice test;
    PipelineInjector injector{*test.device};
    constexpr VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;

    SECTION("FSR's reduce pipeline is refused") {
        Vulkan::ScalingFilterFallback fallback;
        // Fsr builds 3 present pipelines, then fails the first reduce pipeline. Bilinear builds 3.
        injector.FailOnCall(4, VK_ERROR_UNKNOWN);
        auto pass = Vulkan::MakeWindowAdaptPass(*test.device, format, ScalingFilter::Fsr, fallback);
        REQUIRE(pass);
        CHECK(injector.create_calls == 7);
        // The 3 pipelines from the failed Fsr attempt were released.
        CHECK(injector.pipelines_destroyed == 3);
        CHECK(injector.shader_modules_destroyed == 3);
        CHECK(injector.samplers_destroyed == 1);
        CHECK(injector.render_passes_destroyed == 1);
        CHECK(injector.descriptor_set_layouts_destroyed == 1);
        CHECK(injector.pipeline_layouts_destroyed == 1);
        CHECK(fallback.Refused());
        CHECK(fallback.Resolve(ScalingFilter::Fsr) == ScalingFilter::Bilinear);
        CHECK(CountLog("Scaling filter Fsr", "VK_ERROR_UNKNOWN") == 1);

        // A second frame with the same selection builds only Bilinear, without logging again.
        pass.reset();
        const int calls = injector.create_calls;
        auto again =
            Vulkan::MakeWindowAdaptPass(*test.device, format, ScalingFilter::Fsr, fallback);
        REQUIRE(again);
        CHECK(injector.create_calls == calls + 3);
        CHECK(CountLog("Scaling filter") == 1);

        // Picking another filter clears the refusal; Fsr would be tried again on a new selection.
        auto lanczos =
            Vulkan::MakeWindowAdaptPass(*test.device, format, ScalingFilter::Lanczos, fallback);
        REQUIRE(lanczos);
        CHECK_FALSE(fallback.Refused());
        CHECK(fallback.Resolve(ScalingFilter::Fsr) == ScalingFilter::Fsr);
    }

    SECTION("Lanczos is refused") {
        Vulkan::ScalingFilterFallback fallback;
        injector.FailOnCall(1, VK_ERROR_UNKNOWN);
        auto pass =
            Vulkan::MakeWindowAdaptPass(*test.device, format, ScalingFilter::Lanczos, fallback);
        REQUIRE(pass);
        // Lanczos failed its first pipeline, then Bilinear built its 3.
        CHECK(injector.create_calls == 4);
        CHECK(fallback.Refused());
        CHECK(fallback.Resolve(ScalingFilter::Lanczos) == ScalingFilter::Bilinear);
        CHECK(CountLog("Scaling filter Lanczos", "VK_ERROR_UNKNOWN") == 1);
    }

    SECTION("VK_ERROR_DEVICE_LOST keeps the existing error path") {
        Vulkan::ScalingFilterFallback fallback;
        injector.FailOnCall(4, VK_ERROR_DEVICE_LOST);
        try {
            (void)Vulkan::MakeWindowAdaptPass(*test.device, format, ScalingFilter::Fsr, fallback);
            FAIL("VK_ERROR_DEVICE_LOST was swallowed");
        } catch (const Vulkan::vk::Exception& exception) {
            CHECK(exception.GetResult() == VK_ERROR_DEVICE_LOST);
        }
        CHECK(injector.create_calls == 4);
        CHECK(injector.pipelines_destroyed == 3);
        CHECK_FALSE(fallback.Refused());
        CHECK(CountLog("Scaling filter") == 0);
    }

    SECTION("Bilinear failing keeps the existing error path") {
        Vulkan::ScalingFilterFallback fallback;
        injector.FailOnCall(0, VK_ERROR_UNKNOWN);
        try {
            (void)Vulkan::MakeWindowAdaptPass(*test.device, format, ScalingFilter::Fsr, fallback);
            FAIL("A refused Bilinear pass was swallowed");
        } catch (const Vulkan::vk::Exception& exception) {
            CHECK(exception.GetResult() == VK_ERROR_UNKNOWN);
        }
        // Fsr failed, then the Bilinear fallback failed; neither was hidden.
        CHECK(injector.create_calls == 2);
        CHECK(fallback.Refused());

        Vulkan::ScalingFilterFallback bilinear;
        injector.FailOnCall(0, VK_ERROR_UNKNOWN);
        try {
            (void)Vulkan::MakeWindowAdaptPass(*test.device, format, ScalingFilter::Bilinear,
                                              bilinear);
            FAIL("A refused Bilinear pass was swallowed");
        } catch (const Vulkan::vk::Exception& exception) {
            CHECK(exception.GetResult() == VK_ERROR_UNKNOWN);
        }
        CHECK(injector.create_calls == 1);
        CHECK_FALSE(bilinear.Refused());
        CHECK(CountLog("Scaling filter") == 1);
    }
}

TEST_CASE("A refused upscaler falls back through Layer",
          "[video_core][vulkan][window_filter]") {
    ScopedLogRing log;
    ScopedSystemTestContext context;
    VideoCore::Tests::VulkanTestDevice test;
    PipelineInjector injector{*test.device};

    Core::DeviceMemory physical;
    Tests::CommitFixtureMemory(physical);
    Tegra::MaxwellDeviceMemoryManager device_memory{physical};
    Vulkan::MemoryAllocator allocator{*test.device};
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{*test.device, tracker};
    const Vulkan::vk::DescriptorSetLayout descriptor_layout =
        Vulkan::CreateWrappedDescriptorSetLayout(
            *test.device, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER});
    const VkDescriptorSetLayout layout = *descriptor_layout;
    Vulkan::ScalingFilterFallback fallback;

    SECTION("FSR's RCAS pipeline is refused") {
        injector.FailOnCall(2, VK_ERROR_UNKNOWN);
        Vulkan::Layer layer{*test.device, allocator, scheduler, device_memory, 1, {64, 64}, layout,
                            PresentFiltersForDisplay, ScalingFilter::Fsr, fallback};
        CHECK(layer.ScalingFilterFailed());
        CHECK(fallback.Refused());
        CHECK(fallback.Resolve(ScalingFilter::Fsr) == ScalingFilter::Bilinear);
        CHECK(CountLog("Scaling filter Fsr", "VK_ERROR_UNKNOWN") == 1);
        // The half-built FSR images, framebuffers, shaders and layouts were released.
        CHECK(injector.image_views_destroyed == 2);
        CHECK(injector.framebuffers_destroyed == 2);
        CHECK(injector.render_passes_destroyed == 1);
        CHECK(injector.samplers_destroyed == 1);
        CHECK(injector.shader_modules_destroyed == 3);
        CHECK(injector.descriptor_pools_destroyed == 1);
        CHECK(injector.descriptor_set_layouts_destroyed == 1);
        CHECK(injector.pipeline_layouts_destroyed == 1);
        // The EASU pipeline built before RCAS failed was released.
        CHECK(injector.pipelines_destroyed == 1);
    }

    SECTION("SGSR Edge's pipeline is refused") {
        injector.FailOnCall(1, VK_ERROR_UNKNOWN);
        Vulkan::Layer layer{*test.device, allocator, scheduler, device_memory, 1, {64, 64}, layout,
                            PresentFiltersForDisplay, ScalingFilter::SgsrEdge, fallback};
        CHECK(layer.ScalingFilterFailed());
        CHECK(fallback.Refused());
        CHECK(fallback.Resolve(ScalingFilter::SgsrEdge) == ScalingFilter::Bilinear);
        CHECK(CountLog("Scaling filter SgsrEdge", "VK_ERROR_UNKNOWN") == 1);
        CHECK(injector.image_views_destroyed == 1);
        CHECK(injector.framebuffers_destroyed == 1);
        CHECK(injector.render_passes_destroyed == 1);
        CHECK(injector.samplers_destroyed == 1);
        CHECK(injector.shader_modules_destroyed == 2);
        CHECK(injector.descriptor_pools_destroyed == 1);
        CHECK(injector.descriptor_set_layouts_destroyed == 1);
        CHECK(injector.pipeline_layouts_destroyed == 1);
        CHECK(injector.pipelines_destroyed == 0);
    }

    SECTION("VK_ERROR_DEVICE_LOST keeps the existing error path") {
        injector.FailOnCall(2, VK_ERROR_DEVICE_LOST);
        try {
            Vulkan::Layer layer{*test.device, allocator, scheduler, device_memory, 1, {64, 64},
                                layout, PresentFiltersForDisplay, ScalingFilter::Fsr, fallback};
            FAIL("VK_ERROR_DEVICE_LOST was swallowed");
        } catch (const Vulkan::vk::Exception& exception) {
            CHECK(exception.GetResult() == VK_ERROR_DEVICE_LOST);
        }
        CHECK(injector.pipelines_destroyed == 1);
        CHECK_FALSE(fallback.Refused());
        CHECK(CountLog("Scaling filter") == 0);
    }
}
