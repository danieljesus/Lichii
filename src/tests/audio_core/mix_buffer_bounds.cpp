// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdlib>
#include <limits>
#include <memory>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "audio_core/adsp/apps/audio_renderer/command_list_processor.h"
#include "audio_core/common/common.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/command/command_buffer.h"
#include "audio_core/renderer/command/command_processing_time_estimator.h"
#include "audio_core/renderer/command/mix/depop_for_mix_buffers.h"
#include "audio_core/renderer/command/resample/upsample.h"
#include "audio_core/renderer/command/sink/device.h"
#include "audio_core/renderer/memory/memory_pool_info.h"
#include "audio_core/renderer/memory/pool_mapper.h"
#include "audio_core/renderer/mix/mix_info.h"
#include "audio_core/renderer/sink/device_sink_info.h"
#include "audio_core/renderer/upsampler/upsampler_info.h"
#include "audio_core/renderer/upsampler/upsampler_manager.h"
#include "audio_core/sink/sink_stream.h"
#include "core/core.h"

namespace AudioCore::Renderer {
namespace {

using ADSP::AudioRenderer::CommandListProcessor;

constexpr s32 Canary = 0x5a5a;

/// Keeps the last block it was given.
class BlockStream final : public Sink::SinkStream {
public:
    explicit BlockStream(Core::System& system_) : SinkStream{system_, Sink::StreamType::Render} {}

    void AppendBuffer(Sink::SinkBuffer&, std::span<s16> samples) override {
        block.assign(samples.begin(), samples.end());
    }

