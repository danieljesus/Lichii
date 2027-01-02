// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <chrono>
#include <optional>
#include <string_view>
#include <thread>

#include <boost/asio.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/nx2_activity.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/debugger/debugger.h"
#include "core/debugger/nx2_freeze_watch.h"
#include "core/file_sys/program_metadata.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "tests/core/system_test_context.h"

using boost::asio::ip::tcp;
using namespace std::chrono_literals;

namespace {

tcp::endpoint FreePort() {
    boost::asio::io_context io;
    tcp::acceptor acceptor{io, {boost::asio::ip::address_v4::loopback(), 0}};
    return acceptor.local_endpoint();
}

/// This PC's own address on its network, or nothing without one.
std::optional<boost::asio::ip::address> NetworkAddress() {
    boost::asio::io_context io;
    boost::asio::ip::udp::socket socket{io};
    boost::system::error_code error;
    // Picks the route and sends nothing. 192.0.2.0/24 is reserved for documentation.
    socket.connect({boost::asio::ip::make_address("192.0.2.1"), 9}, error);
    if (error) {
        return std::nullopt;
    }
    const auto address = socket.local_endpoint().address();
    return address.is_loopback() ? std::nullopt : std::optional{address};
}

/// Connects, and returns how the connection ended within 10 s.
boost::system::error_code ConnectAndWait(const tcp::endpoint& server) {
    boost::asio::io_context io;
    tcp::socket client{io};
    boost::system::error_code error;
    // The server's thread may not listen yet.
    for (int tries = 0; tries < 200; ++tries) {
        client.close();
        client.connect(server, error);
        if (!error) {
            break;
        }
        std::this_thread::sleep_for(50ms);
    }
    if (error) {
        return error;
    }
    std::array<char, 16> data;
    error = boost::asio::error::timed_out;
    client.async_read_some(boost::asio::buffer(data),
                           [&error](const boost::system::error_code& result, std::size_t) {
                               error = result;
                           });
    io.run_for(10s);
    return error;
}

/// How often the freeze check would report a game that stands still for 10 minutes from now on.
size_t FreezesInTenMinutes() {
    using namespace Core::Nx2Debug;
    FreezeDetector detector;
    FreezeReading reading{.phase = Common::Nx2Activity::Phase::Running,
                          .picture_held = Common::Nx2Activity::PictureHeld()};
    size_t freezes = 0;
    for (int second = 0; second < 600; ++second) {
        reading.now_ns += 1'000'000'000;
        reading.ui_beat_ns = reading.now_ns;
        freezes += detector.Update(reading).size();
    }
    return freezes;
}

} // namespace

// The server listens until the shutdown has ended, and the game's process goes earlier: a client
// that connects again as soon as it is disconnected comes in between.
TEST_CASE("The GDB stub turns a client away when no process is left", "[core][debugger]") {
    ScopedSystemTestContext environment;
    Core::System system;
    const auto server = FreePort();
    Core::Debugger debugger{system, server.port()};

    CHECK(ConnectAndWait(server) == boost::asio::error::eof);
    // It still answers the next one.
    CHECK(ConnectAndWait(server) == boost::asio::error::eof);
}

TEST_CASE("The GDB stub is reachable from the network only with its setting on",
          "[core][debugger]") {
    const auto address = NetworkAddress();
    if (!address) {
        SKIP("This PC has no network address");
    }
    const bool allow_network = GENERATE(false, true);
    CAPTURE(allow_network);
    ScopedSystemTestContext environment;
    REQUIRE_FALSE(Settings::values.gdbstub_allow_network.GetDefault());
    Settings::values.gdbstub_allow_network = allow_network;
    SCOPE_EXIT {
        Settings::values.gdbstub_allow_network = false;
    };
    Core::System system;
    // Keeps the port on the network address, where nothing else may answer in the stub's place: some
    // machines forward every port that listens on loopback.
    boost::asio::io_context io;
    tcp::socket keep{io, tcp::v4()};
    tcp::endpoint server;
    boost::system::error_code error = boost::asio::error::address_in_use;
    for (int tries = 0; error && tries < 20; ++tries) {
        server = FreePort();
        keep.bind({*address, server.port()}, error);
    }
    REQUIRE_FALSE(error);
    if (allow_network) {
        keep.close();
    }
    Core::Debugger debugger{system, server.port()};

    // With no game it turns a client away, but only one that reached it.
    CHECK(ConnectAndWait(server) == boost::asio::error::eof);
    tcp::socket client{io};
    client.connect({*address, server.port()}, error);
    CHECK(error == (allow_network ? boost::system::error_code{}
                                  : boost::asio::error::connection_refused));
}

