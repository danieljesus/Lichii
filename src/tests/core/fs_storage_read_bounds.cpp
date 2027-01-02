// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "common/zstd_compression.h"
#include "core/crypto/ncz_cache.h"
#include "core/crypto/ncz_decompressor.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/vfs/vfs_offset.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/service/filesystem/fsp/fs_i_storage.h"
#include "core/hle/service/server_manager.h"
#include "tests/audio_core/sysmix_test_context.h"

// The length and the output buffer are separate arguments of the request.
TEST_CASE("IStorage reads no more than the output buffer holds", "[core][fs][ipc]") {
    SysmixTests::Context context;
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
        kernel.RunOnHostCoreProcess("fs-storage-bounds-test", [&] { server.LoopProcess(); }));
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);

    constexpr u32 BufferSize = 64;
    constexpr u64 BufferOffset = 0x100;
    Service::FileSystem::IStorage storage{
        context.system,
        std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>(0x100, 0x11), "romfs.bin")};
    std::fill_n(context.backing, SysmixTests::Context::Size, u8{0xa5});

    const auto read_storage = [&](Service::FileSystem::IStorage& target, s64 length) {
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.num_buf_b_descriptors.Assign(1);
        // B descriptor at words 2-4, three padding words, CMIF at word 8, raw data at word 12.
        header.data_size.Assign(3 + 4 + 4);
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::BufferDescriptorABW buffer{};
        buffer.size_bits_0_31 = BufferSize;
        buffer.address_bits_0_31 =
            static_cast<u32>(SysmixTests::Context::Base + BufferOffset);
        std::memcpy(words.data() + 2, &buffer, sizeof(buffer));
        words[8] = 0x49434653; // SFCI
        words[10] = 0;         // IStorage::Read, from offset 0
        std::memcpy(words.data() + 14, &length, sizeof(length));

        Service::HLERequestContext request{kernel, context.Memory(), nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        target.InvokeRequest(request);
        REQUIRE(request.CommandBuffer()[4] == 0x4f434653); // SFCO
        return Result{request.CommandBuffer()[6]};
    };
    const auto read = [&](s64 length) { return read_storage(storage, length); };
    const u8* const out = context.backing + BufferOffset;
    const auto filled = [&](u32 begin, u32 end, u8 expected) {
        return std::all_of(out + begin, out + end, [=](u8 value) { return value == expected; });
    };

    SECTION("a longer read is refused and writes nothing") {
        CHECK(read(BufferSize + 1) == FileSys::ResultInvalidSize);
        CHECK(filled(0, BufferSize * 2, 0xa5));
    }
    SECTION("a read of the whole buffer works") {
        CHECK(read(BufferSize) == ResultSuccess);
        CHECK(filled(0, BufferSize, 0x11));
        CHECK(filled(BufferSize, BufferSize * 2, 0xa5));
    }
    SECTION("a shorter read leaves the rest of the buffer alone") {
        CHECK(read(BufferSize / 2) == ResultSuccess);
        CHECK(filled(0, BufferSize / 2, 0x11));
        CHECK(filled(BufferSize / 2, BufferSize * 2, 0xa5));
    }
    SECTION("the game gets solid NCZ data or a storage error") {
        constexpr std::size_t Header = 0x4000;
        constexpr auto Size = Header + BufferSize;
        std::vector<u8> bytes(Header + 16 + 64);
        std::memcpy(bytes.data() + Header, "NCZSECTN", 8);
        const std::array<u64_le, 4> section{1, Header, BufferSize, 1};
        std::memcpy(bytes.data() + Header + 8, section.data(), sizeof(section));
        std::array<u8, BufferSize> payload{};
        payload.fill(0x33);
        const auto frame =
            Common::Compression::CompressDataZSTDDefault(payload.data(), payload.size());
        bytes.insert(bytes.end(), frame.begin(), frame.end());

        struct QuotaCache final : Core::Crypto::NczCache {
            using NczCache::NczCache;
            bool small_full = true;
            bool disk_full = false;
            bool Write(std::span<const u8> input, u64 offset) override {
                if (offset && (Folder().filename() == "small" ? small_full : disk_full)) {
                    return false;
                }
                return NczCache::Write(input, offset);
            }
        };
        const bool both_full = GENERATE(false, true);
        CAPTURE(both_full);
        const auto root = Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) /
                          (both_full ? "both" : "one");
        Core::Crypto::NczCache::SetFreeSpaceProviderForTest(
            [](const std::filesystem::path&) -> std::optional<u64> { return u64{12} << 30; });
        SCOPE_EXIT {
            Core::Crypto::NczCache::SetFreeSpaceProviderForTest(nullptr);
        };
        auto cache = std::make_unique<QuotaCache>(Size, std::vector{root / "small", root / "disk"});
        auto* const disk = cache.get();
        disk->disk_full = both_full;
        REQUIRE(disk->Folder() == root / "small");
        const auto file = Core::Crypto::DecompressNCZ(
            std::make_shared<FileSys::VectorVfsFile>(std::move(bytes)), "synthetic.nca",
            std::move(cache));
        REQUIRE(file);
        REQUIRE(file->GetSize() == Size);
        Service::FileSystem::IStorage compressed{
            context.system, std::make_shared<FileSys::OffsetVfsFile>(file, BufferSize, Header)};
        auto& fs = context.system.GetFileSystemController();
        if (both_full) {
            CHECK(read_storage(compressed, BufferSize) == FileSys::ResultDataCorrupted);
            CHECK_FALSE(disk->IsOpen());
            CHECK(fs.FailedNczCacheSize() == Size);
            CHECK(read(BufferSize) == ResultSuccess);
            disk->small_full = false;
            disk->disk_full = false;
        }
        CHECK(read_storage(compressed, BufferSize) == ResultSuccess);
        CHECK(filled(0, BufferSize, 0x33));
        if (!both_full) {
            CHECK(disk->Folder() == root / "disk");
            CHECK(fs.FailedNczCacheSize() == 0);
        }
        fs.Reset();
        CHECK(fs.FailedNczCacheSize() == 0);
    }
}
