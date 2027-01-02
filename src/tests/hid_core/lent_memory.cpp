// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/input.h"
#include "common/param_package.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/svc.h"
#include "core/hle/service/hid/irs.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/server_manager.h"
#include "core/memory.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/hidbus/ringcon.h"
#include "tests/core/system_test_context.h"
#include "video_core/gpu.h"

namespace {

using namespace Kernel;

constexpr u64 HeapSize = 0x200000;
constexpr u64 LentSize = 0x1000;
constexpr u8 Untouched = 0xA5;
constexpr size_t PictureSize = 20 * 15;

class Window final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

/// A process that lends memory to a device, and a thread of it that makes its calls.
class Program {
public:
    Program() {
        Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
        REQUIRE(system.Initialize());
        REQUIRE(KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(&bootstrap);
        REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
        process = KProcess::Create(kernel);
        REQUIRE(process);
        REQUIRE(
            process->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {}, 0)
                .IsSuccess());
        KProcess::Register(kernel, process);
        kernel.AppendNewProcess(process);
        KProcessAddress start{};
        REQUIRE(process->GetPageTable().SetMaxHeapSize(HeapSize).IsSuccess());
        REQUIRE(process->GetPageTable().SetHeapSize(&start, HeapSize).IsSuccess());
        lent = GetInteger(start);
        KAutoObject::Create(&thread);
        REQUIRE(KThread::InitializeDummyThread(system, &thread, process).IsSuccess());
        kernel.SetCurrentEmuThread(&thread);
        // The kernel only does this once the process runs.
        REQUIRE(process->GetHandleTable().Initialize(kernel, 64).IsSuccess());
    }

    ~Program() {
        process->GetHandleTable().Finalize(kernel);
        End();
        process->UnregisterThread(kernel, &thread);
        kernel.SetCurrentEmuThread(&bootstrap);
        kernel.UnregisterKernelObject(&thread);
        // One reference is the thread's and the other is from creating the process.
        process->Close(kernel);
        process->Close(kernel);
        system.ShutdownMainProcess();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
        Settings::values.renderer_backend.SetValue(backend);
    }

    /// The program ends. The references here keep it, to see its memory.
    void End() {
        kernel.RemoveProcess(process);
    }

    /// Whether the memory is written while something happens.
    template <typename F>
    bool IsWritten(F&& happens) {
        std::array<u8, LentSize> bytes;
        bytes.fill(Untouched);
        process->GetMemory().WriteBlock(lent, bytes.data(), bytes.size());
        happens();
        process->GetMemory().ReadBlock(lent, bytes.data(), bytes.size());
        return std::ranges::any_of(bytes, [](u8 byte) { return byte != Untouched; });
    }

    const Settings::RendererBackend backend{Settings::values.renderer_backend.GetValue()};
    ScopedSystemTestContext environment;
    Window window;
    Core::System system;
    KernelCore& kernel{system.Kernel()};
    KThread bootstrap{kernel};
    KThread thread{kernel};
    KProcess* process{};
    u64 lent{};
};

/// The first player's camera, as the frontend feeds it.
class Camera {
public:
    explicit Camera(Program& program)
        : controller{
              *program.system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1)} {
        Common::Input::RegisterInputFactory("camera", std::make_shared<Factory>(*this));
        controller.ReloadInput();
        REQUIRE(device);
    }

    ~Camera() {
        controller.UnloadInput();
        Common::Input::UnregisterInputFactory("camera");
    }

    void TakePicture() {
        device->TriggerOnChange({
            .type = Common::Input::InputType::IrSensor,
            .camera_status = Common::Input::CameraFormat::Size20x15,
            .raw_data = std::vector<u8>(PictureSize, 0x11),
        });
    }

private:
    struct Factory final : Common::Input::Factory<Common::Input::InputDevice> {
        explicit Factory(Camera& camera_) : camera{camera_} {}
        std::unique_ptr<Common::Input::InputDevice> Create(const Common::ParamPackage&) override {
            auto created = std::make_unique<Common::Input::InputDevice>();
            camera.device = created.get();
            return created;
        }
        Camera& camera;
    };

    Core::HID::EmulatedController& controller;
    Common::Input::InputDevice* device{};
};

