// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "audio_core/adsp/apps/audio_renderer/audio_renderer.h"
#include "audio_core/renderer/command/command_list_header.h"
#include "audio_core/renderer/command/sink/device.h"
#include "audio_core/sink/null_sink.h"
#include "audio_core/sink/stream_standby.h"
#include "tests/audio_core/sysmix_test_context.h"

namespace {

using namespace std::chrono_literals;
using AudioCore::ADSP::AudioRenderer::AudioRenderer;
using Clock = std::chrono::steady_clock;

/// Long enough for slow and sanitized runners: every wait ends as soon as its condition holds.
constexpr auto Deadline = 10000ms;

/// A renderer stream whose backend never asks for audio, as a stream does whose callback stopped
/// without an error. Counts the renders that start to wait for its queue space.
class StalledStream final : public AudioCore::Sink::SinkStream {
public:
    StalledStream(Core::System& emu_system, AudioCore::Sink::StreamType stream_type)
        : SinkStream{emu_system, stream_type} {
        device_channels = 2;
    }
    bool IsReady() const override {
        return true;
    }
    void Start(bool = false) override {
        paused = false;
    }
    /// Releases a render waiting for its space, as pausing a stream does.
    void Stop() override {
        SignalPause();
    }
    std::atomic<u32> parked{};

private:
    void WaitingForSpace() override {
        ++parked;
    }
};

/// The same with a stream that checks every `StallCheckMs` for a backend that stopped asking for
/// audio, as cubeb's does. Its backend opens once, never asks nor reports an error, and once found
/// stalled does not open again, so the stream stands in for it from then on.
template <int StallCheckMs>
class StalledStandbyStream final : public AudioCore::Sink::StandbySinkStream {
public:
    StalledStandbyStream(Core::System& emu_system, AudioCore::Sink::StreamType stream_type)
        : StandbySinkStream{
              emu_system, stream_type, {50ms, 200ms, std::chrono::milliseconds{StallCheckMs}}} {
        device_channels = 2;
        OpenInitialBackend();
    }
    ~StalledStandbyStream() override {
        Finalize();
    }
    using StandbySinkStream::IsStandingIn;
    std::atomic<u32> parked{};

private:
    void* OpenBackend(u32 attempt) override {
        return attempt == 0 ? &backend : nullptr;
    }
    bool StartBackend(void*) override {
        return true;
    }
    bool StopBackend(void*) override {
        return true;
    }
    void DestroyBackend(void*) override {}
    void WaitingForSpace() override {
        ++parked;
    }
    int backend{};
};

/// Closing a stream keeps it, so that a watchdog can still release it.
template <typename Stream>
class StalledSinkOf final : public AudioCore::Sink::Sink {
public:
    AudioCore::Sink::SinkStream* AcquireSinkStream(Core::System& system, u32 channels,
        const std::string&, AudioCore::Sink::StreamType type) override {
        auto& stream = streams.emplace_back(std::make_unique<Stream>(system, type));
        stream->SetSystemChannels(channels);
        return stream.get();
    }
    void CloseStream(AudioCore::Sink::SinkStream*) override {}
    void CloseStreams() override {}
    f32 GetDeviceVolume() const override { return 1.0f; }
    void SetDeviceVolume(f32) override {}
    void SetSystemVolume(f32) override {}

