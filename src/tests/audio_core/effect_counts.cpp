// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "audio_core/common/audio_renderer_parameter.h"
#include "audio_core/common/common.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/command/command_buffer.h"
#include "audio_core/renderer/command/command_generator.h"
#include "audio_core/renderer/command/command_list_header.h"
#include "audio_core/renderer/command/command_processing_time_estimator.h"
#include "audio_core/renderer/command/commands.h"
#include "audio_core/renderer/effect/aux_.h"
#include "audio_core/renderer/effect/biquad_filter.h"
#include "audio_core/renderer/effect/buffer_mixer.h"
#include "audio_core/renderer/effect/effect_context.h"
#include "audio_core/renderer/effect/effect_info_base.h"
#include "audio_core/renderer/memory/memory_pool_info.h"
#include "audio_core/renderer/mix/mix_context.h"
#include "audio_core/renderer/sink/sink_context.h"
#include "audio_core/renderer/splitter/splitter_context.h"
#include "audio_core/renderer/voice/voice_context.h"

namespace AudioCore::Renderer {
namespace {

constexpr s16 BufferOffset = 3;
constexpr u32 SampleCount = 240;

struct Effect : EffectInfoBase {
    explicit Effect(bool enabled_) {
        enabled = enabled_;
        send_buffer_info = send_buffer = return_buffer_info = return_buffer = 0x1000;
    }

    template <typename Parameter>
    Parameter& Get() {
        return *reinterpret_cast<Parameter*>(GetParameter());
    }

    // A different mix buffer for every input and output.
    template <typename Parameter>
    Parameter& Fill() {
        auto& params = Get<Parameter>();
        for (size_t i = 0; i < params.inputs.size(); ++i) {
            params.inputs[i] = static_cast<s8>(i);
            params.outputs[i] = static_cast<s8>(i + 40);
        }
        return params;
    }
};

struct Generator {
    explicit Generator(u32 revision) {
        behavior.SetUserLibRevision(revision);
        list_header.sample_count = SampleCount;
        commands.command_list = command_list;
        commands.time_estimator = &time_estimator;
        commands.memory_pool = &memory_pool;
        commands.behavior = &behavior;
        render_context.behavior = &behavior;
    }

    // The commands that the function generates.
    template <typename Command, typename Func>
    std::vector<const Command*> Run(CommandId id, Func&& generate) {
        CommandGenerator generator{commands, list_header, render_context, voices, mixes,
                                   effects,  sinks,       splitters,      nullptr};
        u64 offset = commands.size;
        generate(generator);
        std::vector<const Command*> result;
        while (offset < commands.size) {
            const auto* command = reinterpret_cast<const ICommand*>(&command_list[offset]);
            REQUIRE(command->type == id);
            result.push_back(static_cast<const Command*>(command));
            offset += static_cast<u64>(command->size);
        }
        return result;
    }

