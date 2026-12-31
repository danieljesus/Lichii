// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <stop_token>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/service/nvdrv/devices/nvhost_ctrl.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/host1x_test_process.h"
#include "video_core/cdma_pusher.h"
#include "video_core/host1x/control.h"
#include "video_core/host1x/host1x.h"

namespace {

constexpr u32 SetClass(Tegra::ChClassId class_id) {
    return (static_cast<u32>(Tegra::ChSubmissionMode::SetClass) << 28) |
           (static_cast<u32>(class_id) << 6);
}

constexpr u32 Immediate(u32 method, u32 value) {
    return (static_cast<u32>(Tegra::ChSubmissionMode::Immediate) << 28) | (method << 16) | value;
}

/// Waits for something that takes no time unless a thread is stuck. That thread can't be joined, so
/// a failed REQUIRE would hang: end the run instead, so that regression is a failure, not a hang.
template <typename T>
void WaitOrAbort(const std::future<T>& done, const char* failure) {
    if (done.wait_for(std::chrono::seconds{5}) != std::future_status::ready) {
        std::fprintf(stderr, "%s in 5 s\n", failure);
        std::abort();
    }
}

} // namespace

TEST_CASE("Stopping Host1x's devices ends their work in flight and leaves them stopped",
          "[video_core][host1x_stop_devices]") {
    ScopedSystemTestContext context;
    Core::System system;
    SCOPE_EXIT {
        system.CoreTiming().Reset();
    };
    system.Initialize();
    // The application process the devices' threads read from; declared before Host1x, so their
    // threads end first.
    Tests::Host1xTestProcess process{system};
    auto host1x = std::make_unique<Tegra::Host1x::Host1x>(system);
    u8* const backing = process.Page();
    auto& memory = process.Memory();
    // Work in flight at shutdown: a list that waits in class Control for host syncpoint 7, which
    // nothing increments (the GPU or the device that would have is going away too), and then
    // increments syncpoint 9, which must not happen once the device is stopped.
    using Control = Tegra::Host1x::Control;
    const std::array<u32, 5> words{
        SetClass(Tegra::ChClassId::Control),
        Immediate(static_cast<u32>(Control::Method::LoadSyncptPayload32), 1),
        Immediate(static_cast<u32>(Control::Method::WaitSyncpt), 7),
        SetClass(Tegra::ChClassId::NvDec),
        Immediate(static_cast<u32>(Tegra::ThiMethod::IncSyncpt), 9),
    };
    std::memcpy(backing, words.data(), sizeof(words));
    const auto list = [&] {
        return Tegra::ChCommandHeaderList{memory, Tests::Host1xTestProcess::PageAddress,
                                          words.size()};
    };

    constexpr s32 nvdec_fd = 3;
    constexpr s32 vic_fd = 4;
    host1x->StartDevice(nvdec_fd, Tegra::Host1x::ChannelType::NvDec, 1);
    host1x->StartDevice(vic_fd, Tegra::Host1x::ChannelType::VIC, 2);
    host1x->PushEntries(nvdec_fd, list());
    // Long enough for the thread to reach the wait. If it has not, the stop ends the list before
    // the wait and the test passes without testing the wait; it never fails wrongly.
    std::this_thread::sleep_for(std::chrono::milliseconds{50});

    std::promise<void> stopped;
    auto done = stopped.get_future();
    std::jthread stopper{[&] {
        host1x->StopDevices();
        stopped.set_value();
    }};
    WaitOrAbort(done, "Stopping Host1x's devices did not return");
    CHECK_FALSE(host1x->HasDevice(nvdec_fd));
    CHECK_FALSE(host1x->HasDevice(vic_fd));
    CHECK(host1x->GetSyncpointManager().GetHostSyncpointValue(9) == 0);

    // Stopped devices refuse what comes late, a new device included; stopping again does nothing.
    host1x->PushEntries(nvdec_fd, list());
    host1x->StopDevice(vic_fd, Tegra::Host1x::ChannelType::VIC);
    host1x->StartDevice(nvdec_fd, Tegra::Host1x::ChannelType::NvDec, 1);
    CHECK_FALSE(host1x->HasDevice(nvdec_fd));
    host1x->StopDevices();
    CHECK_FALSE(host1x->HasDevice(nvdec_fd));
    CHECK_FALSE(host1x->HasDevice(vic_fd));
}

