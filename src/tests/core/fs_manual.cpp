// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/common_funcs.h"
#include "common/scope_exit.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/romfs_factory.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/filesystem/fsp/fsp_srv.h"
#include "core/hle/service/server_manager.h"
#include "core/loader/deconstructed_rom_directory.h"
#include "tests/audio_core/sysmix_test_context.h"

namespace {

// A decrypted manual NCA. Without a RomFS its section holds zeros, which can't be read as one. By
// offset: fssystem_nca_header.h can't be included next to fsp_srv.h, both define HashSalt.
FileSys::VirtualFile MakeManual(u64 title_id, bool readable) {
    using namespace FileSys;
    std::vector<u8> romfs(0x200);
    if (readable) {
        romfs = CreateRomFS(std::make_shared<VectorVfsDirectory>(std::vector<VirtualFile>{
                                std::make_shared<VectorVfsFile>(std::vector<u8>{1}, "index.html"),
                            }))
                    ->ReadAllBytes();
    }
    constexpr u32 start_sector = 6;
    const u32 end_sector = start_sector + static_cast<u32>((romfs.size() + 0x1FF) / 0x200);
    std::vector<u8> bytes(end_sector * 0x200ULL);
    const auto put = [&bytes](size_t offset, auto value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
    };
    put(0x200, Common::MakeMagic('D', 'N', 'C', 'A'));
    put(0x205, u8{3}); // Manual
    put(0x208, u64{bytes.size()});
    put(0x210, title_id);
    put(0x21C, u32{0x000C0000}); // SDK version
    put(0x240, start_sector);
    put(0x244, end_sector);
    put(0x400, u16{2}); // Section header version; its type 0 is a RomFS
    put(0x403, u8{1});  // No hashes
    put(0x404, u8{1});  // No encryption
    std::memcpy(bytes.data() + start_sector * 0x200, romfs.data(), romfs.size());
    return std::make_shared<VectorVfsFile>(std::move(bytes), "manual.nca");
}

} // namespace

TEST_CASE("A title's manual is its own, its Switch 1 application's or an error",
          "[core][fs][manual]") {
    using namespace FileSys;
    constexpr u64 Switch2Title = 0x0400000000010000;
    constexpr u64 Switch1Title = 0x0100000000010000;
    SysmixTests::Context context;
    auto& system = context.system;
    auto& kernel = system.Kernel();
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &client, &*context.process).IsSuccess());
    SCOPE_EXIT {
        context.process->UnregisterThread(kernel, &client);
        context.process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
    };
    std::optional<std::jthread> server_thread;
    Service::ServerManager server{system};
    server_thread.emplace(
        kernel.RunOnHostCoreProcess("fs-manual-test", [&] { server.LoopProcess(); }));

    ManualContentProvider installed;
    system.SetContentProvider(std::make_unique<ContentProviderUnion>());
    system.RegisterContentProvider(ContentProviderUnionSlot::FrontendManual, &installed);
    const auto install = [&](u64 title_id, bool readable) {
        installed.AddEntry(TitleType::Application, ContentRecordType::HtmlDocument, title_id,
                           MakeManual(title_id, readable));
    };
    auto& fsc = system.GetFileSystemController();
    Loader::AppLoader_DeconstructedRomDirectory empty{std::make_shared<VectorVfsDirectory>()};
    REQUIRE(fsc.RegisterProcess(context.process->GetProcessId(), Switch2Title,
                                std::make_shared<RomFSFactory>(empty, system.GetContentProvider(),
                                                               fsc))
                .IsSuccess());

    const auto fsp = std::make_shared<Service::FileSystem::FSP_SRV>(system);
    const auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    manager->SetSessionHandler(fsp);
    manager->ConvertToDomain();
    const auto request = [&](u32 command, std::span<const u32> raw) {
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.enable_handle_descriptor.Assign(1);
        header.data_size.Assign(static_cast<u32>(12 + raw.size()));
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::HandleDescriptorHeader handles{};
        handles.send_current_pid.Assign(1);
        std::memcpy(words.data() + 2, &handles, sizeof(handles));
        IPC::DomainMessageHeader domain{};
        domain.command.Assign(IPC::DomainMessageHeader::CommandType::SendMessage);
        domain.size.Assign(static_cast<u32>((4 + raw.size()) * sizeof(u32)));
        domain.object_id = 1;
        std::memcpy(words.data() + 8, &domain, sizeof(domain));
        words[12] = 0x49434653; // SFCI
        words[14] = command;
        std::copy(raw.begin(), raw.end(), words.begin() + 16);
        Service::HLERequestContext ctx{kernel, context.Memory(), nullptr, &client};
        ctx.SetSessionRequestManager(manager);
        REQUIRE(ctx.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        fsp->InvokeRequest(ctx);
        REQUIRE(ctx.CommandBuffer()[8] == 0x4f434653); // SFCO
        return Result{ctx.CommandBuffer()[10]};
    };
    const auto open = [&](u64 title_id) {
        constexpr u32 manual = 4;
        return request(7, std::array{manual, 0u, static_cast<u32>(title_id),
                                     static_cast<u32>(title_id >> 32)});
    };
    REQUIRE(request(1, std::array{0u, 0u}) == ResultSuccess);

    SECTION("its own") {
        install(Switch2Title, true);
        CHECK(open(Switch2Title) == ResultSuccess);
    }
    SECTION("the Switch 1 application's, for a title that has none") {
        install(Switch1Title, true);
        CHECK(open(Switch2Title) == ResultSuccess);
    }
    SECTION("the Switch 1 application's, for one that can't be read") {
        install(Switch2Title, false);
        install(Switch1Title, true);
        CHECK(open(Switch2Title) == ResultSuccess);
    }
    SECTION("never the Switch 2 title's for a Switch 1 application") {
        install(Switch2Title, true);
        CHECK(open(Switch1Title) == ResultTargetNotFound);
    }
    SECTION("an error without one") {
        CHECK(open(Switch2Title) == ResultTargetNotFound);
    }
    SECTION("an add-on without files mounts, and one that is not there does not") {
        constexpr u64 AddOn = Switch1Title + 0x1000 + 900;
        const auto mount = [&](u64 title_id) {
            return request(202, std::array{static_cast<u32>(StorageId::None), 0u,
                                           static_cast<u32>(title_id),
                                           static_cast<u32>(title_id >> 32)});
        };
        CHECK(mount(AddOn) != ResultSuccess);
        installed.AddLooseAddOn(AddOn, nullptr);
        CHECK(mount(AddOn) == ResultSuccess);
        CHECK(mount(AddOn + 1) != ResultSuccess);
    }
}
