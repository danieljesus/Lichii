// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/fs/file_lock.h"
#include "video_core/precompiled_old_versions.h"

namespace {

using VideoCommon::FindOldPrecompiledStores;
using VideoCommon::OldPrecompiledStore;
using VideoCommon::OldPrecompiledStoreIdle;
using VideoCommon::PrecompiledDirEntry;
using VideoCommon::RemoveOldPrecompiledStores;
using namespace std::chrono_literals;

constexpr u32 Version = 54;
constexpr std::array<u32, 2> Compatible{53, 52};

const std::filesystem::file_time_type Now = std::filesystem::file_time_type::clock::now();
const std::filesystem::file_time_type Idle = Now - OldPrecompiledStoreIdle - 24h;

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("eden-precompiled-old-versions-" + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

/// Makes the file, last written at `written`
void Touch(const std::filesystem::path& path,
           std::filesystem::file_time_type written = std::filesystem::file_time_type::clock::now() -
                                                     OldPrecompiledStoreIdle - 24h) {
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file << "x";
    }
    std::filesystem::last_write_time(path, written);
}

std::vector<std::string> Names(const std::filesystem::path& directory) {
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator{directory}) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

std::vector<PrecompiledDirEntry> IdleEntries(const std::vector<std::string>& names) {
    std::vector<PrecompiledDirEntry> entries;
    for (const std::string& name : names) {
        entries.push_back({name, Idle});
    }
    return entries;
}

} // Anonymous namespace

TEST_CASE("An older version's precompiled store is found, a compatible one's is not",
          "[video_core][precompiled][precompiled_old_versions]") {
    const std::vector<PrecompiledDirEntry> entries = IdleEntries({
        // Version 51: every store file, and its lock
        "precompiled_slow.fork-v51.bin",
        "precompiled_kept.fork-v51.bin",
        "precompiled_kept_index.fork-v51.bin.lock",
        "precompiled_kept_index.fork-v51.bin",
        // Version 9: the kept data alone
        "precompiled_kept.fork-v9.bin",
        // Version 50: the lock alone is never found
        "precompiled_kept_index.fork-v50.bin.lock",
        // Compatible, current and newer versions stay
        "precompiled_kept.fork-v53.bin",
        "precompiled_kept_index.fork-v52.bin",
        "precompiled_kept.fork-v54.bin",
        "precompiled_slow.fork-v54.bin",
        "precompiled_kept.fork-v55.bin",
        // Other files of an older version stay: not the store's
        "precompiled.fork-v51.nx2prep",
        "vulkan_pipelines.fork-v51.bin",
        "vulkan.fork-v51.bin",
        "precompiled_infos.fork-v51.bin",
        "precompiled_kept.fork-v51.bin.tmp",
        "precompiled_kept.fork-v51.bin.lock",
        "precompiled_slow.fork-v51.bin.lock",
        "lichii-cache.v2.bin",
        // Not a version as this build writes one
        "precompiled_kept.fork-v051.bin",
        "precompiled_kept.fork-v.bin",
        "precompiled_kept.fork-v5x.bin",
        "precompiled_kept.fork-v-1.bin",
        "precompiled_kept.fork-v99999999999.bin",
        "precompiled_kept.fork-v51",
        "precompiled_keptfork-v51.bin",
        "xprecompiled_kept.fork-v51.bin",
    });
    const std::vector<OldPrecompiledStore> expected{
        {.version = 9, .files = {"precompiled_kept.fork-v9.bin"}},
        {.version = 51,
         .files = {"precompiled_kept.fork-v51.bin", "precompiled_kept_index.fork-v51.bin",
                   "precompiled_slow.fork-v51.bin"}},
    };
    CHECK(FindOldPrecompiledStores(entries, Version, Compatible, Now) == expected);
}

TEST_CASE("Without compatible versions every older store is found",
          "[video_core][precompiled][precompiled_old_versions]") {
    const std::vector<PrecompiledDirEntry> entries =
        IdleEntries({"precompiled_kept.fork-v53.bin", "precompiled_slow.fork-v52.bin",
                     "precompiled_kept.fork-v54.bin"});
    const std::vector<OldPrecompiledStore> expected{
        {.version = 52, .files = {"precompiled_slow.fork-v52.bin"}},
        {.version = 53, .files = {"precompiled_kept.fork-v53.bin"}},
    };
    CHECK(FindOldPrecompiledStores(entries, Version, {}, Now) == expected);
    CHECK(FindOldPrecompiledStores({}, Version, Compatible, Now).empty());
}