// The server listens before the game's first thread exists, and an ended thread stays in the list
// for as long as something holds it.
TEST_CASE("The GDB stub turns a client away when the process has no live thread",
          "[core][debugger]") {
    const bool ended_thread = GENERATE(false, true);
    CAPTURE(ended_thread);
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread host{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &host, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&host);
    REQUIRE(kernel.Initialize().IsSuccess());
    auto* const process = Kernel::KProcess::Create(kernel);
    REQUIRE(process->Initialize(kernel, Kernel::Svc::CreateProcessParameter{},
                                kernel.GetSystemResourceLimit(), false)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    kernel.AppendNewProcess(process);
    Kernel::KThread ended{kernel};
    REQUIRE(
        Kernel::KThread::InitializeHighPriorityThread(system, &ended, {}, 0, 0).IsSuccess());
    REQUIRE(ended.RequestTerminate(kernel) == Kernel::ThreadState::Terminated);
    if (ended_thread) {
        process->RegisterThread(kernel, &ended);
    }
    {
        const auto server = FreePort();
        Core::Debugger debugger{system, server.port()};
        CHECK(ConnectAndWait(server) == boost::asio::error::eof);
    }

    if (ended_thread) {
        process->UnregisterThread(kernel, &ended);
    }
    kernel.RemoveProcess(process);
    process->Close(kernel);
    system.CoreTiming().ClearPendingEvents();
    CHECK(kernel.Shutdown());
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&host);
}

TEST_CASE("A game waits for a debugger from its start until one lets it run", "[core][debugger]") {
    using Common::Nx2Activity::WaitsForDebugger;
    const std::string_view resume = GENERATE("$c#63", "$vCont;c#a8", "$s#73");
    CAPTURE(resume);
    ScopedSystemTestContext environment;
    Settings::values.use_gdbstub = true;
    SCOPE_EXIT {
        Settings::values.use_gdbstub = false;
    };
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread host{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &host, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&host);
    REQUIRE(kernel.Initialize().IsSuccess());
    auto* const process = Kernel::KProcess::Create(kernel);
    REQUIRE(process->LoadFromMetadata(kernel, FileSys::ProgramMetadata::GetDefault(), 0x1000, {}, 0)
                .IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    kernel.AppendNewProcess(process);
    Common::Nx2Activity::BeginSession("A test game");
    CHECK_FALSE(WaitsForDebugger());
    CHECK(FreezesInTenMinutes() == 1);

    REQUIRE(process->Run(kernel, 44, 0x4000).IsSuccess());
    CHECK(WaitsForDebugger());
    CHECK(FreezesInTenMinutes() == 0);
    {
        const auto server = FreePort();
        Core::Debugger debugger{system, server.port()};
        boost::asio::io_context io;
        tcp::socket client{io};
        boost::system::error_code error = boost::asio::error::not_connected;
        for (int tries = 0; error && tries < 200; ++tries) {
            client.close();
            client.connect(server, error);
            if (error) {
                std::this_thread::sleep_for(50ms);
            }
        }
        REQUIRE_FALSE(error);

        // A debugger that only looks doesn't let the game run.
        std::array<char, 2> reply{};
        boost::asio::write(client, boost::asio::buffer(std::string_view{"$?#3f"}));
        boost::asio::read(client, boost::asio::buffer(reply));
        CHECK(std::string_view{reply.data(), reply.size()} == "+$");
        CHECK(WaitsForDebugger());

        // Another process that goes on doesn't end the wait of this one.
        Common::Nx2Activity::EndDebuggerWait(process->GetProcessId() + 1);
        CHECK(WaitsForDebugger());

        boost::asio::write(client, boost::asio::buffer(resume));
        for (int tries = 0; WaitsForDebugger() && tries < 200; ++tries) {
            std::this_thread::sleep_for(50ms);
        }
        CHECK_FALSE(WaitsForDebugger());
        CHECK(FreezesInTenMinutes() == 1);
    }

    // The next game starts without the last one's wait.
    Common::Nx2Activity::BeginDebuggerWait(process->GetProcessId());
    Common::Nx2Activity::BeginSession("Another test game");
    CHECK_FALSE(WaitsForDebugger());

    // A process that ends waits no more. No core runs here to end its thread, so that thread ends
    // the process, which doesn't wait for it.
    Common::Nx2Activity::BeginDebuggerWait(process->GetProcessId());
    kernel.SetCurrentEmuThread(&process->GetThreadList().front());
    CHECK(process->Terminate(kernel).IsSuccess());
    kernel.SetCurrentEmuThread(&host);
    CHECK_FALSE(WaitsForDebugger());

    kernel.RemoveProcess(process);
    process->Close(kernel);
    system.CoreTiming().ClearPendingEvents();
    CHECK(kernel.Shutdown());
    kernel.SetCurrentEmuThread(nullptr);
    kernel.UnregisterKernelObject(&host);
}