/// Sends the camera's service a command for the first player, and returns the result.
u32 Send(Program& program, Service::IRS::IRS& irs, u32 command, bool sends_process,
         std::optional<Handle> memory = {}) {
    Service::ServerManager server{program.system};
    server.SkipLoop();
    std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
    IPC::CommandHeader header{};
    header.type.Assign(IPC::CommandType::Request);
    header.data_size.Assign(24);
    header.enable_handle_descriptor.Assign(1);
    std::memcpy(words.data(), &header, sizeof(header));
    size_t next = 2;
    words[next++] = (sends_process ? 1 : 0) | (memory ? 1 << 1 : 0);
    if (sends_process) {
        next += 2; // The kernel fills the process id in
    }
    if (memory) {
        words[next++] = *memory;
    }
    next = (next + 3) & ~size_t{3};
    words[next] = 0x49434653; // SFCI
    words[next + 2] = command;
    // The camera's handle, the applet and the settings of the command, which can stay zero
    if (memory) {
        // The size of the picture and of the memory
        u8* const data = reinterpret_cast<u8*>(&words[next + 4]);
        data[16 + 20] = static_cast<u8>(Common::Input::CameraFormat::Size20x15);
        std::memcpy(data + 40, &LentSize, sizeof(LentSize));
    }
    Service::HLERequestContext request{program.kernel, program.process->GetMemory(), nullptr,
                                       &program.thread};
    // The request doesn't keep it alive.
    const auto manager = std::make_shared<Service::SessionRequestManager>(program.kernel, server);
    request.SetSessionRequestManager(manager);
    REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
    irs.InvokeRequest(request);
    return request.CommandBuffer()[6];
}

} // Anonymous namespace

TEST_CASE("The infrared camera only writes while a program lends it memory", "[hid][irs]") {
    Program program;
    Camera camera{program};
    Service::IRS::IRS irs{program.system};
    Handle memory{};
    REQUIRE(Svc::CreateTransferMemory64(program.system, &memory, program.lent, LentSize,
                                        Svc::MemoryPermission::None)
                .IsSuccess());
    const auto picture = [&] { camera.TakePicture(); };

    // StopImageProcessor, StopImageProcessorAsync and DeactivateIrsensor
    const u32 command = GENERATE(305, 318, 303);

    CHECK_FALSE(program.IsWritten(picture));
    // It can start again after it's stopped.
    for (int i = 0; i < 2; ++i) {
        REQUIRE(Send(program, irs, 308, true, memory) == ResultSuccess.raw);
        CHECK(program.IsWritten(picture));
        CAPTURE(i, command);
        // That was another program. It still turns the controller's camera off for both, as they
        // share its polling mode, but this camera ignores that.
        CHECK(Send(program, irs, command, false) == ResultSuccess.raw);
        CHECK(program.IsWritten(picture));
        CHECK(Send(program, irs, command, true) == ResultSuccess.raw);
        CHECK_FALSE(program.IsWritten(picture));
    }

    REQUIRE(Send(program, irs, 308, true, memory) == ResultSuccess.raw);
    CHECK(program.IsWritten(picture));
    program.End();
    CHECK_FALSE(program.IsWritten(picture));
}

TEST_CASE("The infrared camera doesn't write to lent memory in another mode", "[hid][irs]") {
    Program program;
    Camera camera{program};
    Service::IRS::IRS irs{program.system};
    Handle memory{};
    REQUIRE(Svc::CreateTransferMemory64(program.system, &memory, program.lent, LentSize,
                                        Svc::MemoryPermission::None)
                .IsSuccess());
    const auto picture = [&] { camera.TakePicture(); };

    for (int i = 0; i < 2; ++i) {
        CAPTURE(i);
        REQUIRE(Send(program, irs, 308, true, memory) == ResultSuccess.raw);
        CHECK(program.IsWritten(picture));
        REQUIRE(Send(program, irs, 306, true) == ResultSuccess.raw); // RunMomentProcessor
        CHECK_FALSE(program.IsWritten(picture));
    }
}

TEST_CASE("The ring controller doesn't write to a program that ended", "[hid][hidbus]") {
    Program program;
    Service::KernelHelpers::ServiceContext context{program.system, "hidbus"};
    Service::HID::RingController ring{program.system, context};
    ring.ActivateDevice();
    ring.Enable(true);
    ring.SetPollingMode(Service::HID::JoyPollingMode::SixAxisSensorEnable);
    ring.SetTransferMemoryAddress(program.lent, program.process);
    CHECK(program.IsWritten([&] { ring.OnUpdate(); }));
    program.End();
    CHECK_FALSE(program.IsWritten([&] { ring.OnUpdate(); }));
}
