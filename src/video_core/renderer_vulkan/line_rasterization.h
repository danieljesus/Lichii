// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// vulkan_core.h only: video_core/vulkan_common/vulkan.h pulls in Xlib on Linux, whose
// `#define Success 0` breaks headers included after this one.
#include <vulkan/vulkan_core.h>

namespace Vulkan {

/// What the device advertises of VK_EXT_line_rasterization, and strictLines, which the default
/// mode's stippling needs.
struct LineRasterizationSupport {
    bool rectangular{};
    bool smooth{};
    bool stippled_rectangular{};
    bool stippled_smooth{};
    bool strict_lines{};
};

/// A line rasterization mode and whether lines are stippled with it.
struct LineRasterization {
    VkLineRasterizationModeEXT mode;
    bool stipple;
};

/// The line rasterization of a pipeline that asks for `smooth` lines and `stipple`, using only what
/// `support` advertises: smooth lines when asked for, otherwise rectangular ones, otherwise the
/// default mode, which needs no feature (MoltenVK has the extension without rectangularLines).
[[nodiscard]] constexpr LineRasterization ChooseLineRasterization(
    const LineRasterizationSupport& support, bool smooth, bool stipple) {
    if (smooth && support.smooth) {
        return {VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT,
                stipple && support.stippled_smooth};
    }
    if (support.rectangular) {
        return {VK_LINE_RASTERIZATION_MODE_RECTANGULAR_EXT,
                stipple && support.stippled_rectangular};
    }
    return {VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT,
            stipple && support.stippled_rectangular && support.strict_lines};
}

/// Whether stippling can be a dynamic state, which is set without regard to the line mode: both
/// smooth and other lines must allow it.
[[nodiscard]] constexpr bool AllowsDynamicLineStipple(const LineRasterizationSupport& support) {
    return ChooseLineRasterization(support, false, true).stipple &&
           ChooseLineRasterization(support, true, true).stipple;
}

/// Whether the multisample state allows smooth lines, which need alpha-to-coverage, alpha-to-one
/// and sample shading off: when a pipeline is made with them
/// (VUID-VkGraphicsPipelineCreateInfo-lineRasterizationMode-02766), and in a draw whose line mode
/// is dynamic (VUID-vkCmdDraw-None-10608). The draw's rule is for what is rasterized as lines,
/// which includes triangles with the line polygon mode.
[[nodiscard]] constexpr bool AllowsSmoothLines(bool alpha_to_coverage, bool alpha_to_one,
                                               bool sample_shading) {
    return !alpha_to_coverage && !alpha_to_one && !sample_shading;
}

/// AllowsSmoothLines for a draw with `pipeline` that asks for these alpha states. They are off in a
/// pipeline whose fragment shader doesn't write color 0 (SupportsAlphaToCoverage,
/// SupportsAlphaToOne), so there they don't count. With no pipeline (null) they do.
template <typename Pipeline>
[[nodiscard]] constexpr bool PipelineAllowsSmoothLines(const Pipeline* pipeline,
                                                       bool alpha_to_coverage, bool alpha_to_one) {
    if (pipeline == nullptr) {
        return AllowsSmoothLines(alpha_to_coverage, alpha_to_one, false);
    }
    return AllowsSmoothLines(alpha_to_coverage && pipeline->SupportsAlphaToCoverage(),
                             alpha_to_one && pipeline->SupportsAlphaToOne(),
                             pipeline->UsesSampleShading());
}

/// The sample shading percentage of a pipeline: `setting`, or none if its line state makes its
/// lines smooth. Those are what the game asks for, the setting is extra quality.
[[nodiscard]] constexpr unsigned LineSampleShading(unsigned setting, bool line_state,
                                                   const LineRasterization& line) {
    const bool smooth = line.mode == VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT;
    return line_state && smooth ? 0 : setting;
}

/// Whether `topology` draws lines.
[[nodiscard]] constexpr bool IsLineTopology(VkPrimitiveTopology topology) {
    return topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST ||
           topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
}

/// The input assembly topology of a pipeline made for the draw topology `topology`: tessellation
/// stages take a patch list, and a patch list without them is drawn as points.
[[nodiscard]] constexpr VkPrimitiveTopology PipelineInputAssemblyTopology(
    VkPrimitiveTopology topology, bool tessellation) {
    if (topology == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST) {
        return tessellation ? topology : VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    }
    return tessellation ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : topology;
}

/// The input assembly topology of a mesh pipeline drawn through the compute emulation, whose
/// primitives have `primitive_vertices` vertices: 1 points, 2 lines, otherwise triangles.
[[nodiscard]] constexpr VkPrimitiveTopology EmulatedMeshTopology(unsigned primitive_vertices) {
    return primitive_vertices == 1   ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
           : primitive_vertices == 2 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                     : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

} // namespace Vulkan