    BehaviorInfo behavior;
    alignas(0x40) std::array<u8, 0x4000> command_list{};
    CommandProcessingTimeEstimatorVersion1 time_estimator{SampleCount, 2};
    MemoryPoolInfo memory_pool;
    CommandBuffer commands{};
    CommandListHeader list_header{};
    AudioRendererSystemContext render_context{};
    VoiceContext voices;
    MixContext mixes;
    EffectContext effects;
    SinkContext sinks;
    SplitterContext splitters;
};

} // namespace

TEST_CASE("A biquad filter effect has at most a filter per channel",
          "[audio_core][effect_counts]") {
    // Revision 9 has the second version of the parameters.
    const u32 revision = GENERATE(8u, 9u);
    const bool enabled = GENERATE(false, true);
    const s32 count = GENERATE(-128, -1, 0, 1, 2, 3, 4, 5, 6, 7, 40, 127);
    INFO("revision " << revision << " enabled " << enabled << " channels " << count);
    Generator generator{revision};
    Effect effect{enabled};
    if (revision >= 9) {
        effect.Fill<BiquadFilterInfo::ParameterVersion2>().channel_count = static_cast<s8>(count);
    } else {
        effect.Fill<BiquadFilterInfo::ParameterVersion1>().channel_count = static_cast<s8>(count);
    }
    const auto generate = [&](CommandGenerator& to) {
        to.GenerateBiquadFilterEffectCommand(BufferOffset, effect, 0);
    };

    const bool valid = count > 0 && count <= static_cast<s32>(MaxChannels);
    const auto expected = static_cast<size_t>(valid ? count : 0);
    if (enabled) {
        const auto filters = generator.Run<BiquadFilterCommand>(CommandId::BiquadFilter, generate);
        REQUIRE(filters.size() == expected);
        for (size_t i = 0; i < expected; ++i) {
            CHECK(filters[i]->input == static_cast<s16>(BufferOffset + i));
            CHECK(filters[i]->output == static_cast<s16>(BufferOffset + i + 40));
        }
    } else {
        const auto copies = generator.Run<CopyMixBufferCommand>(CommandId::CopyMixBuffer, generate);
        REQUIRE(copies.size() == expected);
        for (size_t i = 0; i < expected; ++i) {
            CHECK(copies[i]->input_index == static_cast<s16>(BufferOffset + i));
            CHECK(copies[i]->output_index == static_cast<s16>(BufferOffset + i + 40));
        }
    }
}

TEST_CASE("Aux, capture and mix effects have at most a command per mix buffer",
          "[audio_core][effect_counts]") {
    const bool enabled = GENERATE(false, true);
    const u32 count = GENERATE(0u, 1u, 2u, 23u, MaxMixBuffers, MaxMixBuffers + 1, 32u);
    INFO("enabled " << enabled << " mix buffers " << count);
    Generator generator{9};
    Effect effect{enabled};
    const size_t expected = count <= MaxMixBuffers ? count : 0;

    const auto check = [&](const auto& commands) {
        REQUIRE(commands.size() == expected);
        for (size_t i = 0; i < expected; ++i) {
            const auto end = static_cast<u32>((i + 1) * SampleCount);
            CHECK(commands[i]->input == static_cast<s16>(BufferOffset + i));
            CHECK(commands[i]->output == static_cast<s16>(BufferOffset + i + 40));
            CHECK(commands[i]->write_offset == end - SampleCount);
            // Only the last one moves the position in the game's buffer.
            CHECK(commands[i]->update_count == (i + 1 == expected ? end : 0));
            CHECK(commands[i]->effect_enabled == enabled);
        }
    };

    SECTION("aux") {
        effect.Fill<AuxInfo::ParameterVersion2>().mix_buffer_count = count;
        check(generator.Run<AuxCommand>(CommandId::Aux, [&](CommandGenerator& to) {
            to.GenerateAuxCommand(BufferOffset, effect, 0);
        }));
    }
    SECTION("capture") {
        effect.Fill<AuxInfo::ParameterVersion2>().mix_buffer_count = count;
        check(generator.Run<CaptureCommand>(CommandId::Capture, [&](CommandGenerator& to) {
            to.GenerateCaptureCommand(BufferOffset, effect, 0);
        }));
    }
    SECTION("mix") {
        auto& params = effect.Fill<BufferMixerInfo::ParameterVersion2>();
        params.volumes.fill(0.5f);
        params.mix_count = count;
        const auto mixes = generator.Run<MixCommand>(CommandId::Mix, [&](CommandGenerator& to) {
            to.GenerateBufferMixerCommand(BufferOffset, effect, 0);
        });
        // A mix effect that is off does nothing.
        REQUIRE(mixes.size() == (enabled ? expected : 0));
        for (size_t i = 0; i < mixes.size(); ++i) {
            CHECK(mixes[i]->input_index == static_cast<s16>(BufferOffset + i));
            CHECK(mixes[i]->output_index == static_cast<s16>(BufferOffset + i + 40));
        }
    }
}

} // namespace AudioCore::Renderer
