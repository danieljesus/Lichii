// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>

#include "video_core/renderer_vulkan/present/optical_flow_frame_gen.h"
#include "video_core/renderer_vulkan/present/optical_flow_frame_gen_classic.h"

namespace Vulkan {

/// The optical flow estimator frame generation uses: the coarse-to-fine one, or, for the
/// "classic" frame generation type, the one before it.
class OpticalFlowEstimator {
public:
    explicit OpticalFlowEstimator(const Device& device, MemoryAllocator& memory_allocator,
                                  VkExtent2D extent, VkFormat format, bool classic) {
        if (classic) {
            m_classic.emplace(device, memory_allocator, extent, format);
        } else {
            m_current.emplace(device, memory_allocator, extent, format);
        }
    }

    void Process(const Device& device, Scheduler& scheduler, VkImage current_frame,
                 VkImageView current_view, u64 frame_count) {
        if (m_classic) {
            m_classic->Process(device, scheduler, current_frame, current_view, frame_count);
        } else {
            m_current->Process(device, scheduler, current_frame, current_view, frame_count);
        }
    }

    void Generate(const Device& device, Scheduler& scheduler, VkImage destination,
                  VkImageView destination_storage_view, float blend_factor, float flow_scale) {
        if (m_classic) {
            m_classic->Generate(device, scheduler, destination, destination_storage_view,
                                blend_factor, flow_scale);
        } else {
            m_current->Generate(device, scheduler, destination, destination_storage_view,
                                blend_factor, flow_scale);
        }
    }

    [[nodiscard]] bool IsReady() const {
        return m_classic ? m_classic->IsReady() : m_current->IsReady();
    }

private:
    std::optional<OpticalFlowFrameGen> m_current;
    std::optional<OpticalFlowFrameGenClassic> m_classic;
};

} // namespace Vulkan
