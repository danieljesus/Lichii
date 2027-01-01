// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2024 Torzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>

#include "common/settings_enums.h"
#include "video_core/renderer_vulkan/present/window_adapt_pass.h"

namespace Vulkan {

class MemoryAllocator;

/// Remembers a scaling filter whose pipeline the driver refused, so the present path keeps using
/// Bilinear for it until the player selects another filter.
class ScalingFilterFallback final {
public:
    /// The filter to use for `requested`: Bilinear when it was refused, else `requested`.
    [[nodiscard]] Settings::ScalingFilter Resolve(Settings::ScalingFilter requested);
    /// Records that `filter` could not be created with `result` (never VK_ERROR_DEVICE_LOST) and
    /// logs it once.
    void Refuse(Settings::ScalingFilter filter, VkResult result);
    [[nodiscard]] bool Refused() const noexcept {
        return refused.has_value();
    }

private:
    std::optional<Settings::ScalingFilter> refused{};
};

/// Whether the window adapt pass for `filter` is built for the filter itself, rather than sharing
/// the Bilinear present pass.
[[nodiscard]] bool WindowAdaptUsesFilterPass(Settings::ScalingFilter filter);

std::unique_ptr<WindowAdaptPass> MakeNearestNeighbor(const Device& device, VkFormat frame_format);
std::unique_ptr<WindowAdaptPass> MakeBilinear(const Device& device, VkFormat frame_format);
/// Shows what FSR enlarged; draws a picture larger than its place in the window itself.
std::unique_ptr<WindowAdaptPass> MakeFsr(const Device& device, VkFormat frame_format);
std::unique_ptr<WindowAdaptPass> MakeBicubic(const Device& device, VkFormat frame_format, VkCubicFilterWeightsQCOM qcom_weights);
std::unique_ptr<WindowAdaptPass> MakeSpline1(const Device& device, VkFormat frame_format);
std::unique_ptr<WindowAdaptPass> MakeGaussian(const Device& device, VkFormat frame_format);
std::unique_ptr<WindowAdaptPass> MakeLanczos(const Device& device, VkFormat frame_format);
std::unique_ptr<WindowAdaptPass> MakeScaleForce(const Device& device, VkFormat frame_format);
std::unique_ptr<WindowAdaptPass> MakeArea(const Device& device, VkFormat frame_format);
std::unique_ptr<WindowAdaptPass> MakeMmpx(const Device& device, VkFormat frame_format);

/// Builds the window adapt pass for `filter`, falling back to Bilinear through `fallback` when the
/// driver refuses the filter's pipeline. Rethrows VK_ERROR_DEVICE_LOST and a refused Bilinear pass.
std::unique_ptr<WindowAdaptPass> MakeWindowAdaptPass(const Device& device, VkFormat frame_format,
                                                     Settings::ScalingFilter filter,
                                                     ScalingFilterFallback& fallback);

} // namespace Vulkan
