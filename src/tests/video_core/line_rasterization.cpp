// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstddef>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/renderer_vulkan/line_rasterization.h"
#include "video_core/renderer_vulkan/maxwell_to_vk.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"

// Last: on Linux it brings in Xlib, whose macros break the headers above.
#include "tests/video_core/vulkan_test_device.h"

using Vulkan::ChooseLineRasterization;
using Vulkan::LineRasterizationSupport;

TEST_CASE("Line rasterization asks only for what the device advertises",
          "[video_core][vulkan][line_rasterization]") {
    for (u32 bits = 0; bits < 32; ++bits) {
        const LineRasterizationSupport support{
            .rectangular = (bits & 1) != 0,
            .smooth = (bits & 2) != 0,
            .stippled_rectangular = (bits & 4) != 0,
            .stippled_smooth = (bits & 8) != 0,
            .strict_lines = (bits & 16) != 0,
        };
        for (const bool smooth : {false, true}) {
            for (const bool stipple : {false, true}) {
                INFO("features " << bits << " smooth " << smooth << " stipple " << stipple);
                const auto line = ChooseLineRasterization(support, smooth, stipple);
                bool may_stipple{};
                switch (line.mode) {
                case VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT:
                    CHECK(support.smooth);
                    CHECK(smooth);
                    may_stipple = support.stippled_smooth;
                    break;
                case VK_LINE_RASTERIZATION_MODE_RECTANGULAR_EXT:
                    CHECK(support.rectangular);
                    CHECK_FALSE((smooth && support.smooth));
                    may_stipple = support.stippled_rectangular;
                    break;
                default:
                    CHECK(line.mode == VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT);
                    CHECK_FALSE(support.rectangular);
                    CHECK_FALSE((smooth && support.smooth));
                    may_stipple = support.stippled_rectangular && support.strict_lines;
                    break;
                }
                CHECK(line.stipple == (stipple && may_stipple));
            }
        }
    }
}

TEST_CASE("Line stippling is a dynamic state only where smooth lines can be stippled too",
          "[video_core][vulkan][line_rasterization]") {
    using Vulkan::AllowsDynamicLineStipple;
    const LineRasterizationSupport all{
        .rectangular = true,
        .smooth = true,
        .stippled_rectangular = true,
        .stippled_smooth = true,
        .strict_lines = true,
    };
    CHECK(AllowsDynamicLineStipple(all));
    auto support = all;
    support.stippled_smooth = false;
    CHECK_FALSE(AllowsDynamicLineStipple(support));
    support.smooth = false;
    CHECK(AllowsDynamicLineStipple(support));
    support.stippled_rectangular = false;
    CHECK_FALSE(AllowsDynamicLineStipple(support));
}

TEST_CASE("Alpha to coverage, alpha to one and sample shading each rule out smooth lines",
          "[video_core][vulkan][line_rasterization]") {
    using Vulkan::AllowsSmoothLines;
    CHECK(AllowsSmoothLines(false, false, false));
    for (u32 on = 1; on < 8; ++on) {
        INFO("states on " << on);
        CHECK_FALSE(AllowsSmoothLines((on & 1) != 0, (on & 2) != 0, (on & 4) != 0));
    }
}

namespace {
// What smooth lines depend on in a pipeline.
struct AlphaPipeline {
    bool SupportsAlphaToCoverage() const {
        return coverage;
    }
    bool SupportsAlphaToOne() const {
        return one;
    }
    bool UsesSampleShading() const {
        return sample_shading;
    }
    bool coverage;
    bool one;
    bool sample_shading;
};
} // Anonymous namespace

TEST_CASE("Alpha states a pipeline turns off don't rule out smooth lines",
          "[video_core][vulkan][line_rasterization]") {
    using Vulkan::PipelineAllowsSmoothLines;
    for (u32 bits = 0; bits < 32; ++bits) {
        const bool coverage = (bits & 1) != 0;
        const bool one = (bits & 2) != 0;
        const AlphaPipeline pipeline{(bits & 4) != 0, (bits & 8) != 0, (bits & 16) != 0};
        INFO("asked: coverage " << coverage << ", one " << one << "; pipeline: coverage "
                                << pipeline.coverage << ", one " << pipeline.one
                                << ", sample shading " << pipeline.sample_shading);
        const bool on = (coverage && pipeline.coverage) || (one && pipeline.one);
        CHECK(PipelineAllowsSmoothLines(&pipeline, coverage, one) ==
              (!on && !pipeline.sample_shading));
        // None bound: what the draw asks for counts.
        const AlphaPipeline* const none = nullptr;
        CHECK(PipelineAllowsSmoothLines(none, coverage, one) == (!coverage && !one));
    }
}

TEST_CASE("The sample shading setting gives way only to a pipeline's own smooth lines",
          "[video_core][vulkan][line_rasterization]") {
    using Vulkan::LineSampleShading;
    const Vulkan::LineRasterization smooth{VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT,
                                           false};
    CHECK(LineSampleShading(50, true, smooth) == 0);
    CHECK(LineSampleShading(0, true, smooth) == 0);
    // Without line state the mode is not the pipeline's
    CHECK(LineSampleShading(50, false, smooth) == 50);
    for (const VkLineRasterizationModeEXT mode :
         {VK_LINE_RASTERIZATION_MODE_RECTANGULAR_EXT, VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT}) {
        CHECK(LineSampleShading(50, true, {mode, false}) == 50);
        CHECK(LineSampleShading(50, true, {mode, true}) == 50);
    }
}

