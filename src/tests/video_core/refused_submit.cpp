// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#ifdef __linux__
#include <sys/wait.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/crash_record.h"
#include "common/scope_exit.h"
#include "tests/common/temp_dir.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/video_core.h"

namespace {

/// A driver that refuses the next submits with one result.
struct Driver {
    static inline PFN_vkQueueSubmit submit;
    static inline PFN_vkQueueSubmit2 submit2;
    static inline PFN_vkDeviceWaitIdle wait_idle;
    static inline VkResult result;
    static inline int refusals;
    static inline int submits;
    static inline int waits;

    static bool Refuses() {
        ++submits;
        return refusals != 0 && refusals-- != 0;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL Submit(VkQueue queue, u32 count,
                                                 const VkSubmitInfo* infos, VkFence fence) {
        return Refuses() ? result : submit(queue, count, infos, fence);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL Submit2(VkQueue queue, u32 count,
                                                  const VkSubmitInfo2* infos, VkFence fence) {
        return Refuses() ? result : submit2(queue, count, infos, fence);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL WaitIdle(VkDevice device) {
        ++waits;
        return wait_idle(device);
    }

    static void Install(Vulkan::vk::DeviceDispatch& dld, VkResult result_, int refusals_) {
        submit = dld.vkQueueSubmit;
        submit2 = dld.vkQueueSubmit2;
        wait_idle = dld.vkDeviceWaitIdle;
        dld.vkQueueSubmit = Submit;
        if (submit2) {
            dld.vkQueueSubmit2 = Submit2;
        }
        dld.vkDeviceWaitIdle = WaitIdle;
        result = result_;
        refusals = refusals_;
        submits = 0;
        waits = 0;
    }

    static void Remove(Vulkan::vk::DeviceDispatch& dld) {
        dld.vkQueueSubmit = submit;
        dld.vkQueueSubmit2 = submit2;
        dld.vkDeviceWaitIdle = wait_idle;
    }
};

Vulkan::vk::DeviceDispatch& Dispatch(const VideoCore::Tests::VulkanTestDevice& test) {
    return const_cast<Vulkan::vk::DeviceDispatch&>(test.device->GetDispatchLoader());
}

} // Anonymous namespace

TEST_CASE("A submit refused for memory is tried again once the GPU is idle",
          "[video_core][vulkan][refused_submit]") {
    VideoCore::Tests::VulkanTestDevice test;
    auto& dld = Dispatch(test);
    for (const VkResult result : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY}) {
        CAPTURE(result);
        Vulkan::StateTracker tracker;
        Vulkan::Scheduler scheduler{*test.device, tracker};
        const auto event = test.device->GetLogical().CreateEvent();
        Driver::Install(dld, result, 1);
        SCOPE_EXIT {
            Driver::Remove(dld);
        };
        scheduler.RequestOutsideRenderPassOperationContext();
        scheduler.Record([&event](Vulkan::vk::CommandBuffer cmdbuf) {
            cmdbuf.SetEvent(*event, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        });
        scheduler.Finish();
        CHECK(Driver::submits == 2);
        CHECK(Driver::waits == 1);
        // The work of the refused submit ran.
        CHECK(event.GetStatus() == VK_EVENT_SET);
    }
}

#if defined(__linux__) && defined(__GLIBC__)

// Ends the process, so the test below runs it in one of its own.
TEST_CASE("A refused submit ends this process", "[.refused_submit_child]") {
    const char* const directory = std::getenv("LICHII_TEST_REFUSED_SUBMIT");
    const char* const result = std::getenv("LICHII_TEST_REFUSED_RESULT");
    REQUIRE(directory != nullptr);
    REQUIRE(result != nullptr);
    Common::CrashRecord::SetContext("context");
    Common::CrashRecord::Enable(directory);
    VideoCore::Tests::VulkanTestDevice test;
    Vulkan::StateTracker tracker;
    Vulkan::Scheduler scheduler{*test.device, tracker};
    VideoCore::g_show_closing_message = [](const char* message) {
        std::ofstream{std::filesystem::path{std::getenv("LICHII_TEST_REFUSED_SUBMIT")} /
                      "message"}
            << message;
    };
    Driver::Install(Dispatch(test), static_cast<VkResult>(std::atoi(result)), -1);
    scheduler.Finish();
    FAIL("The refused submit was ignored");
}

TEST_CASE("A submit that stays refused closes Lichii with the driver's error",
          "[video_core][vulkan][refused_submit]") {
    {
        VideoCore::Tests::VulkanTestDevice available;
    }
    const auto read = [](const std::filesystem::path& path) {
        std::ifstream file{path, std::ios::binary};
        return std::string{std::istreambuf_iterator<char>{file}, {}};
    };
    struct Case {
        VkResult result;
        const char* kind;
        const char* name;
        const char* code;
    };
    for (const auto& [result, kind, name, code] :
         {Case{VK_ERROR_UNKNOWN, "crash", "VK_ERROR_UNKNOWN", "vk_error_unknown"},
          Case{VK_ERROR_OUT_OF_DEVICE_MEMORY, "out_of_memory", "VK_ERROR_OUT_OF_DEVICE_MEMORY",
               "vk_error_out_of_device_memory"}}) {
        const Tests::TempDir directory{"lichii-refused-submit"};
        const auto program = std::filesystem::read_symlink("/proc/self/exe");
        const int status = std::system(
            fmt::format("LICHII_TEST_REFUSED_SUBMIT=\"{}\" LICHII_TEST_REFUSED_RESULT={} \"{}\" "
                        "\"[.refused_submit_child]\" > /dev/null 2>&1",
                        directory.Path().string(), static_cast<int>(result), program.string())
                .c_str());
        std::string record;
        for (const auto& item : std::filesystem::directory_iterator{directory.Path()}) {
            if (item.path().extension() == ".txt") {
                record = read(item.path());
            }
        }
        INFO(record);
        REQUIRE(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == EXIT_FAILURE);
        CHECK(record.find(fmt::format("\nkind {}\n", kind)) != std::string::npos);
        CHECK(record.find(fmt::format("\ncode {}\n", code)) != std::string::npos);
        CHECK(record.find("\nwhere vk_scheduler.cpp\n") != std::string::npos);
        CHECK(record.ends_with("\nend\n"));
        CHECK(read(directory.Path() / "message").find(name) != std::string::npos);
    }
}

#endif
