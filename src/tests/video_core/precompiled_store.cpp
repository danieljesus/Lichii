// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/precompiled_slow.h"
#include "video_core/precompiled_store.h"

namespace {

using VideoCommon::PrecompiledStore;
using State = PrecompiledStore::RecordState;
using Kind = PrecompiledStore::BlobKind;

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("eden-precompiled-store-" + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
    std::filesystem::path Data() const {
        return path / "kept.bin";
    }
    std::filesystem::path Index() const {
        return path / "kept_index.bin";
    }
};

std::vector<u8> Bytes(std::string_view text) {
    return {text.begin(), text.end()};
}

PrecompiledStore::Record PreparedRecord(u32 index, u32 info, u32 spirv) {
    PrecompiledStore::Record record;
    record.index = index;
    record.key_hash = 0x1000 + index;
    record.env_count = 2;
    record.envs[0] = 7;
    record.envs[1] = 8;
    record.infos[0] = info;
    record.spirv[0] = spirv;
    return record;
}

std::string ReadBlob(const std::filesystem::path& data, const PrecompiledStore::Blob& blob) {
    std::ifstream file(data, std::ios::binary);
    file.seekg(static_cast<std::streamoff>(blob.offset));
    std::string bytes(blob.size, '\0');
    file.read(bytes.data(), blob.size);
    return bytes;
}

} // Anonymous namespace

TEST_CASE("PrecompiledStore: a later open continues with what a run kept", "[video_core]") {
    TempDir dir;
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "stamp A", 4, loaded));
        REQUIRE_FALSE(loaded.resumed);
        REQUIRE(loaded.states.size() == 4);
        const u32 info = store.AddBlob(Kind::Info, 11, Bytes("info"));
        const u32 spirv = store.AddBlob(Kind::Spirv, 11, Bytes("spirv"));
        // The same bytes are kept once per kind.
        REQUIRE(store.AddBlob(Kind::Info, 11, Bytes("info")) == info);
        REQUIRE(info != spirv);
        REQUIRE(store.MarkStarted(2));
        store.AddRecord(PreparedRecord(2, info, spirv));
        REQUIRE(store.MarkStarted(0));
        store.MarkAbandoned(0);

        std::vector<PrecompiledStore::Blob> blobs;
        std::vector<PrecompiledStore::Record> records;
        store.TakePublished(0, blobs, records);
        REQUIRE(blobs.size() == 2);
        REQUIRE(records.size() == 1);
        REQUIRE(records[0].index == 2);
        store.TakePublished(2, blobs, records);
        REQUIRE(blobs.empty());
        REQUIRE(records.empty());
    }
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "stamp A", 4, loaded));
    REQUIRE(loaded.resumed);
    REQUIRE(loaded.interrupted == 0);
    REQUIRE(loaded.states[0] == State::Pending);
    REQUIRE(loaded.states[2] == State::Prepared);
    REQUIRE(loaded.records.size() == 1);
    REQUIRE(loaded.records[0].key_hash == 0x1002);
    REQUIRE(loaded.records[0].envs[1] == 8);
    REQUIRE(loaded.blobs.size() == 2);
    REQUIRE(ReadBlob(dir.Data(), loaded.blobs[loaded.records[0].infos[0]]) == "info");
    REQUIRE(ReadBlob(dir.Data(), loaded.blobs[loaded.records[0].spirv[0]]) == "spirv");
    // A blob kept before is found again, a new one follows the others.
    REQUIRE(store.AddBlob(Kind::Spirv, 11, Bytes("spirv")) == loaded.records[0].spirv[0]);
    const u32 more = store.AddBlob(Kind::Info, 12, Bytes("more"));
    REQUIRE(more == 2);
    store.AddRecord(PreparedRecord(1, more, PrecompiledStore::NoBlob));
    store.Close();

    PrecompiledStore again;
    REQUIRE(again.Open(dir.Data(), dir.Index(), "stamp A", 4, loaded));
    REQUIRE(loaded.records.size() == 2);
    REQUIRE(ReadBlob(dir.Data(), loaded.blobs[more]) == "more");
}

