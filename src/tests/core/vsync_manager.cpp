// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <latch>
#include <optional>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/os/event.h"
#include "core/hle/service/vi/vsync_manager.h"
#include "tests/core/system_test_context.h"

namespace {

using namespace std::chrono_literals;

/// A kernel whose guest cores don't run, and a dummy thread of it for the caller.
struct KernelEnvironment {
    KernelEnvironment() {
        REQUIRE(system.Initialize());
        // The kernel's objects need a thread before the kernel can make one.
        bootstrap.emplace(system.Kernel());
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &*bootstrap, nullptr).IsSuccess());
        system.Kernel().SetCurrentEmuThread(&*bootstrap);
        system.Kernel().Initialize();
    }

    ~KernelEnvironment() {
        auto& kernel = system.Kernel();
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&*bootstrap);
    }

    bool IsSignaled(Service::Event& event) {
        Kernel::KScopedSchedulerLock lock{system.Kernel()};
        return event.GetHandle()->IsSignaled(system.Kernel());
    }

    ScopedSystemTestContext environment;
    Core::System system;
    std::optional<Kernel::KThread> bootstrap;
};

} // Anonymous namespace

TEST_CASE("Unlinking a vsync event waits for the vsync that is signalling", "[core][vi]") {
    KernelEnvironment environment;
    auto& kernel = environment.system.Kernel();
    Service::KernelHelpers::ServiceContext context{environment.system, "VsyncManagerTest"};
    Service::Event signalled{context};
    Service::Event unlinked{context};
    Service::VI::VsyncManager manager;
    REQUIRE(manager.LinkVsyncEvent(&signalled));
    REQUIRE(manager.LinkVsyncEvent(&unlinked));

    // Holds the vsync inside the first event's signal.
    std::latch inside{1};
    std::latch resume{1};
    signalled.GetHandle()->GetParent()->SetSignalCallback([&] {
        inside.count_down();
        resume.wait();
    });
    std::atomic<bool> returned{false};
    bool removed = false;
    bool returned_early = false;
    {
        std::jthread vsync{[&] { manager.SignalVsync(kernel); }};
        inside.wait();
        std::jthread closing{[&] {
            removed = manager.UnlinkVsyncEvent(&unlinked);
            returned = true;
        }};
        // Long enough for the thread to get there. Too short only hides the fault.
        std::this_thread::sleep_for(100ms);
        returned_early = returned;
        resume.count_down();
    }
    CHECK_FALSE(returned_early);
    CHECK(returned);
    CHECK(removed);
    CHECK_FALSE(manager.UnlinkVsyncEvent(&unlinked));

    unlinked.Clear(kernel);
    signalled.GetHandle()->GetParent()->SetSignalCallback({});
    signalled.Clear(kernel);
    manager.SignalVsync(kernel);
    CHECK(environment.IsSignaled(signalled));
    CHECK_FALSE(environment.IsSignaled(unlinked));
}

// For ThreadSanitizer and AddressSanitizer too: the events are freed while vsyncs go on.
TEST_CASE("Vsync events come and go while others are signalled", "[core][vi]") {
    KernelEnvironment environment;
    auto& kernel = environment.system.Kernel();
    Service::KernelHelpers::ServiceContext context{environment.system, "VsyncManagerTest"};
    Service::Event kept{context};
    Service::VI::VsyncManager manager;
    REQUIRE(manager.LinkVsyncEvent(&kept));

    int late_signals = 0;
    std::latch running{1};
    {
        std::jthread vsync{[&](std::stop_token token) {
            manager.SignalVsync(kernel);
            running.count_down();
            while (!token.stop_requested()) {
                manager.SignalVsync(kernel);
                std::this_thread::yield();
            }
        }};
        // On a busy machine all rounds could otherwise end before the first vsync.
        running.wait();
        for (int round = 0; round < 2000; ++round) {
            Service::Event event{context};
            manager.LinkVsyncEvent(&event);
            std::this_thread::yield();
            manager.UnlinkVsyncEvent(&event);
            event.Clear(kernel);
            std::this_thread::yield();
            late_signals += environment.IsSignaled(event) ? 1 : 0;
        }
    }
    CHECK(late_signals == 0);
    CHECK(environment.IsSignaled(kept));
}
