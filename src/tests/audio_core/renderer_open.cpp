// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdlib>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "audio_core/common/audio_renderer_parameter.h"
#include "audio_core/common/common.h"
#include "audio_core/common/feature_support.h"
#include "audio_core/common/workbuffer_allocator.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/command/resample/upsample.h"
#include "audio_core/renderer/nodes/edge_matrix.h"
#include "audio_core/renderer/nodes/node_states.h"
#include "audio_core/renderer/splitter/splitter_context.h"
#include "audio_core/renderer/system.h"
#include "audio_core/renderer/upsampler/upsampler_info.h"
#include "audio_core/renderer/upsampler/upsampler_manager.h"
#include "core/hle/service/audio/errors.h"

namespace AudioCore::Renderer {
namespace {

/// What a game with two output channels asks for.
AudioRendererParameterInternal Parameters() {
    AudioRendererParameterInternal params{};
    params.sample_rate = TargetSampleRate;
    params.sample_count = TargetSampleCount;
    params.mixes = 2;
    params.sub_mixes = 1;
    params.voices = 4;
    params.sinks = 1;
    params.effects = 2;
    params.perf_frames = 2;
    params.splitter_infos = 2;
    params.splitter_destinations = 4;
    params.revision = EncodeRevision(10, false);
    return params;
}

} // namespace

TEST_CASE("The audio workbuffer has room for all the performance frames",
          "[audio_core][renderer_open]") {
    auto params = Parameters();
    u64 previous = 0;
    for (const u32 frames : {0u, 1u, 2u, 0x7fffffffu, 0xfffffffeu, 0xffffffffu}) {
        INFO("frames " << frames);
        params.perf_frames = frames;
        const u64 size = System::GetWorkBufferSize(params);
        // Sizes are whole pages, so one more frame can fit in the same ones.
        CHECK(size >= previous);
        previous = size;
    }
}

TEST_CASE("Audio renderer parameters out of range are refused", "[audio_core][renderer_open]") {
    constexpr u64 MemorySize = 0x400000;
    const auto check = [](auto change) {
        auto params = Parameters();
        change(params);
        return System::CheckParameters(params, MemorySize, MemorySize);
    };
    CHECK(check([](auto&) {}) == ResultSuccess);
    for (const u32 count : {1u, 40u, 80u, 100u, 160u, 240u}) {
        INFO("sample count " << count);
        CHECK(check([&](auto& params) { params.sample_count = count; }) == ResultSuccess);
    }
    for (const u32 count : {0u, 241u, 1440u, 1441u, 0xffffffffu}) {
        INFO("sample count " << count);
        CHECK(check([&](auto& params) { params.sample_count = count; }).IsError());
    }
    CHECK(check([](auto& params) { params.sample_rate = 32000; }) == ResultSuccess);
    CHECK(check([](auto& params) { params.sample_rate = 0; }).IsError());
    CHECK(check([](auto& params) { params.splitter_destinations = 0; }) == ResultSuccess);
    CHECK(check([](auto& params) { params.splitter_destinations = -1; }).IsError());
    // The field means nothing to a game from before splitters.
    CHECK(check([](auto& params) {
              params.splitter_destinations = -1;
              params.revision = EncodeRevision(1, false);
          }) == ResultSuccess);
}

TEST_CASE("The audio workbuffer has room for all the sub mixes", "[audio_core][renderer_open]") {
    auto params = Parameters();
    u64 previous = 0;
    for (const u32 count : {0u, 1u, 23u, 1000u, 32766u, 32767u, 32768u, 46340u, 65534u, 65535u,
                            65536u, 92681u, 131071u, 1u << 20, 1u << 24}) {
        INFO("sub mixes " << count);
        // What the graph of the mixes takes: a stack of 32 bits and one edge for each pair.
        const u64 pairs = (u64{count} + 1) * (u64{count} + 1);
        CHECK(NodeStates::GetWorkBufferSize(count + 1) >= pairs * sizeof(u32));
        CHECK(EdgeMatrix::GetWorkBufferSize(count + 1) >= pairs / 8);

        params.sub_mixes = count;
        const u64 size = System::GetWorkBufferSize(params);
        CHECK(size > previous);
        previous = size;
    }

    // Far more memory than a renderer with the usual sub mixes needs.
    constexpr u64 MemorySize = u64{8} << 30;
    params.sub_mixes = 23;
    CHECK(System::CheckParameters(params, MemorySize, MemorySize) == ResultSuccess);
    for (const u32 count : {65535u, 65536u, 0x7fffffffu, 0xfffffffeu, 0xffffffffu}) {
        INFO("sub mixes " << count);
        params.sub_mixes = count;
        CHECK(System::CheckParameters(params, MemorySize, MemorySize) ==
              Service::Audio::ResultInsufficientBuffer);
    }
}

TEST_CASE("Splitters that do not fit in the workbuffer are refused",
          "[audio_core][renderer_open]") {
    auto params = Parameters();
    params.splitter_infos = 8;
    params.splitter_destinations = 8;
    BehaviorInfo behavior;
    behavior.SetUserLibRevision(params.revision);
    alignas(0x40) std::array<u8, 0x4000> buffer{};
    const u64 infos = params.splitter_infos * sizeof(SplitterInfo);
    const u64 destinations = params.splitter_destinations * sizeof(SplitterDestinationData);
    const u64 needed = infos + 0x10 + destinations;
    REQUIRE(needed <= buffer.size());

    for (const u64 size : {u64{0}, infos - 1, infos, needed - 0x20, u64{buffer.size()}}) {
        INFO("size " << size);
        SplitterContext splitters;
        WorkbufferAllocator allocator{std::span{buffer}.first(size), size};
        CHECK(splitters.Initialize(behavior, params, allocator) == (size == buffer.size()));
    }
}

TEST_CASE("A short block is upsampled with silence after it", "[audio_core][renderer_open]") {
    // 160 samples are needed for the 240 of a block, except from 40 and 80.
    for (const u32 sample_count : {1u, 40u, 80u, 100u, 159u, 160u, 240u}) {
        INFO("sample count " << sample_count);
        constexpr s32 Level = 1000;
        constexpr s32 Beyond = 1 << 20;
        std::vector<s32> mix_buffers(size_t{sample_count} + TargetSampleCount, Beyond);
        std::fill_n(mix_buffers.begin(), sample_count, Level);
        std::vector<s32> workbuffer(size_t{MaxChannels + 1} * TargetSampleCount);
        std::array<UpsamplerInfo, 1> infos{};
        UpsamplerManager manager{1, infos, workbuffer};
        UpsamplerInfo* const info = manager.Allocate();
        REQUIRE(info != nullptr);
        info->input_count = 1;

        ::AudioCore::ADSP::AudioRenderer::CommandListProcessor processor;
        processor.sample_count = sample_count;
        processor.buffer_count = 1;
        processor.mix_buffers = std::span{mix_buffers}.first(sample_count);
        UpsampleCommand command{};
        command.samples_buffer = info->samples_pos;
        command.inputs = CpuAddr(info->inputs.data());
        command.buffer_count = 1;
        command.source_sample_count = sample_count;
        command.source_sample_rate = 32000;
        command.upsampler_info = CpuAddr(info);
        command.Process(processor);

        const std::span samples{reinterpret_cast<const s32*>(info->samples_pos), TargetSampleCount};
        CHECK(std::ranges::all_of(samples, [](s32 value) { return std::abs(value) < 2 * Level; }));
        const bool is_whole = sample_count == 40 || sample_count == 80 || sample_count >= 160;
        if (is_whole) {
            CHECK(std::abs(samples.back() - Level) < Level / 50);
        } else if (sample_count <= 100) {
            CHECK(samples.back() == 0);
        }
    }
}

TEST_CASE("The audio renderer opens with memory that holds what it asks for",
          "[audio_core][renderer_open]") {
    auto params = Parameters();
    const u64 size = System::GetWorkBufferSize(params);
    constexpr u64 Page = 0x1000;
    CHECK(System::CheckParameters(params, size, size) == ResultSuccess);
    CHECK(System::CheckParameters(params, size + Page, size + Page) == ResultSuccess);
    CHECK(System::CheckParameters(params, size, size + Page) == ResultSuccess);
    // Less than it needs, and more than there is.
    CHECK(System::CheckParameters(params, size - Page, size) ==
          Service::Audio::ResultInsufficientBuffer);
    CHECK(System::CheckParameters(params, size, size - Page) ==
          Service::Audio::ResultInsufficientBuffer);
    CHECK(System::CheckParameters(params, u64{1} << 50, size) ==
          Service::Audio::ResultInsufficientBuffer);

    params.perf_frames = 0xffffffffu;
    CHECK(System::CheckParameters(params, size, size) == Service::Audio::ResultInsufficientBuffer);
}

} // namespace AudioCore::Renderer
