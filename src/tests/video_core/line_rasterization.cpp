// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/renderer_vulkan/line_rasterization.h"

namespace {

using Vulkan::ChooseLineRasterization;
using Vulkan::GetLineRasterizationSupport;
using Vulkan::LineRasterization;
using Vulkan::LineRasterizationSupport;

LineRasterizationSupport FromBits(u32 bits) {
    return {
        .extension = (bits & 1) != 0,
        .rectangular = (bits & 2) != 0,
        .smooth = (bits & 4) != 0,
        .stippled_rectangular = (bits & 8) != 0,
        .stippled_smooth = (bits & 16) != 0,
        .strict_lines = (bits & 32) != 0,
    };
}

// Whether `mode` may be used on a device with `support`.
bool ModeAllowed(const LineRasterizationSupport& support, VkLineRasterizationModeEXT mode) {
    switch (mode) {
    case VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT:
        return true;
    case VK_LINE_RASTERIZATION_MODE_RECTANGULAR_EXT:
        return support.rectangular;
    case VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT:
        return support.smooth;
    default:
        return false;
    }
}

// Whether `mode` may stipple on a device with `support`.
bool StippleAllowed(const LineRasterizationSupport& support, VkLineRasterizationModeEXT mode) {
    switch (mode) {
    case VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT:
        return support.stippled_rectangular && support.strict_lines;
    case VK_LINE_RASTERIZATION_MODE_RECTANGULAR_EXT:
        return support.stippled_rectangular;
    case VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT:
        return support.stippled_smooth;
    default:
        return false;
    }
}

// A device whose line queries answer from the bits of `answers`, one bit per query.
struct FakeLineDevice {
    u32 answers;

    bool IsExtLineRasterizationSupported() const {
        return (answers & 1) != 0;
    }
    bool SupportsRectangularLines() const {
        return (answers & 2) != 0;
    }
    bool SupportsSmoothLines() const {
        return (answers & 4) != 0;
    }
    bool SupportsStippledRectangularLines() const {
        return (answers & 8) != 0;
    }
    bool SupportsStippledSmoothLines() const {
        return (answers & 16) != 0;
    }
    bool IsStrictLines() const {
        return (answers & 32) != 0;
    }
};

} // Anonymous namespace

TEST_CASE("Line rasterization uses only advertised modes and stippling, for every feature set",
          "[video_core][vulkan][line_rasterization]") {
    for (u32 bits = 0; bits < 64; ++bits) {
        const LineRasterizationSupport support = FromBits(bits);
        for (const bool smooth : {false, true}) {
            for (const bool stipple : {false, true}) {
                INFO("features " << bits << " smooth " << smooth << " stipple " << stipple);
                const LineRasterization line = ChooseLineRasterization(support, smooth, stipple);
                if (!support.extension) {
                    CHECK(line.mode == VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT);
                    CHECK_FALSE(line.stipple);
                    continue;
                }
                CHECK(ModeAllowed(support, line.mode));
                // Stippling only when asked for, and then whenever the chosen mode allows it.
                CHECK(line.stipple == (stipple && StippleAllowed(support, line.mode)));
                // Smooth lines exactly when asked for and supported, whatever the stipple;
                // otherwise rectangular before the default mode. Never Bresenham.
                const bool want_smooth = smooth && support.smooth;
                const VkLineRasterizationModeEXT expected =
                    want_smooth           ? VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT
                    : support.rectangular ? VK_LINE_RASTERIZATION_MODE_RECTANGULAR_EXT
                                          : VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT;
                CHECK(line.mode == expected);
            }
        }
    }
}

TEST_CASE("Smooth stippled lines need stippledSmoothLines and stay smooth without it",
          "[video_core][vulkan][line_rasterization]") {
    // A device with every rectangular feature and smooth lines, but no smooth stippling.
    const LineRasterizationSupport support{
        .extension = true,
        .rectangular = true,
        .smooth = true,
        .stippled_rectangular = true,
        .strict_lines = true,
    };
    const LineRasterization smooth = ChooseLineRasterization(support, true, true);
    CHECK(smooth.mode == VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT);
    CHECK_FALSE(smooth.stipple);
    const LineRasterization rectangular = ChooseLineRasterization(support, false, true);
    CHECK(rectangular.mode == VK_LINE_RASTERIZATION_MODE_RECTANGULAR_EXT);
    CHECK(rectangular.stipple);
}

TEST_CASE("A device without rectangularLines gets the default mode",
          "[video_core][vulkan][line_rasterization]") {
    // As MoltenVK on Apple GPUs advertises the extension: no rectangular, smooth or stippled lines
    // (it does have Bresenham lines, which are never chosen), and no strict lines.
    const LineRasterizationSupport extension_only{.extension = true};
    for (const bool smooth : {false, true}) {
        for (const bool stipple : {false, true}) {
            const LineRasterization line = ChooseLineRasterization(extension_only, smooth, stipple);
            CHECK(line.mode == VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT);
            CHECK_FALSE(line.stipple);
        }
    }
    // The default mode stipples with stippledRectangularLines and strict lines only.
    const LineRasterizationSupport strict{
        .extension = true, .stippled_rectangular = true, .strict_lines = true};
    CHECK(ChooseLineRasterization(strict, false, true).stipple);
}

TEST_CASE("Line rasterization support reads each feature from its own query",
          "[video_core][vulkan][line_rasterization]") {
    for (u32 answers = 0; answers < 64; ++answers) {
        INFO("answers " << answers);
        const LineRasterizationSupport support =
            GetLineRasterizationSupport(FakeLineDevice{answers});
        const bool extension = (answers & 1) != 0;
        CHECK(support.extension == extension);
        // Line features count only with the extension; strict lines are a core limit.
        CHECK(support.rectangular == (extension && (answers & 2) != 0));
        CHECK(support.smooth == (extension && (answers & 4) != 0));
        CHECK(support.stippled_rectangular == (extension && (answers & 8) != 0));
        CHECK(support.stippled_smooth == (extension && (answers & 16) != 0));
        CHECK(support.strict_lines == ((answers & 32) != 0));
    }
}

TEST_CASE("Only line lists and strips are line topologies",
          "[video_core][vulkan][line_rasterization]") {
    CHECK(Vulkan::IsLineTopology(VK_PRIMITIVE_TOPOLOGY_LINE_LIST));
    CHECK(Vulkan::IsLineTopology(VK_PRIMITIVE_TOPOLOGY_LINE_STRIP));
    for (const VkPrimitiveTopology topology :
         {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
          VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN,
          VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY,
          VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY, VK_PRIMITIVE_TOPOLOGY_PATCH_LIST}) {
        CHECK_FALSE(Vulkan::IsLineTopology(topology));
    }
}
