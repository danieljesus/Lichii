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
#include <variant>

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
    // A join that never returns would leave REQUIRE to throw and the jthread's destructor to wait
    // for it forever: end the run instead, so that regression is a failure, not a hang.
    if (done.wait_for(std::chrono::seconds{5}) != std::future_status::ready) {
        std::fputs("Stopping Host1x's devices did not return in 5 s\n", stderr);
        std::abort();
    }
    CHECK(std::holds_alternative<std::monostate>(host1x->devices[nvdec_fd]));
    CHECK(std::holds_alternative<std::monostate>(host1x->devices[vic_fd]));
    CHECK(host1x->GetSyncpointManager().GetHostSyncpointValue(9) == 0);

    // Stopped devices refuse what comes late, a new device included; stopping again does nothing.
    host1x->PushEntries(nvdec_fd, list());
    host1x->StopDevice(vic_fd, Tegra::Host1x::ChannelType::VIC);
    host1x->StartDevice(nvdec_fd, Tegra::Host1x::ChannelType::NvDec, 1);
    CHECK(std::holds_alternative<std::monostate>(host1x->devices[nvdec_fd]));
    host1x->StopDevices();
    CHECK(std::holds_alternative<std::monostate>(host1x->devices[nvdec_fd]));
    CHECK(std::holds_alternative<std::monostate>(host1x->devices[vic_fd]));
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
    std::atomic<bool> stalled{};
    std::promise<bool> result;
    auto returned = result.get_future();
    std::jthread service{[&] {
        result.set_value(Service::Nvidia::Devices::WaitHostStalled(
            host1x->GetSyncpointManager(), 9, 1, stop_event.get_token(),
            [&] {
                std::unique_lock lock{suspend_guard};
                stalled = true;
                return lock;
            },
            [] {}));
    }};
    while (!stalled) {
        std::this_thread::yield();
    }
    REQUIRE(std::holds_alternative<Tegra::Host1x::Nvdec>(host1x->devices[nvdec_fd]));
    stop_event.request_stop();
    host1x->StopDevices();
    if (returned.wait_for(std::chrono::seconds{5}) != std::future_status::ready) {
        std::fputs("The escalated wait did not return at shutdown in 5 s\n", stderr);
        std::abort();
    }
    // Not reached: the wait gave up on the stop, and the device holding the list is gone.
    CHECK_FALSE(returned.get());
    CHECK(std::holds_alternative<std::monostate>(host1x->devices[nvdec_fd]));
    // What the list was parked on comes now: a device still running would go on to the fence.
    // The sleep gives one time to; a slow one would pass wrongly, never fail wrongly.
    host1x->GetSyncpointManager().IncrementHost(7);
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    CHECK(host1x->GetSyncpointManager().GetHostSyncpointValue(9) == 0);
}