TEST_CASE("PrecompiledStore: another stamp or record count starts again", "[video_core]") {
    TempDir dir;
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "stamp A", 4, loaded));
        store.AddRecord(PreparedRecord(1, store.AddBlob(Kind::Info, 1, Bytes("x")),
                                       PrecompiledStore::NoBlob));
    }
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "stamp B", 4, loaded));
        REQUIRE_FALSE(loaded.resumed);
        REQUIRE(loaded.records.empty());
    }
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "stamp B", 5, loaded));
    REQUIRE_FALSE(loaded.resumed);
    REQUIRE(loaded.states.size() == 5);
}

TEST_CASE("PrecompiledStore: a cut-off index keeps the entries before the cut", "[video_core]") {
    TempDir dir;
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 8, loaded));
        store.AddRecord(PreparedRecord(3, store.AddBlob(Kind::Info, 1, Bytes("a")),
                                       PrecompiledStore::NoBlob));
        store.AddRecord(PreparedRecord(4, store.AddBlob(Kind::Info, 2, Bytes("b")),
                                       PrecompiledStore::NoBlob));
    }
    // Cut the last record's entry in half.
    const auto size = std::filesystem::file_size(dir.Index());
    std::filesystem::resize_file(dir.Index(), size - 30);
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 8, loaded));
        REQUIRE(loaded.resumed);
        REQUIRE(loaded.states[3] == State::Prepared);
        REQUIRE(loaded.states[4] == State::Pending);
        // The next entries follow the last whole one.
        store.AddRecord(PreparedRecord(5, PrecompiledStore::NoBlob, PrecompiledStore::NoBlob));
    }
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 8, loaded));
    REQUIRE(loaded.states[3] == State::Prepared);
    REQUIRE(loaded.states[5] == State::Prepared);
}

TEST_CASE("PrecompiledStore: an index naming data the file lacks stops there", "[video_core]") {
    TempDir dir;
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 8, loaded));
        store.AddRecord(PreparedRecord(1, store.AddBlob(Kind::Info, 1, Bytes("first")),
                                       PrecompiledStore::NoBlob));
        store.AddRecord(PreparedRecord(2, store.AddBlob(Kind::Info, 2, Bytes("second")),
                                       PrecompiledStore::NoBlob));
    }
    // As after a power loss: the data file lost its last blob, the index did not.
    const auto size = std::filesystem::file_size(dir.Data());
    std::filesystem::resize_file(dir.Data(), size - 3);
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 8, loaded));
    REQUIRE(loaded.states[1] == State::Prepared);
    REQUIRE(loaded.states[2] == State::Pending);
    REQUIRE(loaded.blobs.size() == 1);
}

TEST_CASE("PrecompiledStore: a record two runs never finished is given up", "[video_core]") {
    TempDir dir;
    for (int run = 0; run < 2; ++run) {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 4, loaded));
        if (run == 1) {
            // The first run's start of record 1 had no end: interrupted once, still tried.
            REQUIRE(loaded.interrupted == 1);
            REQUIRE(loaded.poisoned == 0);
            REQUIRE(loaded.states[1] == State::Pending);
        }
        REQUIRE(store.MarkStarted(1));
        // Ends like a crash: no record, no abandon.
    }
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 4, loaded));
        REQUIRE(loaded.poisoned == 1);
        REQUIRE(loaded.states[1] == State::Poisoned);
    }
    // Written down: found done (failed) from now on.
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 4, loaded));
    REQUIRE(loaded.poisoned == 0);
    REQUIRE(loaded.states[1] == State::Prepared);
    REQUIRE(loaded.records.size() == 1);
    REQUIRE(loaded.records[0].failed);
}

