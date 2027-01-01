// SPDX-FileCopyrightText: Copyright 2027 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/fs_save_data_types.h"
#include "core/file_sys/romfs_factory.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/hle/service/filesystem/fsp/fsp_srv.h"
#include "core/hle/service/filesystem/save_data_controller.h"
#include "core/hle/service/server_manager.h"
#include "tests/audio_core/sysmix_test_context.h"
#include "tests/common/restore_eden_path.h"

namespace {

namespace fs = std::filesystem;
using Common::FS::EdenPath;
using FileSys::SaveDataSpaceId;
using FileSys::SaveDataType;

constexpr u64 Caller = 0x0500000000001234;
constexpr u64 Title = 0x0400000000ABC000;
constexpr u64 Owner = 0x0400000000DEF000;
constexpr u128 User{0x1111222233334444, 0x5555666677778888};
constexpr auto UserFolder = "55556666777788881111222233334444";
constexpr auto TitleFolder = "0400000000ABC000";
constexpr auto NoSaveId = "0000000000000000";

std::vector<std::string> Folders(const fs::path& root) {
    std::vector<std::string> out;
    for (const auto& entry : fs::recursive_directory_iterator{root}) {
        if (entry.is_directory() && fs::is_empty(entry.path())) {
            out.push_back(fs::relative(entry.path(), root).generic_string());
        }
    }
    return out;
}

} // Anonymous namespace

