// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <thread>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/settings.h"
#include "core/core.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_thread.h"
#include "tests/core/system_test_context.h"
#include "video_core/control/channel_state.h"
#include "video_core/dma_pusher.h"
#include "video_core/gpu.h"
#include "video_core/gpu_split.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"

namespace {

class Window final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

/// Whether the environment turns the second thread off. Read as GpuSplit::MaybeStart reads it.
bool SplitTurnedOff() {
    const char* const mode = std::getenv("EDEN_NX2_SPLIT");
    return mode != nullptr && mode[0] != '1' && mode[0] != '2';
}

/// Two channels of an address space, with the GPU thread running. With `split`, a second thread
/// binds the channels, as it does for a Switch 2 game.
struct TwoChannels {
    using Channel = std::shared_ptr<Tegra::Control::ChannelState>;

    explicit TwoChannels(bool split) {
        Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
        REQUIRE(system.Initialize());
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &thread, nullptr).IsSuccess());
        system.Kernel().SetCurrentEmuThread(&thread);
        REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
        Tegra::g_nx2_ampere = split;
        memory = std::make_shared<Tegra::MemoryManager>(system);
        auto& gpu = system.GPU();
        gpu.InitAddressSpace(*memory);
        for (auto& channel : channels) {
            channel = gpu.AllocateChannel();
            channel->memory_manager = memory.get();
            gpu.InitChannel(*channel, 0);
        }
        if (split) {
            // The GPU thread is only split for this backend. The renderer stays the null one.
            Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Vulkan);
        }
        gpu.Start();
        bool active{};
        REQUIRE(gpu.RunOnGpuThreadSync([&] { active = VideoCommon::GpuSplit::Get().Active(); }));
        REQUIRE(active == split);
    }
    ~TwoChannels() {
        system.ShutdownMainProcess();
        system.Kernel().SetCurrentEmuThread(nullptr);
        system.Kernel().UnregisterKernelObject(&thread);
        Tegra::g_nx2_ampere = ampere;
        Settings::values.renderer_backend.SetValue(backend);
    }

    void Submit(const Channel& channel) {
        system.GPU().PushGPUEntries(channel->bind_id, Tegra::CommandList{});
    }

    const Settings::RendererBackend backend{Settings::values.renderer_backend.GetValue()};
    const bool ampere{Tegra::g_nx2_ampere.load()};
    ScopedSystemTestContext environment;
    Window window;
    Core::System system;
    Kernel::KThread thread{system.Kernel()};
    std::shared_ptr<Tegra::MemoryManager> memory;
    std::array<Channel, 2> channels;
};

} // Anonymous namespace

TEST_CASE("A command list runs with the engines of its channel", "[video_core][gpu_channel_list]") {
    const bool split = GENERATE(false, true);
    CAPTURE(split);
    if (split && SplitTurnedOff()) {
        SKIP("EDEN_NX2_SPLIT turns the second thread off");
    }
    TwoChannels f{split};
    auto& gpu = f.system.GPU();
    for (const size_t index : {0, 1, 1, 0, 1}) {
        CAPTURE(index);
        f.Submit(f.channels[index]);
        bool same{};
        // This runs in order after the list, on the thread that binds the channels.
        REQUIRE(gpu.RunOnGpuThreadSync(
            [&] { same = &gpu.Maxwell3D() == &f.channels[index]->payload->maxwell_3d; }));
        CHECK(same);
    }
}

TEST_CASE("Channels open while others submit", "[video_core][gpu_channel_list]") {
    const bool split = GENERATE(false, true);
    CAPTURE(split);
    if (split && SplitTurnedOff()) {
        SKIP("EDEN_NX2_SPLIT turns the second thread off");
    }
    TwoChannels f{split};
    auto& gpu = f.system.GPU();
    constexpr size_t NumOpened = 200;
    std::atomic_size_t submits{};
    std::atomic_bool opened{};
    f.Submit(f.channels[submits++ % 2]);
    std::thread guest{[&] {
        for (size_t i = 0; i < NumOpened; ++i) {
            const size_t before = submits;
            void(gpu.AllocateChannel());
            // Another list goes in before the next one opens, however the threads run.
            while (submits == before) {
                std::this_thread::yield();
            }
        }
        opened = true;
    }};
    while (!opened) {
        f.Submit(f.channels[submits % 2]);
        ++submits;
    }
    guest.join();
    CHECK(submits > NumOpened);
    REQUIRE(gpu.WaitForIdle());

    const auto all = gpu.Channels();
    REQUIRE(all.size() == NumOpened + 2);
    CHECK(all[0] == f.channels[0]);
    CHECK(all[1] == f.channels[1]);
    for (size_t i = 1; i < all.size(); ++i) {
        CHECK(all[i - 1]->bind_id < all[i]->bind_id);
    }
}
