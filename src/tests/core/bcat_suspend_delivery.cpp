// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/hle/ipc.h"
#include "core/hle/service/bcat/backend/backend.h"
#include "core/hle/service/bcat/bcat_service.h"
#include "core/hle/service/server_manager.h"
#include "tests/audio_core/sysmix_test_context.h"

TEST_CASE("BCAT returns an object that suspends an application's delivery tasks",
          "[core][bcat]") {
    // The HOME Menu asks for it as it launches a game and calls the object at once. Auto-stubbed,
    // the command succeeded without one and the menu jumped to address 0.
    SysmixTests::Context context;
    const auto previous_auto_stub = Settings::values.use_auto_stub.GetValue();
    Settings::values.use_auto_stub.SetValue(true);
    SCOPE_EXIT { Settings::values.use_auto_stub.SetValue(previous_auto_stub); };
    auto& kernel = context.system.Kernel();
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(context.system, &client, &*context.process)
                .IsSuccess());
    SCOPE_EXIT {
        context.process->UnregisterThread(kernel, &client);
        context.process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
    };
    std::optional<std::jthread> server_thread;
    Service::ServerManager server{context.system};
    server_thread.emplace(
        kernel.RunOnHostCoreProcess("bcat-suspend-test", [&] { server.LoopProcess(); }));
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    Service::BCAT::NullBcatBackend backend{[](u64) { return FileSys::VirtualDir{}; }};
    const auto service = std::make_shared<Service::BCAT::IBcatService>(
        context.system, backend, 0x0100000000001000);
    manager->SetSessionHandler(service);
    manager->ConvertToDomain();

    std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
    IPC::CommandHeader header{};
    header.type.Assign(IPC::CommandType::Request);
    header.data_size.Assign(4 + 4 + 2 + 4);
    std::memcpy(words.data(), &header, sizeof(header));
    // The domain header at the next 16-byte boundary, CMIF after it.
    IPC::DomainMessageHeader domain{};
    domain.command.Assign(IPC::DomainMessageHeader::CommandType::SendMessage);
    domain.size.Assign(4 * sizeof(u32) + sizeof(u64));
    domain.object_id = 1;
    std::memcpy(words.data() + 4, &domain, sizeof(domain));
    words[8] = 0x49434653; // SFCI
    words[10] = 20301;
    const u64 application_id = 0x0100000000010000;
    std::memcpy(words.data() + 12, &application_id, sizeof(application_id));

    Service::HLERequestContext request{kernel, context.Memory(), nullptr, &client};
    request.SetSessionRequestManager(manager);
    REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
    service->InvokeRequest(request);
    REQUIRE(request.WriteToOutgoingCommandBuffer().IsSuccess());

    IPC::DomainMessageHeader reply{};
    std::memcpy(&reply, request.CommandBuffer() + 4, sizeof(reply));
    REQUIRE(request.CommandBuffer()[8] == 0x4f434653); // SFCO
    REQUIRE(request.CommandBuffer()[10] == ResultSuccess.raw);
    REQUIRE(reply.num_objects == 1);
    // After the result: the new object's id.
    REQUIRE(request.CommandBuffer()[12] == 2);
    const auto suspension = std::static_pointer_cast<Service::ServiceFrameworkBase>(
        manager->DomainHandler(1).lock());
    REQUIRE(suspension != nullptr);
    CHECK(suspension->GetServiceName() == "IDeliveryTaskSuspensionService");
}