TEST_CASE("Both a shader that reads the coverage and smooth lines turn sample shading off",
          "[video_core][vulkan][line_rasterization]") {
    using Vulkan::SampleShadingPercent;
    const Vulkan::LineRasterization smooth{VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT,
                                           false};
    const Vulkan::LineRasterization rectangular{VK_LINE_RASTERIZATION_MODE_RECTANGULAR_EXT, false};
    const Shader::Info other{}; // As with no fragment shader
    Shader::Info coverage{};
    coverage.uses_sample_mask = true;
    CHECK(SampleShadingPercent(other, 50, true, rectangular) == 50);
    CHECK(SampleShadingPercent(other, 50, false, smooth) == 50);
    CHECK(SampleShadingPercent(other, 50, true, smooth) == 0);
    CHECK(SampleShadingPercent(coverage, 50, true, rectangular) == 0);
    CHECK(SampleShadingPercent(coverage, 50, false, smooth) == 0);
    CHECK(SampleShadingPercent(coverage, 50, true, smooth) == 0);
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

TEST_CASE("Line state follows the input assembly topology, which tessellation makes a patch list",
          "[video_core][vulkan][line_rasterization]") {
    // The decision alone, on this machine's device; no pipeline is made here.
    VideoCore::Tests::VulkanTestDevice test;
    const Vulkan::Device& device{*test.device};
    const bool extension{device.IsExtLineRasterizationSupported()};
    using Regs = Tegra::Engines::Maxwell3D::Regs;
    using Topology = Regs::PrimitiveTopology;
    // Vertex and fragment stages, and a tessellation control or evaluation stage when asked
    const Shader::Info info{};
    const auto line_state = [&](Topology topology, std::optional<size_t> tessellation_stage) {
        std::array<const Shader::Info*, Regs::MaxShaderStage> infos{};
        infos[0] = &info;
        infos[4] = &info;
        if (tessellation_stage) {
            infos[*tessellation_stage] = &info;
        }
        const VkPrimitiveTopology input_assembly = Vulkan::MaxwellToVK::PipelineTopology(
            device, topology, Vulkan::GraphicsPipeline::HasTessellation(infos));
        return Vulkan::GraphicsPipeline::LineStateFor(device, input_assembly, nullptr);
    };
    CAPTURE(extension);
    CHECK(line_state(Topology::Lines, std::nullopt) == extension);
    CHECK(line_state(Topology::LineStrip, std::nullopt) == extension);
    for (const size_t stage : {size_t{1}, size_t{2}}) {
        INFO("tessellation stage " << stage);
        CHECK_FALSE(line_state(Topology::Lines, stage));
        CHECK_FALSE(line_state(Topology::LineStrip, stage));
        CHECK_FALSE(line_state(Topology::Patches, stage));
    }
    // A geometry stage doesn't change the input assembly topology
    CHECK(line_state(Topology::Lines, size_t{3}) == extension);
    CHECK_FALSE(line_state(Topology::Triangles, std::nullopt));
    CHECK_FALSE(line_state(Topology::Patches, std::nullopt));
}

TEST_CASE("Line state for an emulated mesh follows its primitives, not the draw topology",
          "[video_core][vulkan][line_rasterization]") {
    // A mesh pipeline drawn through the compute emulation draws with the emulation's input
    // assembly, a point, line or triangle list from its primitives' vertex count, whatever the
    // key's topology. The decision alone; no pipeline is made here.
    VideoCore::Tests::VulkanTestDevice test;
    const Vulkan::Device& device{*test.device};
    const bool extension{device.IsExtLineRasterizationSupported()};
    using Regs = Tegra::Engines::Maxwell3D::Regs;
    using Topology = Regs::PrimitiveTopology;
    const auto line_state = [&](Topology topology, u32 primitive_vertices) {
        Vulkan::MeshEmulationSetup mesh_emulation{};
        mesh_emulation.primitive_vertices = primitive_vertices;
        return Vulkan::GraphicsPipeline::LineStateFor(
            device, Vulkan::MaxwellToVK::PrimitiveTopology(device, topology), &mesh_emulation);
    };
    CAPTURE(extension);
    for (const Topology topology : {Topology::Points, Topology::Lines, Topology::Triangles}) {
        INFO("key topology " << static_cast<u32>(topology));
        CHECK(line_state(topology, 2) == extension);
        CHECK_FALSE(line_state(topology, 1));
        CHECK_FALSE(line_state(topology, 3));
    }
    CHECK(Vulkan::EmulatedMeshTopology(1) == VK_PRIMITIVE_TOPOLOGY_POINT_LIST);
    CHECK(Vulkan::EmulatedMeshTopology(2) == VK_PRIMITIVE_TOPOLOGY_LINE_LIST);
    CHECK(Vulkan::EmulatedMeshTopology(3) == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
}