    std::vector<s16> block;
};

} // namespace

TEST_CASE("Every mix buffer can be upsampled", "[audio_core][mix_buffer_bounds]") {
    constexpr u32 SourceSampleCount = 160;
    constexpr s32 Level = 1000;
    const u32 mix_buffer_count = GENERATE(1u, 2u, 24u);
    const u32 upsampler_count = GENERATE(1u, 2u);
    const u32 buffer_count = mix_buffer_count + MaxChannels;
    INFO("mix buffers " << mix_buffer_count << " upsamplers " << upsampler_count);

    // The size that the renderer gives it, and room to see what is written past its end.
    const size_t size = size_t{buffer_count} * TargetSampleCount * upsampler_count;
    std::vector<s32> workbuffer(size + size_t{buffer_count} * TargetSampleCount, Canary);
    std::vector<UpsamplerInfo> infos(upsampler_count);
    UpsamplerManager manager{upsampler_count, infos, std::span{workbuffer}.first(size)};
    UpsamplerInfo* const info = manager.Allocate();
    REQUIRE(info != nullptr);

    std::vector<s32> mix_buffers(size_t{buffer_count} * SourceSampleCount, Level);
    CommandListProcessor processor;
    processor.sample_count = SourceSampleCount;
    processor.buffer_count = buffer_count;
    processor.mix_buffers = mix_buffers;

    // The last of them, which are the voice channels.
    for (u32 i = 0; i < MaxChannels; ++i) {
        info->inputs[i] = static_cast<s16>(buffer_count - 1 - i);
    }
    info->input_count = MaxChannels;
    UpsampleCommand command{};
    command.samples_buffer = info->samples_pos;
    command.inputs = CpuAddr(info->inputs.data());
    command.buffer_count = buffer_count;
    command.source_sample_count = SourceSampleCount;
    command.source_sample_rate = 32000;
    command.upsampler_info = CpuAddr(info);
    command.Process(processor);

    CHECK(std::all_of(workbuffer.begin() + size, workbuffer.end(),
                      [](s32 value) { return value == Canary; }));
    const auto* samples = reinterpret_cast<const s32*>(info->samples_pos);
    for (const s16 channel : info->inputs) {
        // The filter has all of its history by the end.
        const s32 last = samples[(channel + 1) * TargetSampleCount - 1];
        CHECK(std::abs(last - Level) < Level / 50);
    }
}

TEST_CASE("The output plays the mix buffers that exist and silence for the others",
          "[audio_core][mix_buffer_bounds]") {
    constexpr u32 MixBufferCount = 2;
    constexpr u32 BufferCount = MixBufferCount + MaxChannels;
    // Mix buffers, voice channels, and buffers that do not exist.
    constexpr std::array<s8, MaxChannels> Inputs{1,           0,  MixBufferCount, BufferCount - 1,
                                                 BufferCount, 127};
    const bool upsampled = GENERATE(false, true);
    INFO("upsampled " << upsampled);
    const u32 sample_count = upsampled ? 160 : TargetSampleCount;
    const u32 sample_rate = upsampled ? 32000 : TargetSampleRate;
    const auto level = [](s32 buffer) { return 1000 * (buffer + 1); };

    // With room after the end for every input, to hear what is read there.
    std::vector<s32> mix_buffers(size_t{128} * TargetSampleCount, Canary);
    std::vector<s32> workbuffer(size_t{128} * TargetSampleCount, Canary);
    for (u32 i = 0; i < BufferCount * sample_count; ++i) {
        mix_buffers[i] = level(static_cast<s32>(i / sample_count));
    }
    const auto samples = std::span{mix_buffers}.first(size_t{BufferCount} * sample_count);

    CommandListProcessor processor;
    processor.sample_count = sample_count;
    processor.target_sample_rate = sample_rate;
    processor.buffer_count = BufferCount;
    processor.mix_buffers = samples;
    Core::System system;
    // The stream holds a queue of 2 MiB, more than a Windows test program has as stack.
    const auto stream = std::make_unique<BlockStream>(system);
    processor.stream = stream.get();

    MemoryPoolInfo pool{MemoryPoolInfo::Location::DSP};
    pool.SetCpuAddress(0x1000, (std::numeric_limits<u64>::max)() / 2);
    pool.SetDspAddress(0x1000);
    CommandProcessingTimeEstimatorVersion1 time_estimator{sample_count, MixBufferCount};
    alignas(0x40) std::array<u8, 0x800> command_list{};
    CommandBuffer commands{};
    commands.command_list = command_list;
    commands.time_estimator = &time_estimator;
    commands.memory_pool = &pool;

    SinkInfoBase::InParameter in{};
    in.type = SinkInfoBase::Type::DeviceSink;
    in.in_use = true;
    in.device.input_count = MaxChannels;
    in.device.inputs = Inputs;
    BehaviorInfo::ErrorInfo error{};
    SinkInfoBase::OutStatus status{};
    DeviceSinkInfo sink;
    sink.Update(error, status, in, PoolMapper{nullptr, true});

    std::array<UpsamplerInfo, 1> infos{};
    UpsamplerManager manager{1, infos,
                             std::span{workbuffer}.first(size_t{BufferCount} * TargetSampleCount)};
    if (upsampled) {
        UpsamplerInfo* const info = manager.Allocate();
        REQUIRE(info != nullptr);
        reinterpret_cast<SinkInfoBase::DeviceState*>(sink.GetState())->upsampler_info = info;
        commands.GenerateUpsampleCommand(0, 0, *info, MaxChannels, Inputs, BufferCount,
                                         sample_count, sample_rate);
    }
    const u64 sink_offset = commands.size;
    commands.GenerateDeviceSinkCommand(0, 0, sink, 0, samples);
    if (upsampled) {
        reinterpret_cast<UpsampleCommand*>(command_list.data())->Process(processor);
    }
    reinterpret_cast<DeviceSinkCommand*>(&command_list[sink_offset])->Process(processor);

    REQUIRE(stream->block.size() == size_t{TargetSampleCount} * MaxChannels);
    for (u32 channel = 0; channel < MaxChannels; ++channel) {
        const s32 input = Inputs[channel];
        INFO("input " << input);
        if (input < static_cast<s32>(BufferCount)) {
            // The filter has all of its history by the end.
            const s32 last = stream->block[(TargetSampleCount - 1) * MaxChannels + channel];
            CHECK(std::abs(last - level(input)) < level(input) / 50);
            continue;
        }
        bool silent = true;
        for (u32 i = 0; i < TargetSampleCount; ++i) {
            silent = silent && stream->block[i * MaxChannels + channel] == 0;
        }
        CHECK(silent);
    }
}

TEST_CASE("Depop for mix buffers stays inside the depop buffer",
          "[audio_core][mix_buffer_bounds]") {
    constexpr u32 SampleCount = 16;
    constexpr s16 Entries = 64;
    constexpr s32 Level = 1 << 20;
    const auto [offset, count] = GENERATE(table<s16, s16>({{0, 24},
                                                           {40, 24},
                                                           {58, 6},
                                                           {58, 7},
                                                           {60, 10},
                                                           {63, 24},
                                                           {64, 6},
                                                           {80, 24},
                                                           {-4, 24},
                                                           {-24, 24},
                                                           {0, 0}}));
    INFO("offset " << offset << " count " << count);

    alignas(0x40) std::array<s32, Entries + MaxMixBuffers> depop{};
    depop.fill(Level);
    MemoryPoolInfo pool{MemoryPoolInfo::Location::DSP};
    pool.SetCpuAddress(CpuAddr(depop.data()), sizeof(depop));
    pool.SetDspAddress(CpuAddr(depop.data()));

    BehaviorInfo behavior;
    CommandProcessingTimeEstimatorVersion1 time_estimator{SampleCount, Entries};
    alignas(0x40) std::array<u8, 0x200> command_list{};
    CommandBuffer commands{};
    commands.command_list = command_list;
    commands.time_estimator = &time_estimator;
    commands.memory_pool = &pool;
    MixInfo mix{{}, 0, behavior};
    mix.buffer_offset = offset;
    mix.buffer_count = count;
    mix.sample_rate = TargetSampleRate;
    commands.GenerateDepopForMixBuffersCommand(0, mix, std::span{depop}.first(Entries));

    std::vector<s32> mix_buffers(size_t{SampleCount} * (Entries + MaxChannels));
    CommandListProcessor processor;
    processor.sample_count = SampleCount;
    processor.buffer_count = Entries + MaxChannels;
    processor.mix_buffers = mix_buffers;
    reinterpret_cast<DepopForMixBuffersCommand*>(command_list.data())->Process(processor);

    for (s32 i = 0; i < static_cast<s32>(depop.size()); ++i) {
        INFO("entry " << i);
        const bool used = offset >= 0 && i >= offset && i < offset + count && i < Entries;
        CHECK((depop[i] != Level) == used);
        if (i < Entries + static_cast<s32>(MaxChannels)) {
            CHECK((mix_buffers[i * SampleCount] != 0) == used);
        }
    }
}

} // namespace AudioCore::Renderer
