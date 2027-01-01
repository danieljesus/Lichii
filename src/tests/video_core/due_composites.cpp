// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <latch>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/null_rasterizer.h"
#include "video_core/due_composites.h"
#include "video_core/gpu.h"
#include "video_core/gpu_split.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/syncpoint_manager.h"
#include "video_core/renderer_base.h"

using Tegra::Host1x::SyncpointManager;
using VideoCommon::DueComposites;

namespace {

// Stands in for the GPU thread: runs posted work in order, as TickWork runs sync requests.
class Owner {
public:
    Owner() : thread{[this] { Loop(); }} {}
    ~Owner() {
        Post({});
        thread.join();
    }

    void Post(std::function<void()> work) {
        std::scoped_lock lk{mutex};
        queue.push_back(std::move(work));
        cv.notify_one();
    }

    // Returns once everything posted before it ran.
    void Sync() {
        std::mutex done_mutex;
        std::condition_variable done_cv;
        bool done = false;
        Post([&] {
            std::scoped_lock lk{done_mutex};
            done = true;
            done_cv.notify_one();
        });
        std::unique_lock lk{done_mutex};
        done_cv.wait(lk, [&] { return done; });
    }

    std::thread::id Id() const {
        return thread.get_id();
    }

private:
    void Loop() {
        while (true) {
            std::function<void()> work;
            {
                std::unique_lock lk{mutex};
                cv.wait(lk, [this] { return !queue.empty(); });
                work = std::move(queue.front());
                queue.pop_front();
            }
            if (!work) {
                return;
            }
            work();
        }
    }

    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::function<void()>> queue;
    std::thread thread;
};

// A present of one layer at `address`, its fence (id, value) registered from the owner as
// GPU::RequestComposite does, routed as its executer routes it.
struct Presents {
    SyncpointManager syncpoints;
    DueComposites due;
    Owner owner;
    std::mutex shown_mutex;
    std::vector<DAddr> shown;
    std::vector<std::thread::id> threads;
    // Each present's completion: its address, the composites shown by then, and its thread.
    std::vector<std::pair<DAddr, size_t>> done;
    std::vector<std::thread::id> done_threads;
    std::atomic<int> compositing{};
    std::atomic<int> overlaps{};

