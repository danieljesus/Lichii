// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <bit>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/runtime_info.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/renderer_vulkan/vk_pipeline_cache.h"
#include "video_core/transform_feedback.h"

namespace {

using Control = Tegra::Engines::Maxwell3D::Regs::TransformFeedback::Control;

constexpr u32 Generic0X = 32;
constexpr u32 Generic1X = 36;

} // namespace

// SET_STREAM_OUT_CONTROL_STREAM_SELECT is bits 1:0 and COMPONENT_COUNT_MAX bits 7:0 of their
// registers in NVIDIA's 3D classes (clb197.h to clc797.h).
TEST_CASE("Stream output control ignores the unused bits of its registers", "[video_core]") {
    const auto control = std::bit_cast<Control>(std::array<u32, 4>{0xFFFFFFFD, 0xABCDEF04, 16, 0});
    CHECK(control.stream == 1u);
    CHECK(control.varying_count == 4u);
    CHECK(control.stride == 16u);
}

TEST_CASE("Transform feedback reads no layout past a buffer's own registers", "[video_core]") {
    VideoCommon::TransformFeedbackState state{};
    state.layouts[0] = {.stream = 0, .varying_count = 255, .stride = 255 * 4};
    for (auto& layout : state.varyings[0]) {
        layout.attribute0.Assign(Generic0X);
        layout.attribute1.Assign(Generic0X + 1);
        layout.attribute2.Assign(Generic0X + 2);
        layout.attribute3.Assign(Generic0X + 3);
    }
    // Where a read past buffer 0's registers lands.
    state.varyings[1][0].attribute0.Assign(Generic1X);

    const auto [varyings, count] = VideoCommon::MakeTransformFeedbackVaryings(state);
    CHECK(count == Generic0X + 1);
    CHECK(varyings[Generic0X].components == 4);
    CHECK(varyings[Generic1X].components == 0);
}

// The SPIR-V emitter writes this many of the four components of an output.
TEST_CASE("A transform feedback varying ends with its vector", "[video_core]") {
    VideoCommon::TransformFeedbackState state{};
    state.layouts[0] = {.stream = 0, .varying_count = 128, .stride = 128 * 4};
    for (auto& layout : state.varyings[0]) {
        layout.attribute0.Assign(Generic0X + 3);
        layout.attribute1.Assign(Generic0X + 3);
        layout.attribute2.Assign(Generic0X + 3);
        layout.attribute3.Assign(Generic0X + 3);
    }

    const auto [varyings, count] = VideoCommon::MakeTransformFeedbackVaryings(state);
    CHECK(count == Generic0X + 4);
    CHECK(varyings[Generic0X + 3].components == 1);
}

TEST_CASE("Transform feedback keeps a layout that fits its registers", "[video_core]") {
    VideoCommon::TransformFeedbackState state{};
    state.layouts[1] = {.stream = 2, .varying_count = 5, .stride = 20};
    state.varyings[1][0].attribute0.Assign(Generic0X);
    state.varyings[1][0].attribute1.Assign(Generic0X + 1);
    state.varyings[1][0].attribute2.Assign(Generic0X + 2);
    state.varyings[1][0].attribute3.Assign(Generic0X + 3);
    state.varyings[1][1].attribute0.Assign(Generic1X);

    const auto [varyings, count] = VideoCommon::MakeTransformFeedbackVaryings(state);
    CHECK(count == Generic1X + 1);
    CHECK(varyings[Generic0X].buffer == 1);
    CHECK(varyings[Generic0X].stream == 2);
    CHECK(varyings[Generic0X].offset == 0);
    CHECK(varyings[Generic0X].components == 4);
    CHECK(varyings[Generic1X].offset == 16);
    CHECK(varyings[Generic1X].components == 1);
}

TEST_CASE("Transform feedback only captures a full position in XYZW order", "[video_core]") {
    constexpr u32 position = 28;
    VideoCommon::TransformFeedbackState state{};
    state.layouts[0] = {.stream = 0, .varying_count = 4, .stride = 16};
    auto& layout = state.varyings[0][0];
    layout.attribute0.Assign(position);
    layout.attribute1.Assign(position + 1);
    layout.attribute2.Assign(position + 2);
    layout.attribute3.Assign(position + 3);
    CHECK(VideoCommon::MakeTransformFeedbackVaryings(state).first[position].components == 4);
    layout.attribute1.Assign(position + 2);
    layout.attribute2.Assign(position + 1);
    CHECK(VideoCommon::MakeTransformFeedbackVaryings(state).first[position].components == 0);
}

TEST_CASE("Only the last stage before rasterization converts depth and captures the position",
          "[video_core][vulkan][xfb_position]") {
    using Shader::Stage;
    constexpr size_t position = 28;
    constexpr size_t vertex = 1;
    constexpr size_t evaluation = 3;
    constexpr size_t geometry = 4;
    VideoCore::Tests::VulkanTestDevice test;
    if (!test.device->IsExtTransformFeedbackSupported()) {
        SKIP("No transform feedback");
    }
    std::array<Shader::IR::Program, 6> programs{};
    programs[vertex].stage = Stage::VertexB;
    programs[evaluation].stage = Stage::TessellationEval;
    programs[geometry].stage = Stage::Geometry;
    programs[geometry].output_vertices = 3;
    Vulkan::GraphicsPipelineCacheKey key{};
    key.unique_hashes[vertex] = 1;
    key.state.ndc_minus_one_to_one.Assign(1);
    key.state.xfb_enabled.Assign(1);
    key.state.xfb_state.layouts[0] = {.stream = 0, .varying_count = 4, .stride = 16};
    auto& layout = key.state.xfb_state.varyings[0][0];
    layout.attribute0.Assign(position);
    layout.attribute1.Assign(position + 1);
    layout.attribute2.Assign(position + 2);
    layout.attribute3.Assign(position + 3);
    const auto last = [&](size_t index, const Shader::IR::Program* previous) {
        const auto info =
            Vulkan::MakeRuntimeInfo(programs, key, programs[index], previous, *test.device);
        const bool captures =
            info.xfb_count > 0 && info.xfb_varyings[position].components == 4;
        CHECK(info.convert_depth_mode == captures);
        return info.convert_depth_mode;
    };
    SECTION("A vertex shader alone") {
        CHECK(last(vertex, nullptr));
    }
    SECTION("The game's geometry shader") {
        key.unique_hashes[geometry] = 2;
        CHECK_FALSE(last(vertex, nullptr));
        CHECK(last(geometry, &programs[vertex]));
    }
    SECTION("A geometry shader generated to write the vertex shader's layer") {
        programs[vertex].info.requires_layer_emulation = true;
        CHECK_FALSE(last(vertex, nullptr));
        CHECK(last(geometry, &programs[vertex]));
    }
    SECTION("A geometry shader generated to write the evaluation shader's layer") {
        key.unique_hashes[evaluation] = 3;
        programs[evaluation].info.requires_layer_emulation = true;
        CHECK_FALSE(last(vertex, nullptr));
        CHECK(last(geometry, &programs[evaluation]));
    }
}