TEST_CASE("PrecompiledStore: files it cannot reopen for writing are kept, not started over",
          "[video_core]") {
    TempDir dir;
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "stamp", 4, loaded));
        REQUIRE(store.AddRecord(PreparedRecord(1, store.AddBlob(Kind::Info, 1, Bytes("info")),
                                               PrecompiledStore::NoBlob)));
    }
    const auto data_size = std::filesystem::file_size(dir.Data());
    const auto index_size = std::filesystem::file_size(dir.Index());
    std::filesystem::permissions(dir.Index(), std::filesystem::perms::owner_read |
                                                  std::filesystem::perms::group_read |
                                                  std::filesystem::perms::others_read);
    if (std::ofstream{dir.Index(), std::ios::binary | std::ios::app}) {
        SKIP("the index stays writable (running as root?)");
    }
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE_FALSE(store.Open(dir.Data(), dir.Index(), "stamp", 4, loaded));
        REQUIRE(loaded.records.empty());
    }
    REQUIRE(std::filesystem::file_size(dir.Data()) == data_size);
    REQUIRE(std::filesystem::file_size(dir.Index()) == index_size);
    std::filesystem::permissions(dir.Index(), std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add);
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "stamp", 4, loaded));
    REQUIRE(loaded.resumed);
    REQUIRE(loaded.records.size() == 1);
}

TEST_CASE("PrecompiledStore: files it cannot read are kept, not started over", "[video_core]") {
    TempDir dir;
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "stamp", 4, loaded));
        REQUIRE(store.AddRecord(PreparedRecord(1, store.AddBlob(Kind::Info, 1, Bytes("info")),
                                               PrecompiledStore::NoBlob)));
    }
    const auto data_size = std::filesystem::file_size(dir.Data());
    const auto index_size = std::filesystem::file_size(dir.Index());
    for (const auto& file : {dir.Index(), dir.Data()}) {
        INFO(file.filename().string());
        std::filesystem::permissions(file, std::filesystem::perms::owner_write);
        if (std::ifstream{file, std::ios::binary}) {
            std::filesystem::permissions(file, std::filesystem::perms::owner_all);
            SKIP("the file stays readable (running as root?)");
        }
        {
            PrecompiledStore store;
            PrecompiledStore::Loaded loaded;
            REQUIRE_FALSE(store.Open(dir.Data(), dir.Index(), "stamp", 4, loaded));
            REQUIRE(loaded.records.empty());
        }
        std::filesystem::permissions(file, std::filesystem::perms::owner_read |
                                               std::filesystem::perms::owner_write);
        REQUIRE(std::filesystem::file_size(dir.Data()) == data_size);
        REQUIRE(std::filesystem::file_size(dir.Index()) == index_size);
    }
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "stamp", 4, loaded));
    REQUIRE(loaded.resumed);
    REQUIRE(loaded.records.size() == 1);
}

TEST_CASE("PrecompiledStore: read errors after opening keep the files", "[video_core]") {
    TempDir dir;
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "stamp", 4, loaded));
        REQUIRE(store.AddRecord(PreparedRecord(1, store.AddBlob(Kind::Info, 1, Bytes("info")),
                                               PrecompiledStore::NoBlob)));
    }
    const auto data_size = std::filesystem::file_size(dir.Data());
    const auto index_size = std::filesystem::file_size(dir.Index());
    // A directory in a file's place: on Linux and macOS it opens for reading, and its reads fail
    // (EISDIR) with libstdc++ throwing and libc++ returning no bytes as if the file were empty;
    // on Windows it does not open. Either way the other file must stay as it is.
    for (const auto& file : {dir.Index(), dir.Data()}) {
        INFO(file.filename().string());
        const auto aside = dir.path / "aside.bin";
        std::filesystem::rename(file, aside);
        std::filesystem::create_directory(file);
        {
            PrecompiledStore store;
            PrecompiledStore::Loaded loaded;
            REQUIRE_FALSE(store.Open(dir.Data(), dir.Index(), "stamp", 4, loaded));
            REQUIRE(loaded.records.empty());
        }
        REQUIRE(std::filesystem::is_directory(file));
        std::filesystem::remove(file);
        std::filesystem::rename(aside, file);
        REQUIRE(std::filesystem::file_size(dir.Data()) == data_size);
        REQUIRE(std::filesystem::file_size(dir.Index()) == index_size);
    }
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "stamp", 4, loaded));
    REQUIRE(loaded.resumed);
    REQUIRE(loaded.records.size() == 1);
}

