// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/cpu_manager.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_scoped_lock.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/svc.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/hid/hid_server.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/sm/sm.h"
#include "core/memory.h"
#include "hid_core/resource_manager.h"
#include "hid_core/resources/six_axis/seven_six_axis.h"
#include "tests/core/system_test_context.h"
#include "video_core/gpu.h"

namespace {

constexpr u64 HeapSize = 0x200000;
constexpr u8 Untouched = 0xA5;

class HeadlessWindow final : public Core::Frontend::EmuWindow {
public:
    HeadlessWindow() {
        UpdateCurrentFramebufferLayout(1280, 720);
    }
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return true;
    }
};

/// An NRO that sleeps in a loop.
std::vector<u8> SleepingNro() {
    std::vector<u8> nro(0x3000);
    const auto put = [&nro](size_t offset, u32 value) {
        std::memcpy(nro.data() + offset, &value, sizeof(value));
    };
    put(0x00, 0x14000020); // b #0x80
    std::memcpy(nro.data() + 0x10, "NRO0", 4);
    put(0x18, 0x3000);
    for (u32 segment = 0; segment < 3; ++segment) {
        put(0x20 + segment * 8, segment * 0x1000);
        put(0x24 + segment * 8, 0x1000);
    }
    put(0x80, 0xD2807D00); // mov x0, #1000
    put(0x84, 0xD4000161); // svc #0xb (SleepThread)
    put(0x88, 0x17FFFFFE); // b #0x80
    return nro;
}

/// Memory of a program that the sensor can write to.
class SensorMemory {
public:
    explicit SensorMemory(Kernel::KProcess& process_) : process{process_} {
        Kernel::KProcessAddress start{};
        if (process.GetPageTable().SetMaxHeapSize(HeapSize).IsSuccess() &&
            process.GetPageTable().SetHeapSize(&start, HeapSize).IsSuccess()) {
            address = GetInteger(start);
        }
    }

    /// Whether an update of the sensor writes here.
    bool IsWritten(Core::System& system, Service::HID::SevenSixAxis& sensor) {
        std::array<u8, 0x1000> bytes;
        bytes.fill(Untouched);
        process.GetMemory().WriteBlock(address, bytes.data(), bytes.size());
        sensor.OnUpdate(system.CoreTiming());
        process.GetMemory().ReadBlock(address, bytes.data(), bytes.size());
        return std::ranges::any_of(bytes, [](u8 byte) { return byte != Untouched; });
    }

    Kernel::KProcess& process;
    u64 address{};
};

/// A process has no thread until it runs, and it's another service that starts the program.
Kernel::KThread* WaitForFirstThread(Core::System& system, Kernel::KProcess& process) {
    for (int i = 0; i < 1000; ++i) {
        {
            Kernel::KScopedLightLock lock{process.GetListLock()};
            if (!process.GetThreadList().empty()) {
                return &process.GetThreadList().front();
            }
        }
        Kernel::Svc::SleepThread(system, 10'000'000);
    }
    return nullptr;
}

/// Finalizes the sensor as a thread's program does, and returns the result.
u32 Finalize(Core::System& system, Service::HID::IHidServer& hid, Kernel::KThread& thread) {
    auto& kernel = system.Kernel();
    Service::ServerManager server{system};
    server.SkipLoop();
    std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
    IPC::CommandHeader header{};
    header.type.Assign(IPC::CommandType::Request);
    header.data_size.Assign(12);
    header.enable_handle_descriptor.Assign(1);
    std::memcpy(words.data(), &header, sizeof(header));
    words[2] = 1;          // Sends the process id, which the kernel fills in
    words[8] = 0x49434653; // SFCI
    words[10] = 307;
    Service::HLERequestContext request{kernel, system.ApplicationMemory(), nullptr, &thread};
    // The request doesn't keep it alive.
    const auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    request.SetSessionRequestManager(manager);
    if (const Result result = request.PopulateFromIncomingCommandBuffer(words.data());
        result.IsError()) {
        return result.raw;
    }
    hid.InvokeRequest(request);
    return request.CommandBuffer()[6];
}

struct Seen {
    bool has_memory;
    bool before;
    bool after;
    u32 others_result;
    u32 result;
};

} // Anonymous namespace

