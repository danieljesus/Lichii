// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <thread>

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__OPENORBIS__)
#include <signal.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/cpu_manager.h"
#include "core/device_memory.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/svc.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/caps/caps_manager.h"
#include "core/hle/service/caps/caps_su.h"
#include "core/hle/service/glue/time/static.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/sm/sm.h"
#include "tests/common/host_memory_test_access.h"
#include "tests/common/restore_eden_path.h"
#include "tests/common/test_log.h"
#include "tests/core/sleeping_nro.h"
#include "tests/core/system_test_context.h"
#include "video_core/gpu.h"
#include "video_core/renderer_base.h"

using Tests::HeadlessWindow;
using Tests::SleepingNro;

namespace {

/// Runs `service` on a guest core next to a sleeping game, which is stopped after 200 ms.
void RunNextToGame(bool multicore, std::function<void(Core::System&)> service) {
    ScopedSystemTestContext environment;
    const auto path = environment.Directory() / "sleep.nro";
    const auto nro = SleepingNro();
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(nro.data()),
                                                static_cast<std::streamsize>(nro.size()));
    Settings::values.use_multi_core.SetValue(multicore);
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);

    Core::System system;
    REQUIRE(system.Initialize());
    HeadlessWindow window;
    Service::AM::FrontendAppletParameters params{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
    REQUIRE(system.Load(window, Common::FS::PathToUTF8String(path), params) ==
            Core::SystemResultStatus::Success);

    system.Kernel().RunOnGuestCoreProcess("test", [&] { service(system); });
    system.GPU().Start();
    system.GetCpuManager().OnGpuReady();
    system.Run();
    std::this_thread::sleep_for(std::chrono::milliseconds{200});
    system.ShutdownMainProcess();
}

} // namespace

TEST_CASE("A screenshot readback can finish after caps:su and its game are gone",
          "[core][caps][screenshot]") {
    using namespace Service::Capture;
    using namespace std::chrono_literals;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    const auto sink = Settings::values.sink_id.GetValue();
    const auto screenshots = Common::FS::GetEdenPath(Common::FS::EdenPath::ScreenshotsDir);
    SCOPE_EXIT {
        Settings::values.renderer_backend.SetValue(backend);
        Settings::values.sink_id.SetValue(sink);
        Tests::RestoreEdenPath(Common::FS::EdenPath::ScreenshotsDir, screenshots);
    };
    const auto output = environment.Directory() / "shots";
    REQUIRE(std::filesystem::create_directory(output));
    Common::FS::SetEdenPath(Common::FS::EdenPath::ScreenshotsDir, output);
    Settings::values.use_multi_core.SetValue(true);
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);
    const auto path = environment.Directory() / "sleep.nro";
    const auto nro = SleepingNro();
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(nro.data()),
                                                static_cast<std::streamsize>(nro.size()));

    HeadlessWindow window;
    Core::System system;
    REQUIRE(system.Initialize());
    Service::AM::FrontendAppletParameters params{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
    REQUIRE(system.Load(window, Common::FS::PathToUTF8String(path), params) ==
            Core::SystemResultStatus::Success);
    system.GPU().Start();
    system.GetCpuManager().OnGpuReady();
    system.Run();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!system.ServiceManager().GetService<Service::Glue::Time::StaticService>("time:u")) {
        if (std::chrono::steady_clock::now() >= deadline) {
            system.ShutdownMainProcess();
            FAIL("The guest clock did not start");
        }
        std::this_thread::sleep_for(10ms);
    }

    auto released = std::make_shared<std::promise<void>>();
    auto done = released->get_future();
    auto album = std::shared_ptr<AlbumManager>{new AlbumManager{system}, [released](auto* ptr) {
        delete ptr;
        released->set_value();
    }};
    auto service = std::make_shared<IScreenShotApplicationService>(system, std::move(album));
    service->CaptureAndSaveScreenshot(AlbumReportOption::Disable);
    auto& request = system.Renderer().Settings();
    auto* destination = static_cast<u8*>(request.screenshot_bits);
    auto complete = request.screenshot_complete_callback;
    service.reset();
    system.ShutdownMainProcess();
    REQUIRE(destination != nullptr);
    REQUIRE(complete);
    REQUIRE(done.wait_for(0s) == std::future_status::timeout);
    std::memset(destination, 0x7f, 1280 * 720 * 4);
    complete(false);
    complete = {};
    REQUIRE(done.wait_for(5s) == std::future_status::ready);
    REQUIRE_FALSE(std::filesystem::is_empty(output));
}

// The button asks for a screenshot on the window's thread, while a game stops on another one.
TEST_CASE("A game that stops keeps its renderer until a screenshot request is done with it",
          "[core][screenshot]") {
    using namespace std::chrono_literals;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    Tests::InitializeTestLog();
    Common::Log::SetGlobalFilter(Common::Log::Filter{Common::Log::Level::Info});
    Common::Log::SetRingCapacity(0);
    Common::Log::SetRingCapacity(1024);
    SCOPE_EXIT {
        Common::Log::SetRingCapacity(0);
        Common::Log::Filter filter;
        filter.ParseFilterString(Settings::values.log_filter.GetValue());
        Common::Log::SetGlobalFilter(filter);
        Settings::values.renderer_backend.SetValue(backend);
    };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    HeadlessWindow window;
    Core::System system;
    REQUIRE(system.Initialize());
    CHECK_FALSE(system.HoldRenderer());
    REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);

    auto renderer = system.HoldRenderer();
    CHECK(renderer);
    std::atomic<bool> stopped{false};
    std::jthread stop{[&] {
        system.RegisterHostThread();
        system.ShutdownMainProcess();
        stopped = true;
    }};
    // The stop says so in the log when it has to wait for the renderer.
    const auto waits = [] {
        return std::ranges::any_of(Common::Log::ReadRing(0), [](const auto& line) {
            return line.text.find("users of the game's state") != std::string::npos;
        });
    };
    while (!stopped && !waits()) {
        std::this_thread::sleep_for(1ms);
    }
    CHECK_FALSE(stopped);
    CHECK_FALSE(system.HoldRenderer());
    if (renderer && !stopped) {
        CHECK(renderer->RequestScreenshot(nullptr, [](bool) {}, window.GetFramebufferLayout()));
    }
    renderer.reset();
    stop.join();
    CHECK(stopped);
    CHECK_FALSE(system.HoldRenderer());
}