TEST_CASE("PrecompiledStore: no start marker once the store is closed", "[video_core]") {
    TempDir dir;
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "stamp", 4, loaded));
    REQUIRE(store.MarkStarted(0));
    store.Close();
    REQUIRE_FALSE(store.MarkStarted(1));
}

TEST_CASE("PrecompiledStore: a loss after a finished re-preparation gives up on the driver cache",
          "[video_core]") {
    using VideoCommon::ActOnDriverCache;
    using VideoCommon::DriverCacheAction;
    using VideoCommon::DriverCacheVerdict;
    TempDir dir;
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 2, loaded));
        REQUIRE(loaded.driver_cache_losses == 0);
        REQUIRE(store.AddRecord(PreparedRecord(0, store.AddBlob(Kind::Info, 1, Bytes("zero")),
                                               PrecompiledStore::NoBlob)));
    }
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 2, loaded));
        REQUIRE(ActOnDriverCache(DriverCacheVerdict::Lost, loaded.driver_cache_losses,
                                 loaded.driver_cache_pending,
                                 loaded.driver_cache_gave_up) == DriverCacheAction::Requeue);
        REQUIRE(store.MarkDriverCacheLost(loaded) == size_t{1});
        REQUIRE(loaded.driver_cache_losses == 1);
        REQUIRE(loaded.driver_cache_pending == 1);
    }
    {
        // Lost again before record 0 is prepared again: no new mark.
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 2, loaded));
        REQUIRE(loaded.driver_cache_losses == 1);
        REQUIRE(loaded.driver_cache_pending == 1);
        REQUIRE(ActOnDriverCache(DriverCacheVerdict::Lost, loaded.driver_cache_losses,
                                 loaded.driver_cache_pending,
                                 loaded.driver_cache_gave_up) == DriverCacheAction::Wait);
        REQUIRE(store.MarkStarted(0));
        REQUIRE(store.AddRecord(PreparedRecord(0, store.AddBlob(Kind::Info, 1, Bytes("zero")),
                                               PrecompiledStore::NoBlob)));
    }
    {
        // Prepared again, then lost again: the driver's cache can't hold them.
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 2, loaded));
        REQUIRE(loaded.states[0] == State::Prepared);
        REQUIRE(loaded.driver_cache_losses == 1);
        REQUIRE(loaded.driver_cache_pending == 0);
        REQUIRE(ActOnDriverCache(DriverCacheVerdict::Lost, loaded.driver_cache_losses,
                                 loaded.driver_cache_pending,
                                 loaded.driver_cache_gave_up) == DriverCacheAction::GiveUp);
        REQUIRE(store.MarkDriverCacheGaveUp(loaded));
        REQUIRE(loaded.driver_cache_gave_up);
        REQUIRE(loaded.states[0] == State::Prepared);
    }
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 2, loaded));
    REQUIRE(loaded.driver_cache_gave_up);
    REQUIRE(loaded.driver_cache_losses == 1);
    REQUIRE(loaded.states[0] == State::Prepared);
    REQUIRE(loaded.records.size() == 1);
    REQUIRE(ActOnDriverCache(DriverCacheVerdict::Lost, loaded.driver_cache_losses,
                             loaded.driver_cache_pending,
                             loaded.driver_cache_gave_up) == DriverCacheAction::None);
}