    std::vector<std::unique_ptr<Stream>> streams;
};
using StalledSink = StalledSinkOf<StalledStream>;

template <typename Predicate>
bool WaitFor(Predicate predicate, std::chrono::milliseconds deadline = Deadline) {
    const auto until = Clock::now() + deadline;
    while (!predicate()) {
        if (Clock::now() >= until) {
            return false;
        }
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

/// A command list with `commands` commands, which the processor refuses (they have no magic).
struct alignas(16) CommandList {
    explicit CommandList(u32 count) {
        header.command_count = count;
    }
    AudioCore::Renderer::CommandListHeader header{};
    std::array<u8, 0x40> commands{};
};

/// Start the stream and fill its queue past where a render waits for space.
void Fill(AudioCore::Sink::SinkStream& stream) {
    stream.Start();
    AudioCore::Sink::SinkBuffer block{240, 0, 0, false};
    std::array<s16, 480> samples{};
    for (int i = 0; i < 8; ++i) {
        stream.AppendBuffer(block, samples);
    }
}

/// Have session 0 render `list` into a started renderer's first stream, whose queue is full past
/// where a render waits for space, and wait until that render is parked there. Returns the stream.
template <typename Stream>
Stream& ParkRender(SysmixTests::Context& context, StalledSinkOf<Stream>& sink,
                   AudioRenderer& renderer, CommandList& list) {
    REQUIRE(!sink.streams.empty());
    auto& stream = *sink.streams[0];
    Fill(stream);
    const u32 parked = stream.parked;
    renderer.SetCommandBuffer(0, reinterpret_cast<AudioCore::CpuAddr>(&list), sizeof(list),
                              2'000'000, 0, &*context.process, false);
    renderer.Signal();
    REQUIRE(WaitFor([&] { return stream.parked > parked; }));
    return stream;
}

/// Stop the renderer on a thread of its own. False if it is still stopping after the deadline:
/// a watchdog then releases the render, so that Stop, and the test, end.
bool StopsPromptly(AudioRenderer& renderer, AudioCore::Sink::SinkStream& stream) {
    std::atomic<bool> stopped{};
    std::jthread stopper([&] {
        renderer.Stop();
        stopped = true;
    });
    const bool prompt = WaitFor([&] { return stopped.load(); });
    if (!prompt) {
        stream.Stop();
    }
    return prompt;
}

/// A command list that plays one block of silence, as each frame of a session does.
struct alignas(16) PlayList {
    PlayList() {
        header.command_count = 1;
        command.magic = AudioCore::Renderer::CommandMagic;
        command.enabled = true;
        command.type = AudioCore::Renderer::CommandId::DeviceSink;
        command.size = sizeof(command);
        command.input_count = 2;
    }
    AudioCore::Renderer::CommandListHeader header{};
    AudioCore::Renderer::DeviceSinkCommand command{};
};
// The command follows the header, where the processor looks for it.
static_assert(sizeof(AudioCore::Renderer::CommandListHeader) %
                  alignof(AudioCore::Renderer::DeviceSinkCommand) ==
              0);

/// Signal the renderer and wait for its response. False if there is none by the deadline.
bool Render(AudioRenderer& renderer, std::chrono::milliseconds deadline = Deadline) {
    renderer.Signal();
    std::atomic<bool> rendered{};
    std::jthread waiter([&](std::stop_token stop_token) {
        renderer.Wait(stop_token);
        rendered = !stop_token.stop_requested();
    });
    return WaitFor([&] { return rendered.load(); }, deadline);
}

} // Anonymous namespace

TEST_CASE("Stopping the audio renderer releases a render waiting on a stalled stream",
          "[audio_core][renderer_stalled_stream]") {
    SysmixTests::Context context;
    StalledSink sink;
    AudioRenderer renderer{context.system, sink};
    renderer.Start();
    // An empty command list: the render waits for the stream's space before processing it.
    CommandList list{0};
    auto& stream = ParkRender(context, sink, renderer, list);
    CHECK(StopsPromptly(renderer, stream));
}

TEST_CASE("A wait for a render on a stalled stream ends when it is stopped",
          "[audio_core][renderer_stalled_stream]") {
    SysmixTests::Context context;
    StalledSink sink;
    AudioRenderer renderer{context.system, sink};
    renderer.Start();
    CommandList list{0};
    auto& stream = ParkRender(context, sink, renderer, list);

    // As the system manager's thread waits for each render: the render is parked, so no response
    // can come until the wait is stopped.
    std::atomic<bool> returned{};
    std::jthread waiter([&](std::stop_token stop_token) {
        renderer.Wait(stop_token);
        returned = true;
    });
    CHECK_FALSE(returned);
    waiter.request_stop();
    const bool prompt = WaitFor([&] { return returned.load(); });
    if (!prompt) {
        // The watchdog: release the render so that the wait, and the test, end.
        stream.Stop();
    }
    waiter.join();
    CHECK(prompt);
    CHECK(StopsPromptly(renderer, stream));
}

TEST_CASE("Nothing of a render the stop ended reaches the next start",
          "[audio_core][renderer_stalled_stream]") {
    SysmixTests::Context context;
    StalledSink sink;
    AudioRenderer renderer{context.system, sink};
    renderer.Start();
    // Session 0's list has one command, which the processor refuses: once the stop releases the
    // parked render, it is left with that command remaining.
    CommandList old_list{1};
    auto& stream = ParkRender(context, sink, renderer, old_list);
    REQUIRE(StopsPromptly(renderer, stream));
    CHECK(renderer.GetRemainCommandCount(0) == 0);

    // Started again, with only session 1 set: session 0's list, whose memory a new system would
    // not own, is not processed again, nor resumed.
    renderer.Start();
    CommandList new_list{0};
    renderer.SetCommandBuffer(1, reinterpret_cast<AudioCore::CpuAddr>(&new_list),
                              sizeof(new_list), 2'000'000, 0, &*context.process, false);
    renderer.Signal();
    std::atomic<bool> rendered{};
    std::jthread waiter([&](std::stop_token stop_token) {
        renderer.Wait(stop_token);
        rendered = true;
    });
    const bool responded = WaitFor([&] { return rendered.load(); });
    waiter.request_stop();
    waiter.join();
    CHECK(responded);
    CHECK(renderer.GetRemainCommandCount(0) == 0);
    renderer.Stop();
}

TEST_CASE("Stopping the audio renderer releases a render on a stream that checks for a stall",
          "[audio_core][renderer_stalled_stream]") {
    SysmixTests::Context context;
    // Its first check comes long after the deadline, so only the stop can release the render.
    StalledSinkOf<StalledStandbyStream<60'000>> sink;
    AudioRenderer renderer{context.system, sink};
    renderer.Start();
    CommandList list{0};
    auto& stream = ParkRender(context, sink, renderer, list);
    CHECK(StopsPromptly(renderer, stream));
    CHECK_FALSE(stream.IsStandingIn());
}

TEST_CASE("The audio renderer stops while a stream stands in for its stalled backend",
          "[audio_core][renderer_stalled_stream]") {
    SysmixTests::Context context;
    StalledSinkOf<StalledStandbyStream<20>> sink;
    AudioRenderer renderer{context.system, sink};
    renderer.Start();
    CommandList list{0};
    auto& stream = ParkRender(context, sink, renderer, list);
    // The parked render finds the backend stalled, and the stand-in then plays what is queued.
    CHECK(WaitFor([&] { return stream.IsStandingIn(); }));
    CHECK(WaitFor([&] { return stream.GetQueueSize() == 0; }));
    CHECK(StopsPromptly(renderer, stream));
    CHECK(stream.IsStandingIn());
}

TEST_CASE("The sessions that are open render as fast as the audio plays",
          "[audio_core][renderer_pacing]") {
    // Session 1 can be the only one: the game closed session 0, or closed it before session 1 and
    // then opened one again.
    const bool first = GENERATE(true, false);
    const bool second = GENERATE(true, false);
    if (!first && !second) {
        return;
    }
    CAPTURE(first, second);
    SysmixTests::Context context;
    AudioCore::Sink::NullSink sink{""};
    // The renderer reads them until it stops.
    std::array<PlayList, 2> lists{};
    AudioRenderer renderer{context.system, sink};

    constexpr auto Frame = 5ms;
    // Before the sink's streams start to play.
    const auto begin = Clock::now();
    renderer.Start();
    // Not from the beginning: a slow start would leave no time to render. At least one frame is
    // rendered, however late this thread gets to it.
    const auto started = Clock::now();
    u32 frames = 0;
    do {
        for (const s32 session : {0, 1}) {
            if (session == 0 ? first : second) {
                auto& list = lists[session];
                renderer.SetCommandBuffer(session, reinterpret_cast<AudioCore::CpuAddr>(&list),
                                          sizeof(list), 2'000'000, 0, &*context.process, false);
            }
        }
        REQUIRE(Render(renderer));
        ++frames;
    } while (Clock::now() - started < 60 * Frame);
    const auto played = static_cast<u32>((Clock::now() - begin) / Frame);
    renderer.Stop();
    // Those that played, and those that fit in the queue.
    INFO(frames << " frames in the time of " << played);
    CHECK(frames <= played + 16);
}

TEST_CASE("The first session that renders and plays is the one that waits for its stream",
          "[audio_core][renderer_pacing]") {
    // With both playing, only session 0 waits: session 1 would hold it back.
    enum class First { Closed, Paused, Playing };
    const First first = GENERATE(First::Closed, First::Paused, First::Playing);
    CAPTURE(static_cast<int>(first));
    SysmixTests::Context context;
    StalledSink sink;
    AudioRenderer renderer{context.system, sink};
    renderer.Start();
    REQUIRE(sink.streams.size() == 2);
    auto& stream = *sink.streams[1];
    Fill(stream);
    if (first == First::Playing) {
        sink.streams[0]->Start();
    }
    std::array lists{CommandList{0}, CommandList{0}};
    for (s32 session = first == First::Closed ? 1 : 0; session < 2; ++session) {
        auto& list = lists[session];
        renderer.SetCommandBuffer(session, reinterpret_cast<AudioCore::CpuAddr>(&list),
                                  sizeof(list), 2'000'000, 0, &*context.process, false);
    }
    if (first == First::Playing) {
        CHECK(Render(renderer));
        CHECK(stream.parked == 0);
    } else {
        renderer.Signal();
        CHECK(WaitFor([&] { return stream.parked == 1; }));
    }
    CHECK(StopsPromptly(renderer, stream));
}