TEST_CASE("Stopping Host1x's devices waits for one that is already being stopped",
          "[video_core][host1x_stop_devices]") {
    // A service thread closes a video channel as the shutdown begins: the device is out of the
    // table, but its thread still runs an action of the services that the shutdown goes on to
    // destroy.
    ScopedSystemTestContext context;
    Core::System system;
    SCOPE_EXIT {
        system.CoreTiming().Reset();
    };
    system.Initialize();
    Tests::Host1xTestProcess process{system};
    auto host1x = std::make_unique<Tegra::Host1x::Host1x>(system);
    const std::array<u32, 2> words{
        SetClass(Tegra::ChClassId::NvDec),
        Immediate(static_cast<u32>(Tegra::ThiMethod::IncSyncpt), 9),
    };
    std::memcpy(process.Page(), words.data(), sizeof(words));
    std::promise<void> entered;
    std::promise<void> release;
    std::atomic<bool> action_done{};
    host1x->GetSyncpointManager().RegisterHostAction(9, 1, [&] {
        entered.set_value();
        release.get_future().wait();
        action_done = true;
    });
    constexpr s32 nvdec_fd = 3;
    host1x->StartDevice(nvdec_fd, Tegra::Host1x::ChannelType::NvDec, 1);
    host1x->PushEntries(nvdec_fd, Tegra::ChCommandHeaderList{process.Memory(),
                                                             Tests::Host1xTestProcess::PageAddress,
                                                             words.size()});
    WaitOrAbort(entered.get_future(), "The device's thread did not run its list");

    std::jthread closer{[&] { host1x->StopDevice(nvdec_fd, Tegra::Host1x::ChannelType::NvDec); }};
    // On a thread of its own: a device destroyed under the lock of the table would block it here.
    std::promise<void> taken_out;
    std::jthread watcher{[&] {
        while (host1x->HasDevice(nvdec_fd)) {
            std::this_thread::yield();
        }
        taken_out.set_value();
    }};
    WaitOrAbort(taken_out.get_future(),
                "HasDevice did not return false while the device was being stopped");
    std::atomic<bool> done_at_return{};
    std::promise<void> stopped;
    auto done = stopped.get_future();
    std::jthread stopper{[&] {
        host1x->StopDevices();
        done_at_return = action_done.load();
        stopped.set_value();
    }};
    // Only gives a stop that doesn't wait the time to return: a right one never does here.
    CHECK(done.wait_for(std::chrono::milliseconds{100}) == std::future_status::timeout);
    release.set_value();
    WaitOrAbort(done, "Stopping Host1x's devices did not return");
    CHECK(done_at_return);
}

TEST_CASE("An escalated nvdrv wait on a stopped device's syncpoint returns at shutdown",
          "[video_core][host1x_stop_devices]") {
    // ShutdownMainProcess's order: the stop is requested, then the devices are stopped. A thread
    // in nvhost_ctrl's escalated wait for a fence the dropped list would have reached must return,
    // or CloseServices waits for it forever.
    ScopedSystemTestContext context;
    Core::System system;
    SCOPE_EXIT {
        system.CoreTiming().Reset();
    };
    system.Initialize();
    Tests::Host1xTestProcess process{system};
    auto host1x = std::make_unique<Tegra::Host1x::Host1x>(system);
    // Waits in class Control for syncpoint 7, which nothing increments, then increments 9: the
    // fence the escalated wait is for.
    using Control = Tegra::Host1x::Control;
    const std::array<u32, 5> words{
        SetClass(Tegra::ChClassId::Control),
        Immediate(static_cast<u32>(Control::Method::LoadSyncptPayload32), 1),
        Immediate(static_cast<u32>(Control::Method::WaitSyncpt), 7),
        SetClass(Tegra::ChClassId::NvDec),
        Immediate(static_cast<u32>(Tegra::ThiMethod::IncSyncpt), 9),
    };
    std::memcpy(process.Page(), words.data(), sizeof(words));
    constexpr s32 nvdec_fd = 3;
    host1x->StartDevice(nvdec_fd, Tegra::Host1x::ChannelType::NvDec, 1);
    host1x->PushEntries(nvdec_fd, Tegra::ChCommandHeaderList{process.Memory(),
                                                             Tests::Host1xTestProcess::PageAddress,
                                                             words.size()});

    std::stop_source stop_event;
    std::mutex suspend_guard;
    std::promise<void> stalled;
    std::promise<bool> result;
    auto returned = result.get_future();
    std::jthread service{[&] {
        result.set_value(Service::Nvidia::Devices::WaitHostStalled(
            host1x->GetSyncpointManager(), 9, 1, stop_event.get_token(),
            [&] {
                std::unique_lock lock{suspend_guard};
                stalled.set_value();
                return lock;
            },
            [] {}));
    }};
    WaitOrAbort(stalled.get_future(), "The escalated wait did not stall the guest");
    stop_event.request_stop();
    host1x->StopDevices();
    WaitOrAbort(returned, "The escalated wait did not return at shutdown");
    // Not reached: the device's list was dropped, and the wait gave up on the stop.
    CHECK_FALSE(returned.get());
    CHECK(host1x->GetSyncpointManager().GetHostSyncpointValue(9) == 0);
}
