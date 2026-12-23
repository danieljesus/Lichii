// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstddef>
#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "common/common_types.h"
#include "video_core/renderer_vulkan/fixed_pipeline_state.h"
#include "video_core/renderer_vulkan/line_rasterization.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"

// Last: on Linux it brings in Xlib, whose macros break the headers above.
#include "tests/video_core/vulkan_test_device.h"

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
                const LineRasterization line =
                    ChooseLineRasterization(support, smooth, true, stipple);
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

TEST_CASE("Alpha to coverage, alpha to one and sample shading each rule out smooth lines",
          "[video_core][vulkan][line_rasterization]") {
    using Vulkan::AllowsSmoothLines;
    CHECK(AllowsSmoothLines(false, false, false));
    for (u32 on = 1; on < 8; ++on) {
        INFO("states on " << on);
        CHECK_FALSE(AllowsSmoothLines((on & 1) != 0, (on & 2) != 0, (on & 4) != 0));
    }
    // Then a draw that asks for smooth lines gets what one that doesn't would, stipple included.
    for (u32 bits = 0; bits < 64; ++bits) {
        const LineRasterizationSupport support = FromBits(bits);
        for (const bool stipple : {false, true}) {
            INFO("features " << bits << " stipple " << stipple);
            const LineRasterization ruled_out =
                ChooseLineRasterization(support, true, false, stipple);
            const LineRasterization plain = ChooseLineRasterization(support, false, true, stipple);
            CHECK(ruled_out.mode != VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT);
            CHECK(ruled_out.mode == plain.mode);
            CHECK(ruled_out.stipple == plain.stipple);
        }
    }
}

namespace {
// What the alpha states and smooth lines depend on in a pipeline.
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

TEST_CASE("The alpha states follow the pipeline though smooth lines stay ruled out",
          "[video_core][vulkan][line_rasterization]") {
    using Vulkan::AlphaStates;
    using Vulkan::PipelineAllowsSmoothLines;
    using Vulkan::PipelineAlphaStates;
    for (u32 bits = 0; bits < 16; ++bits) {
        const bool coverage = (bits & 1) != 0;
        const bool one = (bits & 2) != 0;
        const AlphaPipeline pipeline{(bits & 4) != 0, (bits & 8) != 0, false};
        INFO("asked: coverage " << coverage << ", one " << one << "; pipeline: coverage "
                                << pipeline.coverage << ", one " << pipeline.one);
        const AlphaStates states = PipelineAlphaStates(&pipeline, coverage, one);
        CHECK(states.to_coverage == (coverage && pipeline.coverage));
        CHECK(states.to_one == (one && pipeline.one));
        const AlphaPipeline* const none = nullptr;
        CHECK(PipelineAlphaStates(none, coverage, one) == AlphaStates{});
    }
    // With sample shading in both, only the alpha states tell a pipeline that writes color 0 from
    // one that doesn't.
    const AlphaPipeline writes{true, true, true};
    const AlphaPipeline skips{false, false, true};
    CHECK(PipelineAllowsSmoothLines(&writes, true, false) ==
          PipelineAllowsSmoothLines(&skips, true, false));
    CHECK(PipelineAlphaStates(&writes, true, false) != PipelineAlphaStates(&skips, true, false));
    CHECK(PipelineAlphaStates(&writes, false, true) != PipelineAlphaStates(&skips, false, true));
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
    const LineRasterization smooth = ChooseLineRasterization(support, true, true, true);
    CHECK(smooth.mode == VK_LINE_RASTERIZATION_MODE_RECTANGULAR_SMOOTH_EXT);
    CHECK_FALSE(smooth.stipple);
    const LineRasterization rectangular = ChooseLineRasterization(support, false, true, true);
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
            const LineRasterization line =
                ChooseLineRasterization(extension_only, smooth, true, stipple);
            CHECK(line.mode == VK_LINE_RASTERIZATION_MODE_DEFAULT_EXT);
            CHECK_FALSE(line.stipple);
        }
    }
    // The default mode stipples with stippledRectangularLines and strict lines only.
    const LineRasterizationSupport strict{
        .extension = true, .stippled_rectangular = true, .strict_lines = true};
    CHECK(ChooseLineRasterization(strict, false, true, true).stipple);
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

namespace {

/// A bound pipeline, as ChooseLineRasterizationForPipeline reads it
struct FakePipeline {
    bool line_state;

    bool HasLineState() const {
        return line_state;
    }
};

} // Anonymous namespace