// The console and libnx send the identity first, then the sizes, then the thumbnail's info.
TEST_CASE("fsp-srv creates a save where the same identity is opened", "[core][fs][save][ipc]") {
    SysmixTests::Context context;
    const auto previous_saves = Common::FS::GetEdenPath(EdenPath::SaveDir);
    const fs::path saves = context.environment.Directory() / "saves";
    fs::create_directories(saves);
    Common::FS::SetEdenPath(EdenPath::SaveDir, saves);
    SCOPE_EXIT {
        Tests::RestoreEdenPath(EdenPath::SaveDir, previous_saves);
    };
    context.system.SetFilesystem(std::make_shared<FileSys::RealVfsFilesystem>());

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
        kernel.RunOnHostCoreProcess("fsp-save-test", [&] { server.LoopProcess(); }));
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);

    auto& fsc = context.system.GetFileSystemController();
    const u64 pid = context.process->GetProcessId();
    REQUIRE(fsc.RegisterProcess(pid, Caller, nullptr).IsSuccess());
    Service::FileSystem::FSP_SRV fsp{context.system};

    const auto request = [&](u32 command, const auto&... arguments) {
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        constexpr u32 RawWords = (0 + ... + static_cast<u32>(sizeof(arguments) / sizeof(u32)));
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.enable_handle_descriptor.Assign(1);
        // The process id at words 2-4, padding, CMIF at word 8, raw data at word 12.
        header.data_size.Assign(3 + 4 + RawWords);
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::HandleDescriptorHeader handles{};
        handles.send_current_pid.Assign(1);
        std::memcpy(words.data() + 2, &handles, sizeof(handles));
        words[8] = 0x49434653; // SFCI
        words[10] = command;
        u32 word = 12;
        ((std::memcpy(words.data() + word, &arguments, sizeof(arguments)),
          word += static_cast<u32>(sizeof(arguments) / sizeof(u32))),
         ...);

        Service::HLERequestContext ctx{kernel, context.Memory(), nullptr, &client};
        ctx.SetSessionRequestManager(manager);
        REQUIRE(ctx.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        fsp.InvokeRequest(ctx);
        REQUIRE(ctx.CommandBuffer()[4] == 0x4f434653); // SFCO
        return Result{ctx.CommandBuffer()[6]};
    };
    REQUIRE(request(1, u64{}) == ResultSuccess); // SetCurrentProcess

    const auto sizes = [](SaveDataSpaceId space) {
        return FileSys::SaveDataCreationInfo{.size = 0x1000000,
                                             .journal_size = 0x400000,
                                             .block_size = 0x4000,
                                             .owner_id = Owner,
                                             .flags = 0,
                                             .space_id = space,
                                             .pseudo = false};
    };
    const auto create = [&](const FileSys::SaveDataAttribute& identity, SaveDataSpaceId space) {
        const FileSys::SaveDataMetaInfo thumbnail{.size = 0x40060,
                                                  .type = FileSys::SaveDataMetaType::Thumbnail};
        return request(22, identity, sizes(space), thumbnail);
    };
    // The lookup that OpenSaveDataFileSystem does.
    const auto open = [&](const FileSys::SaveDataAttribute& identity, SaveDataSpaceId space) {
        u64 program{};
        std::shared_ptr<Service::FileSystem::SaveDataController> controller;
        std::shared_ptr<Service::FileSystem::RomFsController> romfs;
        REQUIRE(fsc.OpenProcess(&program, &controller, &romfs, pid).IsSuccess());
        FileSys::VirtualDir dir;
        return controller->OpenSaveData(&dir, space, identity).IsSuccess() ? dir : nullptr;
    };
    const auto account = FileSys::SaveDataAttribute::Make(Title, SaveDataType::Account, User, 0);
    const auto joined = [](auto... parts) { return (fs::path{} / ... / parts).generic_string(); };

    SECTION("an account save") {
        REQUIRE_FALSE(open(account, SaveDataSpaceId::User));
        CHECK(create(account, SaveDataSpaceId::User) == ResultSuccess);
        CHECK(Folders(saves) ==
              std::vector{joined("user", "save", NoSaveId, UserFolder, TitleFolder)});
        CHECK(open(account, SaveDataSpaceId::User));
    }
    SECTION("a save of the caller's own title") {
        const auto own = FileSys::SaveDataAttribute::Make(0, SaveDataType::Account, User, 0);
        CHECK(create(own, SaveDataSpaceId::User) == ResultSuccess);
        CHECK(Folders(saves) ==
              std::vector{joined("user", "save", NoSaveId, UserFolder, "0500000000001234")});
    }
    SECTION("temporary storage goes in the space it is created for") {
        const auto temporary =
            FileSys::SaveDataAttribute::Make(Title, SaveDataType::Temporary, {}, 0);
        CHECK(create(temporary, SaveDataSpaceId::Temporary) == ResultSuccess);
        const auto created = Folders(saves);
        CHECK(created == std::vector{joined("temp", NoSaveId, std::string(32, '0'), TitleFolder)});
        CHECK(open(temporary, SaveDataSpaceId::Temporary));
        CHECK(Folders(saves) == created);
    }
    SECTION("a save that is already there keeps its files") {
        const auto folder =
            GENERATE(as<std::string>{}, "user/save/0000000000000000/55556666777788881111222233334444"
                                        "/0400000000ABC000",
                     "user/save/account/44443333222211118888777766665555/0400000000ABC000/0");
        CAPTURE(folder);
        fs::create_directories(saves / folder / "slot");
        std::ofstream{saves / folder / "slot" / "progress.bin"} << "made-up progress";
        CHECK(create(account, SaveDataSpaceId::User) == ResultSuccess);
        CHECK(Folders(saves).empty());
        std::ifstream file{saves / folder / "slot" / "progress.bin"};
        CHECK(std::string{std::istreambuf_iterator<char>{file}, {}} == "made-up progress");
        const auto dir = open(account, SaveDataSpaceId::User);
        REQUIRE(dir);
        CHECK(dir->GetFileRelative("slot/progress.bin"));
    }
    SECTION("a system save, which takes the same two blocks") {
        constexpr u64 SaveId = 0x8000000000001234;
        const auto system_save =
            FileSys::SaveDataAttribute::Make(0, SaveDataType::System, {}, SaveId);
        CHECK(request(23, system_save, sizes(SaveDataSpaceId::System)) == ResultSuccess);
        CHECK(Folders(saves) ==
              std::vector{joined("system", "save", "8000000000001234", std::string(32, '0'))});
        CHECK(open(system_save, SaveDataSpaceId::System));
    }
}