    void Composite(const DueComposites::Layers& layers) {
        if (compositing.fetch_add(1) != 0) {
            overlaps.fetch_add(1);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
        {
            std::scoped_lock lk{shown_mutex};
            shown.push_back(layers[0].address);
            threads.push_back(std::this_thread::get_id());
        }
        compositing.fetch_sub(1);
    }

    void Present(DAddr address, u32 id, u32 value) {
        owner.Post([this, address, id, value] {
            const DueComposites::Layers layers{Tegra::FramebufferConfig{.address = address}};
            syncpoints.RegisterGuestAction(id, value, [this, layers] {
                const auto composite = [this](const DueComposites::Layers& due_layers) {
                    Composite(due_layers);
                };
                due.Reached(
                    layers, std::this_thread::get_id() == owner.Id(), composite,
                    [this, composite] { owner.Post([this, composite] { due.Run(composite); }); },
                    [this, address = layers[0].address] {
                        std::scoped_lock lk{shown_mutex};
                        done.emplace_back(address, shown.size());
                        done_threads.push_back(std::this_thread::get_id());
                    });
            });
        });
        owner.Sync();
    }
};

class HeadlessWindow final : public Core::Frontend::EmuWindow {
public:
    HeadlessWindow() {
        window_info.type = Core::Frontend::WindowSystemType::Headless;
        UpdateCurrentFramebufferLayout(64, 64);
    }
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

class ThrowingRenderer final : public VideoCore::RendererBase {
public:
    ThrowingRenderer(Core::Frontend::EmuWindow& window, unsigned& composites_)
        : RendererBase{window, window.CreateSharedContext()}, composites{composites_} {}
    void Composite(std::span<const Tegra::FramebufferConfig>) override {
        ++composites;
        throw std::runtime_error{"composite failed"};
    }
    std::vector<u8> GetAppletCaptureBuffer() override {
        return {};
    }
    VideoCore::RasterizerInterface* ReadRasterizer() override {
        return &rasterizer;
    }
    [[nodiscard]] std::string GetDeviceVendor() const override {
        return "Test";
    }

private:
    NullRasterizer rasterizer;
    unsigned& composites;
};

} // Anonymous namespace

TEST_CASE("A composite that throws stops the presents due without throwing",
          "[video_core][due_composites]") {
    for (const bool owner : {true, false}) {
        CAPTURE(owner);
        SyncpointManager syncpoints;
        DueComposites due;
        unsigned attempts{};
        unsigned completed{};
        unsigned posted{};
        const auto composite = [&](const DueComposites::Layers&) {
            ++attempts;
            throw std::runtime_error{"VK_ERROR_FORMAT_NOT_SUPPORTED"};
        };
        const auto reach = [&] {
            due.Reached({}, owner, composite, [&] { ++posted; }, [&] { ++completed; });
        };
        syncpoints.RegisterGuestAction(5, 1, reach);
        syncpoints.RegisterGuestAction(5, 2, reach);
        CHECK_NOTHROW(syncpoints.IncrementGuest(5));
        CHECK_NOTHROW(syncpoints.IncrementGuest(5));
        CHECK(posted == (owner ? 0 : 2));
        for (unsigned i = 0; i < posted; ++i) {
            CHECK_NOTHROW(due.Run(composite));
        }
        CHECK(attempts == 1);
        CHECK(completed == 0);
    }
}

TEST_CASE("A failed composite reports its reason once and drops later presents",
          "[video_core][due_composites]") {
    for (const bool owner : {true, false}) {
        CAPTURE(owner);
        SyncpointManager syncpoints;
        std::vector<std::string> failures;
        DueComposites due{[&](std::string_view reason) { failures.emplace_back(reason); }};
        unsigned attempts{};
        unsigned completed{};
        unsigned posted{};
        const auto composite = [&](const DueComposites::Layers&) {
            ++attempts;
            throw std::runtime_error{"VK_ERROR_FORMAT_NOT_SUPPORTED"};
        };
        const auto reach = [&] {
            due.Reached({}, owner, composite, [&] { ++posted; }, [&] { ++completed; });
        };
        syncpoints.RegisterGuestAction(5, 1, reach);
        syncpoints.RegisterGuestAction(5, 2, reach);
        CHECK_NOTHROW(syncpoints.IncrementGuest(5));
        CHECK_NOTHROW(syncpoints.IncrementGuest(5));
        CHECK(posted == (owner ? 0 : 2));
        for (unsigned i = 0; i < posted; ++i) {
            CHECK_NOTHROW(due.Run(composite));
        }
        CHECK(attempts == 1);
        CHECK(completed == 0);
        CHECK(failures == std::vector<std::string>{"VK_ERROR_FORMAT_NOT_SUPPORTED"});
    }
}

TEST_CASE("A composite that throws a non-standard exception reports it as unknown",
          "[video_core][due_composites]") {
    std::vector<std::string> failures;
    DueComposites due{[&](std::string_view reason) { failures.emplace_back(reason); }};
    const auto composite = [](const DueComposites::Layers&) { throw 7; };
    CHECK_NOTHROW(due.Reached({}, true, composite, [] {}, [] {}));
    CHECK(failures == std::vector<std::string>{"unknown exception"});
}

TEST_CASE("A failed composite keeps an active sync request's waiter until its action ends",
          "[video_core][due_composites][gpu_sync_request]") {
    ScopedSystemTestContext context;
    const auto backend = Settings::values.renderer_backend.GetValue();
    const auto async = Settings::values.use_asynchronous_gpu_emulation.GetValue();
    SCOPE_EXIT {
        Settings::values.renderer_backend.SetValue(backend);
        Settings::values.use_asynchronous_gpu_emulation.SetValue(async);
    };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.use_asynchronous_gpu_emulation.SetValue(true);

    HeadlessWindow window;
    Core::System system;
    REQUIRE(system.Initialize());
    REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
    SCOPE_EXIT {
        system.ShutdownMainProcess();
    };
    unsigned stops{};
    system.RegisterExitCallback([&] { ++stops; });
    unsigned composites{};
    system.GPU().BindRenderer(std::make_unique<ThrowingRenderer>(window, composites));
    system.GPU().Start();

    unsigned completions{};
    system.GPU().RequestComposite({Tegra::FramebufferConfig{.address = 0x1000}},
                                  {Service::Nvidia::NvFence{.id = 5, .value = 1}},
                                  [&] { ++completions; });
    REQUIRE(system.GPU().WaitForComposite());

    std::latch action_started{1};
    std::latch action_release{1};
    std::latch thread_release{1};
    std::atomic<bool> returned{};
    std::atomic<bool> action_finished{};
    bool operation_succeeded = true;
    std::thread waiter{[&] {
        operation_succeeded = system.GPU().RunOnGpuThreadSync([&] {
            action_started.count_down();
            action_release.wait();
            action_finished.store(true);
        });
        returned.store(true);
        thread_release.wait();
    }};
    action_started.wait();

    std::thread fence_thread{[&] {
        VideoCommon::GpuSplit::MarkGpuThread();
        system.Host1x().GetSyncpointManager().IncrementGuest(5);
    }};
    fence_thread.join();
    for (int i = 0; i < 20 && !returned.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    const bool early = returned.load();
    action_release.count_down();
    thread_release.count_down();
    waiter.join();

    CHECK_FALSE(early);
    CHECK(action_finished.load());
    CHECK_FALSE(operation_succeeded);
    CHECK(composites == 1);
    CHECK(stops == 1);
    CHECK(completions == 0);
    CHECK(system.GPU().HasSyncRequestFailed());
}

TEST_CASE("A composite that throws stops the GPU instead of escaping the fence callback",
          "[video_core][due_composites][gpu_sync_request]") {
    ScopedSystemTestContext context;
    const auto backend = Settings::values.renderer_backend.GetValue();
    const auto async = Settings::values.use_asynchronous_gpu_emulation.GetValue();
    SCOPE_EXIT {
        Settings::values.renderer_backend.SetValue(backend);
        Settings::values.use_asynchronous_gpu_emulation.SetValue(async);
    };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.use_asynchronous_gpu_emulation.SetValue(false);

    HeadlessWindow window;
    Core::System system;
    REQUIRE(system.Initialize());
    REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
    SCOPE_EXIT {
        system.ShutdownMainProcess();
    };
    unsigned stops{};
    system.RegisterExitCallback([&] { ++stops; });
    unsigned composites{};
    system.GPU().BindRenderer(std::make_unique<ThrowingRenderer>(window, composites));
    system.GPU().Start();

    unsigned completions{};
    system.GPU().RequestComposite({Tegra::FramebufferConfig{.address = 0x1000}},
                                  {Service::Nvidia::NvFence{.id = 5, .value = 1}},
                                  [&] { ++completions; });

    std::string escaped;
    std::thread fence_thread{[&] {
        VideoCommon::GpuSplit::MarkGpuThread();
        try {
            system.Host1x().GetSyncpointManager().IncrementGuest(5);
        } catch (const std::exception& e) {
            escaped = e.what();
        }
    }};
    fence_thread.join();

    CHECK(escaped.empty());
    CHECK(composites == 1);
    CHECK(stops == 1);
    CHECK(completions == 0);
    CHECK(system.GPU().HasSyncRequestFailed());
    CHECK_FALSE(system.GPU().WaitForComposite());
}

TEST_CASE("A present fence a service thread signals composites on the owner",
          "[video_core][due_composites]") {
    Presents presents;
    presents.Present(0x1000, 5, 1);
    std::thread service{[&] { presents.syncpoints.IncrementGuest(5); }};
    service.join();
    presents.owner.Sync();
    REQUIRE(presents.shown == std::vector<DAddr>{0x1000});
    REQUIRE(presents.threads[0] == presents.owner.Id());
}

TEST_CASE("Composites keep the order their fences were reached", "[video_core][due_composites]") {
    Presents presents;
    presents.Present(0x1000, 5, 1);
    presents.Present(0x2000, 6, 1);
    // The owner reaches the second fence before it runs the first one's hand-off.
    std::atomic<bool> first_reached{};
    presents.owner.Post([&] {
        while (!first_reached.load()) {
            std::this_thread::yield();
        }
        presents.syncpoints.IncrementGuest(6);
    });
    std::thread service{[&] {
        presents.syncpoints.IncrementGuest(5);
        first_reached.store(true);
    }};
    service.join();
    presents.owner.Sync();
    REQUIRE(presents.shown == std::vector<DAddr>{0x1000, 0x2000});
    REQUIRE(presents.threads[0] == presents.owner.Id());
    REQUIRE(presents.threads[1] == presents.owner.Id());
}

TEST_CASE("Fences two service threads reach together never overlap composites",
          "[video_core][due_composites]") {
    Presents presents;
    constexpr u32 Count = 16;
    for (u32 i = 0; i < Count; ++i) {
        presents.Present(0x1000 * (i + 1), i % 2 == 0 ? 5 : 6, i / 2 + 1);
    }
    std::thread first{[&] {
        for (u32 i = 0; i < Count / 2; ++i) {
            presents.syncpoints.IncrementGuest(5);
        }
    }};
    std::thread second{[&] {
        for (u32 i = 0; i < Count / 2; ++i) {
            presents.syncpoints.IncrementGuest(6);
        }
    }};
    first.join();
    second.join();
    presents.owner.Sync();
    REQUIRE(presents.shown.size() == Count);
    REQUIRE(presents.overlaps.load() == 0);
    for (const auto thread : presents.threads) {
        REQUIRE(thread == presents.owner.Id());
    }
}

TEST_CASE("A present's completion runs on the owner after its composite",
          "[video_core][due_composites]") {
    Presents presents;
    presents.Present(0x1000, 5, 1);
    presents.Present(0x2000, 5, 2);
    REQUIRE(presents.done.empty());
    std::thread service{[&] {
        presents.syncpoints.IncrementGuest(5);
        presents.syncpoints.IncrementGuest(5);
    }};
    service.join();
    presents.owner.Sync();
    using Done = std::pair<DAddr, size_t>;
    REQUIRE(presents.done == std::vector<Done>{{0x1000, 1}, {0x2000, 2}});
    for (const auto thread : presents.done_threads) {
        REQUIRE(thread == presents.owner.Id());
    }
}
