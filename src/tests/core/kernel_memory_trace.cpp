// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <string>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_scoped_resource_reservation.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/svc.h"
#include "tests/core/switch2_metadata.h"
#include "tests/core/system_test_context.h"

using Kernel::Nx2MemoryTrace;

TEST_CASE("A null write is kept with the memory requests before it", "[core][kernel]") {
    ScopedSystemTestContext environment;
    // The fastmem arena of a Linux host takes writes to pages the guest never mapped.
    const auto accuracy = Settings::values.cpu_accuracy.GetValue();
    const bool fastmem = Settings::values.cpuopt_fastmem.GetValue();
    Settings::values.cpu_accuracy = Settings::CpuAccuracy::Debugging;
    Settings::values.cpuopt_fastmem = false;
    SCOPE_EXIT {
        Settings::values.cpu_accuracy = accuracy;
        Settings::values.cpuopt_fastmem = fastmem;
    };
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread host{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &host, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&host);
    REQUIRE(kernel.Initialize().IsSuccess());

    auto* const process = Kernel::KProcess::Create(kernel);
    REQUIRE(process->LoadFromMetadata(kernel, Switch2Metadata(), 0x1000, {}, 0).IsSuccess());
    Kernel::KProcess::Register(kernel, process);

    Kernel::KScopedResourceReservation reservation(kernel, process,
                                                   Kernel::LimitableResource::ThreadCountMax);
    REQUIRE(reservation.Succeeded());
    auto* const thread = Kernel::KThread::Create(kernel);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, thread, process).IsSuccess());
    reservation.Commit();
    Kernel::KThread::Register(kernel, thread);
    kernel.SetCurrentEmuThread(thread);

    auto& trace = process->MemoryTrace();
    trace.Enable();
    auto& page_table = process->GetPageTable();
    CHECK(trace.Describe(*process).empty());

    constexpr u64 Mib = 0x100000;
    const u64 alias = GetInteger(page_table.GetAliasRegionStart());
    REQUIRE(page_table.MapPhysicalMemory(alias + 64 * Mib, 2 * Mib).IsSuccess());

    REQUIRE(page_table.SetMaxHeapSize(page_table.GetHeapRegionSize()).IsSuccess());
    u64 heap{};
    REQUIRE(Kernel::Svc::SetHeapSize64(system, &heap, 2 * Mib).IsSuccess());
    u64 refused{};
    const Result refusal = Kernel::Svc::SetHeapSize64(system, &refused, 4096 * Mib);
    REQUIRE(refusal.IsError());

    // str x1, [x0]; svc #0
    // ldxr x2, [x0]; stxr w3, x1, [x0]; svc #0
    const std::array<u32, 5> code{0xF9000001, 0xD4000001, 0xC85F7C02, 0xC8037C01, 0xD4000001};
    constexpr u64 Exclusive = 8;
    const u64 entry = GetInteger(process->GetEntryPoint());
    REQUIRE(process->GetMemory().WriteBlock(entry, code.data(), sizeof(code)));
    REQUIRE(
        page_table
            .SetProcessMemoryPermission(entry, 0x1000, Kernel::Svc::MemoryPermission::ReadExecute)
            .IsSuccess());
    auto& arm = *process->GetArmInterface(0);
    const auto run = [&](u64 target, u64 offset = 0) {
        Kernel::Svc::ThreadContext context{};
        context.r[0] = target;
        context.r[1] = 0x1234;
        context.r[19] = 0x80000000;
        context.fp = 0x5000;
        context.sp = 0x6000;
        context.pc = entry + offset;
        arm.SetContext(context);
        system.CoreTiming().ResetTicks();
        REQUIRE(True(arm.RunThread(thread) & Core::HaltReason::SupervisorCall));
    };
    run(heap);
    CHECK(process->GetMemory().Read64(heap) == 0x1234);
    CHECK(trace.Describe(*process).empty());
    run(0x10);
    // Later requests don't push out the ones before the first null write, nor does a later write
    // replace it.
    for (size_t i = 0; i < Nx2MemoryTrace::RequestsKept; ++i) {
        REQUIRE(Kernel::Svc::SetHeapSize64(system, &heap, 2 * Mib).IsSuccess());
    }
    run(0x20);
    run(0x30, Exclusive);

    const std::string text = trace.Describe(*process);
    INFO(text);
    const auto has = [&text](const std::string& part) {
        return text.find(part) != std::string::npos;
    };
    CHECK(has("3 writes through a null pointer, the first of 8 bytes to 0x10\n"));
    CHECK(has(fmt::format("Alias region {:#x}, size {:#x}: 0x200000 mapped in 1 ranges\n"
                          "  +0x4000000 size 0x200000\n",
                          alias, page_table.GetAliasRegionSize())));
    CHECK(has(fmt::format("Last 2 of 2 memory requests before the write\n"
                          "  SetHeapSize {:#x} size 0x200000 -> 0x0\n"
                          "  SetHeapSize 0x0 size 0x100000000 -> {:#x}\n",
                          heap, refusal.raw)));
    CHECK(has("x19=0x80000000"));
    CHECK(has("  fp=0x5000  lr=0x0  sp=0x6000  pc="));
    CHECK(has("Backtrace of the write\n"));

    kernel.SetCurrentEmuThread(&host);
    thread->Close(kernel);
    process->Close(kernel);
    system.CoreTiming().ClearPendingEvents();
    CHECK(kernel.Shutdown());
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&host);
}

TEST_CASE("The memory trace keeps the newest requests in order", "[core][kernel]") {
    ScopedSystemTestContext environment;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread host{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &host, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&host);
    REQUIRE(kernel.Initialize().IsSuccess());
    auto* const process = Kernel::KProcess::Create(kernel);
    REQUIRE(process->LoadFromMetadata(kernel, Switch2Metadata(), 0x1000, {}, 0).IsSuccess());
    Kernel::KProcess::Register(kernel, process);

    const auto no_context = [] { return Kernel::Svc::ThreadContext{}; };
    Nx2MemoryTrace off{false};
    off.AddRequest(Nx2MemoryTrace::Request::MapPhysicalMemory, 0x1000, 0x1000, ResultSuccess);
    off.AddNullWrite(*process, 0, 16, no_context);
    CHECK(off.Describe(*process).empty());

    Nx2MemoryTrace trace{true};
    for (u64 i = 1; i <= Nx2MemoryTrace::RequestsKept + 1; ++i) {
        trace.AddRequest(Nx2MemoryTrace::Request::MapPhysicalMemory, i << 12, 0x1000,
                         ResultSuccess);
    }
    trace.AddNullWrite(*process, 0, 16, no_context);
    const std::string text = trace.Describe(*process);
    INFO(text);
    CHECK(text.find("Last 32 of 33 memory requests before the write\n"
                    "  MapPhysicalMemory 0x2000 size 0x1000 -> 0x0\n"
                    "  MapPhysicalMemory 0x3000 size 0x1000 -> 0x0\n") != std::string::npos);
    CHECK(text.find("  MapPhysicalMemory 0x21000 size 0x1000 -> 0x0\nRegisters") !=
          std::string::npos);

    process->Close(kernel);
    system.CoreTiming().ClearPendingEvents();
    CHECK(kernel.Shutdown());
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&host);
}