TEST_CASE("PrecompiledStore: a driver cache loss makes prepared records pending again",
          "[video_core]") {
    TempDir dir;
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 4, loaded));
        REQUIRE(store.AddRecord(PreparedRecord(0, store.AddBlob(Kind::Info, 1, Bytes("zero")),
                                               PrecompiledStore::NoBlob)));
        PrecompiledStore::Record failed;
        failed.index = 1;
        failed.failed = true;
        REQUIRE(store.AddRecord(failed));
        REQUIRE(store.AddRecord(PreparedRecord(2, store.AddBlob(Kind::Info, 2, Bytes("two")),
                                               PrecompiledStore::NoBlob)));
    }
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 4, loaded));
        REQUIRE(loaded.states[0] == State::Prepared);
        // Records with infos to keep go back; the failed one would fail again.
        REQUIRE(store.MarkDriverCacheLost(loaded) == size_t{2});
        REQUIRE(loaded.states[0] == State::Pending);
        REQUIRE(loaded.states[1] == State::Prepared);
        REQUIRE(loaded.states[2] == State::Pending);
        REQUIRE(loaded.states[3] == State::Pending);
        // Still kept for draws.
        REQUIRE(loaded.records.size() == 3);
    }
    {
        // Every later open finds them pending, with their kept infos, until prepared again.
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 4, loaded));
        REQUIRE(loaded.states[0] == State::Pending);
        REQUIRE(loaded.states[1] == State::Prepared);
        REQUIRE(loaded.states[2] == State::Pending);
        REQUIRE(loaded.records.size() == 3);
        REQUIRE(loaded.blobs.size() == 2);
        REQUIRE(store.MarkStarted(0));
        // The same infos as before: the same blob, nothing new in the data file.
        const u32 info = store.AddBlob(Kind::Info, 1, Bytes("zero"));
        REQUIRE(info == loaded.records[0].infos[0]);
        REQUIRE(store.AddRecord(PreparedRecord(0, info, PrecompiledStore::NoBlob)));
    }
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 4, loaded));
    REQUIRE(loaded.states[0] == State::Prepared);
    REQUIRE(loaded.states[2] == State::Pending);
    REQUIRE(loaded.interrupted == 0);
    REQUIRE(loaded.blobs.size() == 2);
    // One kept record per index: the one prepared again replaced the one before the loss.
    REQUIRE(loaded.records.size() == 3);
    REQUIRE(std::ranges::count_if(loaded.records, [](const PrecompiledStore::Record& record) {
                return record.index == 0;
            }) == 1);
}

TEST_CASE("PrecompiledStore: start counts survive a driver cache loss", "[video_core]") {
    TempDir dir;
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 4, loaded));
        // Record 0 is started and prepared; record 3 is started and never finished (a crash).
        REQUIRE(store.MarkStarted(0));
        REQUIRE(store.AddRecord(PreparedRecord(0, store.AddBlob(Kind::Info, 1, Bytes("zero")),
                                               PrecompiledStore::NoBlob)));
        REQUIRE(store.MarkStarted(3));
    }
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 4, loaded));
        REQUIRE(loaded.interrupted == 1);
        REQUIRE(store.MarkDriverCacheLost(loaded) == size_t{1});
        // Both crash once more after the loss.
        REQUIRE(store.MarkStarted(0));
        REQUIRE(store.MarkStarted(3));
    }
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 4, loaded));
    // Record 3's start before the loss still counts: two crashes, given up on.
    REQUIRE(loaded.states[3] == State::Poisoned);
    // Record 0 finished before the loss: one crash since, still tried.
    REQUIRE(loaded.states[0] == State::Pending);
    REQUIRE(loaded.interrupted == 2);
    REQUIRE(loaded.poisoned == 1);
    // Its kept infos still serve draws.
    REQUIRE(loaded.records.size() == 1);
}

TEST_CASE("PrecompiledStore: a record prepared before a loss and crashing twice after is poisoned",
          "[video_core]") {
    TempDir dir;
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 2, loaded));
        REQUIRE(store.MarkStarted(0));
        REQUIRE(store.AddRecord(PreparedRecord(0, store.AddBlob(Kind::Info, 1, Bytes("zero")),
                                               PrecompiledStore::NoBlob)));
    }
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 2, loaded));
        REQUIRE(loaded.interrupted == 0);
        REQUIRE(store.MarkDriverCacheLost(loaded) == size_t{1});
        REQUIRE(store.MarkStarted(0));
        // Ends like a crash.
    }
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 2, loaded));
        REQUIRE(loaded.states[0] == State::Pending);
        REQUIRE(loaded.interrupted == 1);
        REQUIRE(loaded.poisoned == 0);
        REQUIRE(store.MarkStarted(0));
        // Ends like a crash again.
    }
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 2, loaded));
    REQUIRE(loaded.states[0] == State::Poisoned);
    REQUIRE(loaded.poisoned == 1);
}

