// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/adsp/apps/audio_renderer/audio_renderer.h"
#include "audio_core/common/common.h"
#include "tests/audio_core/sysmix_test_context.h"

TEST_CASE("A suspended process's renderer outputs silence in place of its voices",
          "[audio_core][suspended_renderer]") {
    using namespace AudioCore;
    SysmixTests::Context context;
    ADSP::AudioRenderer::AudioRenderer renderer{context.system, context.sink};
    renderer.Start();
    REQUIRE_FALSE(context.sink.streams.empty());
    auto& stream = *context.sink.streams.front();
    REQUIRE(stream.GetSystemChannels() == 2);

    // Left by the session that had the stream before.
    for (u32 i = 0; i < 3; ++i) {
        std::array<s16, TargetSampleCount * 2> tone;
        tone.fill(0x1000);
        Sink::SinkBuffer buffer{
            .frames{TargetSampleCount},
            .frames_played{0},
            .tag{0},
            .consumed{false},
        };
        stream.AppendBuffer(buffer, tone);
    }
    REQUIRE(stream.GetQueueSize() == 3);

    const auto render = [&](bool reset) {
        renderer.SetSuspended(0, reset);
        renderer.Signal();
        renderer.Wait();
    };
    SECTION("a new session starts suspended") {
        render(true);
        CHECK(stream.GetQueueSize() == 1);
        render(false);
        CHECK(stream.GetQueueSize() == 2);
        CHECK(stream.HasPendingAudio());
        const auto samples = stream.ReleaseBuffer(TargetSampleCount * 2 * 2);
        CHECK(std::ranges::all_of(samples, [](s16 sample) { return sample == 0; }));
    }
    SECTION("a running session is suspended") {
        // What it played already goes on.
        render(false);
        CHECK(stream.GetQueueSize() == 4);
    }
    renderer.Stop();
}
