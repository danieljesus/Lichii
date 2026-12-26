// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// The message of an asynchronous request stays in the caller's buffer until the request ends. The
// kernel checks the buffer first.

#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "core/core.h"
#include "core/file_sys/program_metadata.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_server_session.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/svc.h"
#include "core/hle/kernel/svc_results.h"
#include "tests/core/system_test_context.h"

namespace {

using namespace Kernel;

class Window final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

/// A process that holds both ends of a session, and a heap for its buffer.
class Caller {
public:
    static constexpr u64 BufferSize = 0x2000;
    static constexpr u64 HeapSize = 0x200000;

    Caller() {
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
        KProcessAddress start{};
        REQUIRE(process->GetPageTable().SetMaxHeapSize(HeapSize).IsSuccess());
        REQUIRE(process->GetPageTable().SetHeapSize(&start, HeapSize).IsSuccess());
        message = GetInteger(start);
        KAutoObject::Create(&thread);
        REQUIRE(KThread::InitializeDummyThread(system, &thread, process).IsSuccess());
        kernel.SetCurrentEmuThread(&thread);
        // The kernel only does this once the process runs.
        REQUIRE(process->GetHandleTable().Initialize(kernel, 64).IsSuccess());
        REQUIRE(Svc::CreateSession64(system, &server, &client, false, 0).IsSuccess());
        handles = Handles();
        events = Events();
    }

    ~Caller() {
        process->GetHandleTable().Finalize(kernel);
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

    Result Send(u64 address, u64 size) {
        return Svc::SendAsyncRequestWithUserBuffer64(system, &event, address, size, client);
    }

    KServerSession& Server() {
        KScopedAutoObject session =
            process->GetHandleTable().GetObject<KServerSession>(kernel, server);
        REQUIRE(session.IsNotNull());
        return *session.GetPointerUnsafe();
    }

    size_t Handles() const {
        return process->GetHandleTable().GetCount();
    }
    s64 Events() const {
        return process->GetResourceLimit()->GetCurrentValue(LimitableResource::EventCountMax);
    }

    const Settings::RendererBackend backend{Settings::values.renderer_backend.GetValue()};
    ScopedSystemTestContext environment;
    Window window;
    Core::System system;
    KernelCore& kernel{system.Kernel()};
    KThread bootstrap{kernel};
    KThread thread{kernel};
    KProcess* process{};
    u64 message{};
    Handle server{};
    Handle client{};
    Handle event{};
    size_t handles{};
    s64 events{};
};

} // Anonymous namespace

TEST_CASE("An asynchronous request with a wrong buffer is refused", "[core][kernel][async_ipc]") {
    Caller caller;
    const u64 address = caller.message;
    constexpr u64 size = Caller::BufferSize;
    const auto refused = [&](u64 at, u64 length, Result expected) {
        CHECK(caller.Send(at, length) == expected);
        CHECK(caller.Handles() == caller.handles);
        CHECK(caller.Events() == caller.events);
        CHECK_FALSE(caller.Server().IsSignaled(caller.kernel));
    };
    SECTION("address in the middle of a page") {
        refused(address + 0x10, size, ResultInvalidAddress);
    }
    SECTION("no size") {
        refused(address, 0, ResultInvalidSize);
    }
    SECTION("size in the middle of a page") {
        refused(address, size - 0x10, ResultInvalidSize);
    }
    SECTION("past the end of the address space") {
        refused(address, 0 - address, ResultInvalidCurrentMemory);
    }
}