TEST_CASE("PrecompiledStore: a complete boot load is kept for later opens", "[video_core]") {
    TempDir dir;
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 2, loaded));
        REQUIRE_FALSE(loaded.boot_load_complete);
        REQUIRE(store.MarkBootLoadComplete(loaded));
        REQUIRE(loaded.boot_load_complete);
        REQUIRE(store.AddRecord(PreparedRecord(0, store.AddBlob(Kind::Info, 1, Bytes("zero")),
                                               PrecompiledStore::NoBlob)));
    }
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 2, loaded));
        REQUIRE(loaded.boot_load_complete);
        REQUIRE(store.MarkDriverCacheLost(loaded) == size_t{1});
    }
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 2, loaded));
    // Still complete after a loss, which the open replays.
    REQUIRE(loaded.boot_load_complete);
    REQUIRE(loaded.driver_cache_losses == 1);
    REQUIRE(loaded.states[0] == State::Pending);
    REQUIRE(loaded.records.size() == 1);
    // A store closed: no mark.
    store.Close();
    PrecompiledStore::Loaded fresh;
    REQUIRE_FALSE(store.MarkBootLoadComplete(fresh));
    REQUIRE_FALSE(fresh.boot_load_complete);
}

TEST_CASE("PrecompiledStore: no driver cache mark noted once the store is closed", "[video_core]") {
    TempDir dir;
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 4, loaded));
    REQUIRE(store.AddRecord(
        PreparedRecord(0, store.AddBlob(Kind::Info, 1, Bytes("zero")), PrecompiledStore::NoBlob)));
    store.Close();
    PrecompiledStore::Loaded reopened;
    {
        PrecompiledStore other;
        REQUIRE(other.Open(dir.Data(), dir.Index(), "s", 4, reopened));
    }
    REQUIRE_FALSE(store.MarkDriverCacheLost(reopened).has_value());
    REQUIRE(reopened.states[0] == State::Prepared);
    REQUIRE(reopened.driver_cache_losses == 0);
    REQUIRE_FALSE(store.MarkDriverCacheGaveUp(reopened));
    REQUIRE_FALSE(reopened.driver_cache_gave_up);
    PrecompiledStore::Loaded again;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "s", 4, again));
    REQUIRE(again.driver_cache_losses == 0);
    REQUIRE_FALSE(again.driver_cache_gave_up);
    REQUIRE(again.states[0] == State::Prepared);
}

#if !defined(_WIN32)
TEST_CASE("PrecompiledStore: a file that is not a regular file keeps the other", "[video_core]") {
    // A device in a file's place reads no bytes, with no error, from every standard library, and
    // opens for writing: taken for an empty index, the store started again, emptying the data
    // file and writing its new index into the device.
    TempDir dir;
    {
        PrecompiledStore store;
        PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(dir.Data(), dir.Index(), "stamp", 4, loaded));
        REQUIRE(store.AddRecord(PreparedRecord(1, store.AddBlob(Kind::Info, 1, Bytes("info")),
                                               PrecompiledStore::NoBlob)));
    }
    const auto data_size = std::filesystem::file_size(dir.Data());
    const auto index_size = std::filesystem::file_size(dir.Index());
    for (const auto& file : {dir.Index(), dir.Data()}) {
        INFO(file.filename().string());
        const auto aside = dir.path / "aside.bin";
        std::filesystem::rename(file, aside);
        std::filesystem::create_symlink("/dev/null", file);
        {
            PrecompiledStore store;
            PrecompiledStore::Loaded loaded;
            REQUIRE_FALSE(store.Open(dir.Data(), dir.Index(), "stamp", 4, loaded));
            REQUIRE(loaded.records.empty());
        }
        std::filesystem::remove(file);
        std::filesystem::rename(aside, file);
        REQUIRE(std::filesystem::file_size(dir.Data()) == data_size);
        REQUIRE(std::filesystem::file_size(dir.Index()) == index_size);
    }
    PrecompiledStore store;
    PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(dir.Data(), dir.Index(), "stamp", 4, loaded));
    REQUIRE(loaded.resumed);
    REQUIRE(loaded.records.size() == 1);
}
#endif