TEST_CASE("Only a pipeline with line state is asked to stipple",
          "[video_core][vulkan][line_rasterization]") {
    // Without its line rasterization state a pipeline has no stipple factor or pattern (the line
    // stipple is never dynamic): it never stipples, whatever the device has. The mode stays
    // ChooseLineRasterization's, for a pipeline with a dynamic line mode.
    const FakePipeline with{true};
    const FakePipeline without{false};
    for (u32 bits = 0; bits < 64; ++bits) {
        const LineRasterizationSupport support = FromBits(bits);
        for (const bool smooth : {false, true}) {
            INFO("features " << bits << " smooth " << smooth);
            const LineRasterization asked = ChooseLineRasterization(support, smooth, true, true);
            const LineRasterization lined =
                Vulkan::ChooseLineRasterizationForPipeline(support, smooth, true, true, &with);
            CHECK(lined.mode == asked.mode);
            CHECK(lined.stipple == asked.stipple);
            const LineRasterization unlined =
                Vulkan::ChooseLineRasterizationForPipeline(support, smooth, true, true, &without);
            CHECK(unlined.mode == asked.mode);
            CHECK_FALSE(unlined.stipple);
            CHECK_FALSE(Vulkan::ChooseLineRasterizationForPipeline<FakePipeline>(
                            support, smooth, true, true, nullptr)
                            .stipple);
            CHECK_FALSE(
                Vulkan::ChooseLineRasterizationForPipeline(support, smooth, true, false, &with)
                    .stipple);
        }
    }
    // A device that can stipple every mode, strict lines included: still only with line state.
    const LineRasterizationSupport all = FromBits(63);
    CHECK(Vulkan::ChooseLineRasterizationForPipeline(all, false, true, true, &with).stipple);
    CHECK_FALSE(
        Vulkan::ChooseLineRasterizationForPipeline(all, false, true, true, &without).stipple);
}

TEST_CASE("A pipeline's input assembly topology follows its tessellation stages",
          "[video_core][vulkan][line_rasterization]") {
    using Vulkan::PipelineInputAssemblyTopology;
    for (const VkPrimitiveTopology topology :
         {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
          VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST}) {
        CHECK(PipelineInputAssemblyTopology(topology, false) == topology);
        CHECK(PipelineInputAssemblyTopology(topology, true) == VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
    }
    CHECK(PipelineInputAssemblyTopology(VK_PRIMITIVE_TOPOLOGY_PATCH_LIST, true) ==
          VK_PRIMITIVE_TOPOLOGY_PATCH_LIST);
    CHECK(PipelineInputAssemblyTopology(VK_PRIMITIVE_TOPOLOGY_PATCH_LIST, false) ==
          VK_PRIMITIVE_TOPOLOGY_POINT_LIST);
}

TEST_CASE("A pipeline chains line state only for a line input assembly topology",
          "[video_core][vulkan][line_rasterization]") {
    for (const bool extension : {false, true}) {
        const LineRasterizationSupport support{.extension = extension};
        for (const VkPrimitiveTopology topology :
             {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
              VK_PRIMITIVE_TOPOLOGY_LINE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
              VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY, VK_PRIMITIVE_TOPOLOGY_PATCH_LIST}) {
            INFO("extension " << extension << " topology " << static_cast<int>(topology));
            CHECK(Vulkan::ChainsLineState(support, topology) ==
                  (extension && Vulkan::IsLineTopology(topology)));
        }
    }
}

TEST_CASE("A line draw with tessellation stages makes a pipeline without line state",
          "[video_core][vulkan][line_rasterization]") {
    // What GraphicsPipeline decides before its build (and the rasterizer then reads through
    // HasLineState), on this machine's device: from the pipeline's input assembly topology, which
    // tessellation stages make a patch list, not from the draw's.
    VideoCore::Tests::VulkanTestDevice test;
    const Vulkan::Device& device{*test.device};
    const bool extension{device.IsExtLineRasterizationSupported()};
    using Regs = Tegra::Engines::Maxwell3D::Regs;
    using Topology = Regs::PrimitiveTopology;
    // Vertex and fragment stages, and a tessellation control or evaluation stage when asked
    const Shader::Info info{};
    const auto line_state = [&](Topology topology, std::optional<size_t> tessellation_stage) {
        Vulkan::FixedPipelineState state{};
        state.topology.Assign(topology);
        std::array<const Shader::Info*, Regs::MaxShaderStage> infos{};
        infos[0] = &info;
        infos[4] = &info;
        if (tessellation_stage) {
            infos[*tessellation_stage] = &info;
        }
        return Vulkan::GraphicsPipeline::LineStateFor(device, state, infos, nullptr);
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

TEST_CASE("An emulated mesh pipeline has line state exactly when its primitives are lines",
          "[video_core][vulkan][line_rasterization]") {
    // A mesh pipeline drawn through the compute emulation draws with the emulation's input
    // assembly, a point, line or triangle list from its primitives' vertex count, whatever the
    // key's topology.
    VideoCore::Tests::VulkanTestDevice test;
    const Vulkan::Device& device{*test.device};
    const bool extension{device.IsExtLineRasterizationSupported()};
    using Regs = Tegra::Engines::Maxwell3D::Regs;
    using Topology = Regs::PrimitiveTopology;
    const Shader::Info info{};
    std::array<const Shader::Info*, Regs::MaxShaderStage> infos{};
    infos[0] = &info;
    infos[4] = &info;
    const auto line_state = [&](Topology topology, u32 primitive_vertices) {
        Vulkan::FixedPipelineState state{};
        state.topology.Assign(topology);
        Vulkan::MeshEmulationSetup mesh_emulation{};
        mesh_emulation.primitive_vertices = primitive_vertices;
        return Vulkan::GraphicsPipeline::LineStateFor(device, state, infos, &mesh_emulation);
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
