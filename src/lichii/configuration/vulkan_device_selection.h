// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"
#include "common/settings_enums.h"

namespace ConfigurationShared {

constexpr int VulkanDeviceComboIndex(u32 saved_device, int count) {
    if (count == 0) {
        return -1;
    }
    return saved_device < static_cast<u32>(count) ? static_cast<int>(saved_device) : 0;
}

/// Applies the Vulkan device combo selection when saving graphics settings.
/// Keeps the stored device untouched when the device list is empty (selected_index < 0).
template <typename DeviceSetting>
void ApplyVulkanDeviceSelection(DeviceSetting& vulkan_device, bool configuring_global,
                                bool apply_backend_selection, Settings::RendererBackend backend,
                                int selected_index) {
    const bool had_per_game_override = !vulkan_device.UsingGlobal();
    vulkan_device.SetGlobal(true);
    if (!apply_backend_selection || backend != Settings::RendererBackend::Vulkan) {
        return;
    }
    if (selected_index >= 0) {
        vulkan_device.SetGlobal(configuring_global);
        vulkan_device.SetValue(static_cast<u32>(selected_index));
    } else if (!configuring_global && had_per_game_override) {
        vulkan_device.SetGlobal(false);
    }
}

} // namespace ConfigurationShared
