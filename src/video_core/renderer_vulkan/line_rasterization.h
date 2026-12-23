// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// vulkan_core.h only: video_core/vulkan_common/vulkan.h pulls in Xlib on Linux, whose
// `#define Success 0` breaks headers included after this one.
#include <vulkan/vulkan_core.h>

namespace Vulkan {

/// What the device advertises of VK_EXT_line_rasterization (and strictLines, which the default
/// mode's stippling needs).
struct LineRasterizationSupport {
    bool extension{};
    bool rectangular{};
    bool smooth{};
    bool stippled_rectangular{};
    bool stippled_smooth{};
    bool strict_lines{};
};

/// A line rasterization mode and whether stippling is on with it.
struct LineRasterization {
    VkLineRasterizationModeEXT mode;
    bool stipple;
};

/// Whether the multisample state allows smooth lines, which need alpha-to-coverage, alpha-to-one
/// and sample shading off (VUID-VkGraphicsPipelineCreateInfo-lineRasterizationMode-02766).
[[nodiscard]] constexpr bool AllowsSmoothLines(bool alpha_to_coverage, bool alpha_to_one,
                                               bool sample_shading) {
    return !alpha_to_coverage && !alpha_to_one && !sample_shading;
}

/// The alpha states that are on for a draw.
struct AlphaStates {
    bool to_coverage{};
    bool to_one{};

    bool operator==(const AlphaStates&) const = default;
};

/// The alpha states of a draw with `pipeline` that asks for these. They are off in a pipeline whose
/// fragment shader doesn't write color 0, and with no pipeline (null).
template <typename Pipeline>
[[nodiscard]] constexpr AlphaStates PipelineAlphaStates(const Pipeline* pipeline,
                                                        bool alpha_to_coverage, bool alpha_to_one) {
    return {
        .to_coverage = alpha_to_coverage && pipeline != nullptr &&
                       pipeline->SupportsAlphaToCoverage(),
        .to_one = alpha_to_one && pipeline != nullptr && pipeline->SupportsAlphaToOne(),
    };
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

/// The line rasterization for a draw that asks for `smooth` (anti-aliased) lines and `stipple`,
/// using only what `support` advertises: smooth lines when asked for, supported and allowed by the
/// multisample state (`smooth_allowed`, AllowsSmoothLines), otherwise rectangular, otherwise the
/// default mode, which needs no feature.
///
/// Bresenham lines are never chosen. They need the same multisample state as smooth lines, and
/// they rasterize differently from the default mode.
///
/// Stippling is kept only where the chosen mode's stippled feature is advertised, as the line
/// state's valid usage requires: the default mode stipples only with stippledRectangularLines and
/// strict lines. Smooth lines that can't be stippled stay smooth and lose the stipple, so the mode
/// doesn't depend on the stipple.
[[nodiscard]] constexpr LineRasterization ChooseLineRasterization(
    const LineRasterizationSupport& support, bool smooth, bool smooth_allowed, bool stipple) {
    if (!support.extension) {
        return {VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT, false};
    }
    if (smooth && smooth_allowed && support.smooth) {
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

/// Whether a pipeline with `input_assembly_topology` chains its line rasterization state
/// (VkPipelineRasterizationLineStateCreateInfoEXT). That state is the only place a pipeline's line
/// stipple factor and pattern come from (VK_DYNAMIC_STATE_LINE_STIPPLE_EXT is never dynamic), so
/// a pipeline without it never stipples.
[[nodiscard]] constexpr bool ChainsLineState(const LineRasterizationSupport& support,
                                             VkPrimitiveTopology input_assembly_topology) {
    return support.extension && IsLineTopology(input_assembly_topology);
}

/// The dynamic line rasterization for a draw with the bound `pipeline` (null when none is). The
/// mode is ChooseLineRasterization's. Only a pipeline with line rasterization state
/// (`HasLineState`, ChainsLineState) may stipple: without it there is no stipple factor or pattern.
/// This follows the pipeline, not the draw: a line draw with tessellation stages has a patch list
/// pipeline, and polygon mode LINE triangles have no line state either.
template <typename Pipeline>
[[nodiscard]] constexpr LineRasterization ChooseLineRasterizationForPipeline(
    const LineRasterizationSupport& support, bool smooth, bool smooth_allowed, bool stipple,
    const Pipeline* pipeline) {
    return ChooseLineRasterization(support, smooth, smooth_allowed,
                                   stipple && pipeline != nullptr && pipeline->HasLineState());
}

/// The line rasterization support of `device`.
template <typename DeviceType>
[[nodiscard]] LineRasterizationSupport GetLineRasterizationSupport(const DeviceType& device) {
    const bool extension = device.IsExtLineRasterizationSupported();
    return {
        .extension = extension,
        .rectangular = extension && device.SupportsRectangularLines(),
        .smooth = extension && device.SupportsSmoothLines(),
        .stippled_rectangular = extension && device.SupportsStippledRectangularLines(),
        .stippled_smooth = extension && device.SupportsStippledSmoothLines(),
        .strict_lines = device.IsStrictLines(),
    };
}

} // namespace Vulkan