TEST_CASE("An older store with a file written lately is kept",
          "[video_core][precompiled][precompiled_old_versions]") {
    const auto edge = Now - OldPrecompiledStoreIdle;
    const std::vector<PrecompiledDirEntry> entries{
        // Version 51: one file written yesterday keeps the whole store
        {"precompiled_kept.fork-v51.bin", Idle},
        {"precompiled_kept_index.fork-v51.bin", Idle},
        {"precompiled_slow.fork-v51.bin", Now - 24h},
        // Version 50: written just inside the period
        {"precompiled_kept.fork-v50.bin", edge + 1s},
        // Version 49: written exactly that long ago, so idle
        {"precompiled_kept.fork-v49.bin", edge},
        // Version 48: a lock written now doesn't count, being no store file
        {"precompiled_kept.fork-v48.bin", Idle},
        {"precompiled_kept_index.fork-v48.bin.lock", Now},
    };
    const std::vector<OldPrecompiledStore> expected{
        {.version = 48, .files = {"precompiled_kept.fork-v48.bin"}},
        {.version = 49, .files = {"precompiled_kept.fork-v49.bin"}},
    };
    CHECK(FindOldPrecompiledStores(entries, Version, Compatible, Now) == expected);
}

TEST_CASE("Older precompiled stores are removed from the directory, their locks kept",
          "[video_core][precompiled][precompiled_old_versions]") {
    const TempDir dir;
    for (const char* name : {
             "precompiled_kept.fork-v51.bin",
             "precompiled_kept_index.fork-v51.bin",
             "precompiled_kept_index.fork-v51.bin.lock",
             "precompiled_slow.fork-v51.bin",
             "precompiled_kept.fork-v50.bin",
             "precompiled_kept.fork-v53.bin",
             "precompiled_kept_index.fork-v53.bin",
             "precompiled_kept.fork-v54.bin",
             "precompiled_kept_index.fork-v54.bin",
             "precompiled_slow.fork-v54.bin",
             "precompiled.fork-v51.nx2prep",
             "vulkan_pipelines.fork-v51.bin",
         }) {
        Touch(dir.path / name);
    }
    // Version 49 was written lately: a build of it still runs
    Touch(dir.path / "precompiled_kept.fork-v49.bin",
          std::filesystem::file_time_type::clock::now());
    // A directory with a store file's name is not a file
    std::filesystem::create_directory(dir.path / "precompiled_kept.fork-v48.bin");
    CHECK(RemoveOldPrecompiledStores(dir.path, Version, Compatible) == 4);
    // Version 50's lock was made by taking it
    const std::vector<std::string> left{
        "precompiled.fork-v51.nx2prep",
        "precompiled_kept.fork-v48.bin",
        "precompiled_kept.fork-v49.bin",
        "precompiled_kept.fork-v53.bin",
        "precompiled_kept.fork-v54.bin",
        "precompiled_kept_index.fork-v50.bin.lock",
        "precompiled_kept_index.fork-v51.bin.lock",
        "precompiled_kept_index.fork-v53.bin",
        "precompiled_kept_index.fork-v54.bin",
        "precompiled_slow.fork-v54.bin",
        "vulkan_pipelines.fork-v51.bin",
    };
    CHECK(Names(dir.path) == left);
    // Nothing more the second time
    CHECK(RemoveOldPrecompiledStores(dir.path, Version, Compatible) == 0);
    CHECK(Names(dir.path) == left);
}

TEST_CASE("A store whose lock is held is left as it is",
          "[video_core][precompiled][precompiled_old_versions]") {
    const TempDir dir;
    Touch(dir.path / "precompiled_kept.fork-v51.bin");
    Touch(dir.path / "precompiled_kept.fork-v50.bin");
    const std::vector<std::string> locks{"precompiled_kept_index.fork-v50.bin.lock",
                                         "precompiled_kept_index.fork-v51.bin.lock"};
    {
        // Another emulator of version 51 preparing its store
        const Common::FS::FileLock held{dir.path / locks[1]};
        REQUIRE(held.Held());
        CHECK(RemoveOldPrecompiledStores(dir.path, Version, Compatible) == 1);
        CHECK(Names(dir.path) ==
              std::vector<std::string>{"precompiled_kept.fork-v51.bin", locks[0], locks[1]});
    }
    CHECK(RemoveOldPrecompiledStores(dir.path, Version, Compatible) == 1);
    CHECK(Names(dir.path) == locks);
}