// A service cut short keeps its locks and callbacks, which the next game then runs into.
TEST_CASE("Stopping a game lets the services on the guest cores return", "[core][kernel]") {
    bool returned = false;
    RunNextToGame(true, [&returned](Core::System& system) {
        Service::ServerManager::RunServer(std::make_unique<Service::ServerManager>(system));
        // As a service that waits for another one while it frees its objects.
        Kernel::Svc::SleepThread(system, 50'000'000);
        returned = true;
    });
    CHECK(returned);
}

// It registers on the service manager, and its server on the kernel, which the stop then freed.
TEST_CASE("Stopping a game waits for services that still start", "[core][kernel]") {
    ScopedSystemTestContext environment;
    const auto path = environment.Directory() / "sleep.nro";
    const auto nro = SleepingNro();
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(nro.data()),
                                                static_cast<std::streamsize>(nro.size()));
    Settings::values.use_multi_core.SetValue(true);
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);

    Core::System system;
    REQUIRE(system.Initialize());
    HeadlessWindow window;
    Service::AM::FrontendAppletParameters params{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
    REQUIRE(system.Load(window, Common::FS::PathToUTF8String(path), params) ==
            Core::SystemResultStatus::Success);

    SECTION("On a host thread, before the guest cores run") {
        std::atomic<bool> returned{};
        system.Kernel()
            .RunOnHostCoreProcess("test",
                                  [&] {
                                      auto server = std::make_unique<Service::ServerManager>(system);
                                      std::this_thread::sleep_for(std::chrono::milliseconds{300});
                                      server->RegisterNamedService(
                                          "test", Service::SessionRequestHandlerPtr{});
                                      Service::ServerManager::RunServer(std::move(server));
                                      returned = true;
                                  })
            .detach();
        system.ShutdownMainProcess();
        CHECK(returned);
    }
    SECTION("On the guest cores, while it uses the server of another one") {
        std::atomic<bool> first_returned{};
        std::atomic<bool> second_started{};
        bool first_ran = false;
        system.Kernel().RunOnGuestCoreProcess("first", [&] {
            Service::ServerManager::RunServer(std::make_unique<Service::ServerManager>(system));
            first_returned = true;
        });
        system.Kernel().RunOnGuestCoreProcess("second", [&] {
            second_started = true;
            Kernel::Svc::SleepThread(system, 200'000'000);
            first_ran = !first_returned;
            Service::ServerManager::RunServer(std::make_unique<Service::ServerManager>(system));
        });
        system.GPU().Start();
        system.GetCpuManager().OnGpuReady();
        system.Run();
        while (!second_started) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        system.ShutdownMainProcess();
        CHECK(first_ran);
    }
}

TEST_CASE("A game the host has no memory to start is refused instead of never running",
          "[core][kernel][host_memory_commit]") {
    ScopedSystemTestContext environment;
    const auto path = environment.Directory() / "sleep.nro";
    const auto nro = SleepingNro();
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(nro.data()),
                                                static_cast<std::streamsize>(nro.size()));
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);

    Core::System system;
    REQUIRE(system.Initialize());
    HeadlessWindow window;
    Service::AM::FrontendAppletParameters params{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
    const auto stop = [&system] {
        system.GPU().Start();
        system.GetCpuManager().OnGpuReady();
        system.Run();
        system.ShutdownMainProcess();
    };
    auto& buffer = system.DeviceMemory().buffer;
    // Enough for the kernel and the program, as after a game that used up the rest.
    Common::HostMemoryTestAccess::SetCommitRoom(buffer, size_t{64} << 20);
    const auto refused = system.Load(window, Common::FS::PathToUTF8String(path), params);
    if (refused == Core::SystemResultStatus::Success) {
        stop();
    }
    REQUIRE(refused == Core::SystemResultStatus::ErrorMemoryAllocation);
    CHECK_FALSE(system.IsPoweredOn());

    Common::HostMemoryTestAccess::SetCommitRoom(
        buffer, Common::HostMemoryTestAccess::UnlimitedCommitRoom);
    REQUIRE(system.Load(window, Common::FS::PathToUTF8String(path), params) ==
            Core::SystemResultStatus::Success);
    stop();
}

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__OPENORBIS__)
// Each core has a host thread, and only the one that made the first JIT had a signal stack.
TEST_CASE("The host threads of the guest cores have a signal stack", "[core][kernel]") {
    const auto previous = Settings::values.cpu_backend.GetValue();
    SCOPE_EXIT {
        Settings::values.cpu_backend.SetValue(previous);
    };
    // Native execution installs one of its own.
    Settings::values.cpu_backend.SetValue(Settings::CpuBackend::Dynarmic);
    const bool multicore = GENERATE(true, false);
    CAPTURE(multicore);
    stack_t stack{};
    stack.ss_flags = SS_DISABLE;
    RunNextToGame(multicore, [&stack](Core::System&) { sigaltstack(nullptr, &stack); });
    CHECK((stack.ss_flags & SS_DISABLE) == 0);
}
#endif
