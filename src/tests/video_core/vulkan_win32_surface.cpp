// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "video_core/vulkan_common/vulkan_surface.h"

namespace {

VKAPI_ATTR VkResult VKAPI_CALL CaptureSurface(VkInstance instance,
                                              const VkWin32SurfaceCreateInfoKHR* info,
                                              const VkAllocationCallbacks*, VkSurfaceKHR* surface) {
    *reinterpret_cast<VkWin32SurfaceCreateInfoKHR*>(instance) = *info;
    *surface = reinterpret_cast<VkSurfaceKHR>(info->hwnd);
    return VK_SUCCESS;
}

} // namespace

TEST_CASE("Win32 Vulkan surfaces identify the window and its instance", "[vulkan_surface]") {
    const HINSTANCE module = GetModuleHandleW(nullptr);
    REQUIRE(module != nullptr);
    const HWND parent = CreateWindowExW(0, L"STATIC", L"", WS_OVERLAPPEDWINDOW, 0, 0, 640, 360,
                                        nullptr, nullptr, module, nullptr);
    REQUIRE(parent != nullptr);
    SCOPE_EXIT {
        DestroyWindow(parent);
    };

    Vulkan::vk::InstanceDispatch dispatch{};
    dispatch.vkGetInstanceProcAddr = [](VkInstance, const char* name) -> PFN_vkVoidFunction {
        return std::string_view{name} == "vkCreateWin32SurfaceKHR"
                   ? reinterpret_cast<PFN_vkVoidFunction>(CaptureSurface)
                   : nullptr;
    };
    dispatch.vkDestroyInstance = [](VkInstance, const VkAllocationCallbacks*) {};
    dispatch.vkDestroySurfaceKHR = [](VkInstance, VkSurfaceKHR, const VkAllocationCallbacks*) {};
    const auto check_surface = [&](HWND window) {
        VkWin32SurfaceCreateInfoKHR captured{};
        const Vulkan::vk::Instance instance{reinterpret_cast<VkInstance>(&captured), dispatch};
        const Core::Frontend::EmuWindow::WindowSystemInfo info{
            .type = Core::Frontend::WindowSystemType::Windows,
            .render_surface = window,
        };
        const auto surface = Vulkan::CreateSurface(instance, info);
        CHECK(captured.hwnd == window);
        CHECK(captured.hinstance == module);
    };
    check_surface(parent);
    for (int boot = 0; boot < 2; ++boot) {
        const HWND child = CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 0, 0, 640, 360, parent,
                                           nullptr, module, nullptr);
        REQUIRE(child != nullptr);
        SCOPE_EXIT {
            DestroyWindow(child);
        };
        check_surface(child);
    }
}