TEST_CASE("The seven six axis sensor only writes while a program lends it memory",
          "[hid][seven_six_axis]") {
    ScopedSystemTestContext environment;
    const auto path = environment.Directory() / "sleep.nro";
    const auto nro = SleepingNro();
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(nro.data()),
                                                static_cast<std::streamsize>(nro.size()));
    const auto backend = Settings::values.renderer_backend.GetValue();
    const auto sink = Settings::values.sink_id.GetValue();
    const bool auto_stub = Settings::values.use_auto_stub.GetValue();
    SCOPE_EXIT {
        Settings::values.use_auto_stub.SetValue(auto_stub);
        Settings::values.sink_id.SetValue(sink);
        Settings::values.renderer_backend.SetValue(backend);
    };
    Settings::values.use_multi_core.SetValue(true);
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);
    Settings::values.use_auto_stub.SetValue(true);

    Core::System system;
    REQUIRE(system.Initialize());
    HeadlessWindow window;
    Service::AM::FrontendAppletParameters params{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
    REQUIRE(system.Load(window, Common::FS::PathToUTF8String(path), params) ==
            Core::SystemResultStatus::Success);

    std::promise<std::array<Seen, 5>> replies;
    system.Kernel().RunOnGuestCoreProcess("test", [&] {
        auto& kernel = system.Kernel();
        const auto hid = system.ServiceManager().GetService<Service::HID::IHidServer>("hid", true);
        const auto resources = hid->GetResourceManager();
        const auto sensor = resources->GetSevenSixAxis();
        sensor->Activate();
        std::array<Seen, 5> seen{};
        auto* const game_thread = WaitForFirstThread(system, *system.ApplicationProcess());
        if (game_thread == nullptr) {
            replies.set_value(seen);
            return;
        }
        SensorMemory game{*system.ApplicationProcess()};
        const u64 game_id = game.process.GetProcessId();
        // Before the end, what another program does must not stop the sensor.
        const auto check = [&](Seen& now, auto&& others, auto&& end) {
            sensor->SetTransferMemoryAddress(game.address, &game.process);
            now.has_memory = game.address != 0;
            others(now);
            now.before = game.IsWritten(system, *sensor);
            end(now);
            now.after = game.IsWritten(system, *sensor);
        };

        // It can start again after it's finalized.
        for (size_t i = 0; i < 2; ++i) {
            check(
                seen[i],
                [&](Seen& now) {
                    now.others_result = Finalize(system, *hid, Kernel::GetCurrentThread(kernel));
                },
                [&](Seen& now) { now.result = Finalize(system, *hid, *game_thread); });
        }
        check(
            seen[2], [&](Seen&) { resources->FreeAppletResourceId(game_id + 1000); },
            [&](Seen&) { resources->FreeAppletResourceId(game_id); });
        check(
            seen[3], [&](Seen&) { resources->UnregisterAppletResourceUserId(game_id + 1000); },
            [&](Seen&) { resources->UnregisterAppletResourceUserId(game_id); });

        // A program that ended without a word. This keeps it, to see its memory.
        auto* const other = Kernel::KProcess::Create(kernel);
        if (other->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {}, 0)
                .IsSuccess()) {
            Kernel::KProcess::Register(kernel, other);
            kernel.AppendNewProcess(other);
            SensorMemory memory{*other};
            sensor->SetTransferMemoryAddress(memory.address, other);
            seen[4].has_memory = memory.address != 0;
            seen[4].before = memory.IsWritten(system, *sensor);
            kernel.RemoveProcess(other);
            seen[4].after = memory.IsWritten(system, *sensor);
            sensor->SetTransferMemoryAddress({}, nullptr);
        }
        other->Close(kernel);
        replies.set_value(seen);
    });
    system.GPU().Start();
    system.GetCpuManager().OnGpuReady();
    system.Run();
    auto result = replies.get_future();
    const bool replied = result.wait_for(std::chrono::seconds{30}) == std::future_status::ready;
    system.ShutdownMainProcess();
    REQUIRE(replied);

    const std::array<std::string, 5> names{"finalized", "finalized again", "resource freed",
                                           "unregistered", "ended"};
    const auto seen = result.get();
    for (size_t i = 0; i < seen.size(); ++i) {
        CAPTURE(names[i]);
        CHECK(seen[i].has_memory);
        CHECK(seen[i].before);
        CHECK_FALSE(seen[i].after);
        CHECK(seen[i].others_result == ResultSuccess.raw);
        CHECK(seen[i].result == ResultSuccess.raw);
    }
}
