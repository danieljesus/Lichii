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

using VideoCommon::PrecompiledOrderKey;
using VideoCommon::PrecompiledSlowRecords;
using namespace std::chrono_literals;

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("eden-precompiled-slow-" + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
    std::filesystem::path Slow() const {
        return path / "precompiled_slow.bin";
    }
};

void WriteBytes(const std::filesystem::path& path, const std::string& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string ReadBytes(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

std::string Header(std::string_view magic = PrecompiledSlowRecords::Magic,
                   u32 version = PrecompiledSlowRecords::Version) {
    std::string bytes{magic};
    bytes.append(reinterpret_cast<const char*>(&version), sizeof(version));
    return bytes;
}

std::string Entry(u64 key) {
    return {reinterpret_cast<const char*>(&key), sizeof(key)};
}

} // Anonymous namespace

TEST_CASE("Precompiled order puts slow records after all others", "[video_core][precompiled]") {
    std::vector<std::pair<u32, PrecompiledOrderKey>> records{
        {0, {true, 0, 0}},  // a slow compute record
        {1, {false, 2, 5}}, // a pipeline the disk cache holds, late in its pair
        {2, {false, 0, 0}}, // compute
        {3, {true, 1, 0}},  // slow graphics
        {4, {false, 1, 1}},
    };
    std::ranges::stable_sort(records,
                             [](const auto& a, const auto& b) { return a.second < b.second; });
    std::vector<u32> order;
    for (const auto& record : records) {
        order.push_back(record.first);
    }
    // The preparation's own order among the others, then the slow ones in theirs.
    REQUIRE(order == std::vector<u32>{2, 4, 1, 0, 3});
}

TEST_CASE("One slow precompiled record at a time", "[video_core][precompiled]") {
    REQUIRE(VideoCommon::MayStartPrecompiled(false, 0));
    REQUIRE(VideoCommon::MayStartPrecompiled(false, 1));
    REQUIRE(VideoCommon::MayStartPrecompiled(true, 0));
    REQUIRE_FALSE(VideoCommon::MayStartPrecompiled(true, 1));
    REQUIRE_FALSE(VideoCommon::MayStartPrecompiled(true, 2));
    REQUIRE_FALSE(VideoCommon::IsSlowDriverStage(10s));
    REQUIRE(VideoCommon::IsSlowDriverStage(10001ms));
    REQUIRE(VideoCommon::IsSlowDriverStage(3min));
}

TEST_CASE("Slow precompiled marks persist across loads", "[video_core][precompiled]") {
    TempDir dir;
    {
        PrecompiledSlowRecords slow;
        slow.Load(dir.Slow()); // missing: no marks
        REQUIRE(slow.Count() == 0);
        REQUIRE(slow.Note(0x1234));
        REQUIRE(slow.Note(0x5678));
        REQUIRE_FALSE(slow.Note(0x1234)); // already marked
    }
    PrecompiledSlowRecords slow;
    slow.Load(dir.Slow());
    REQUIRE(slow.Count() == 2);
    REQUIRE(slow.Contains(0x1234));
    REQUIRE(slow.Contains(0x5678));
    REQUIRE_FALSE(slow.Contains(0x9abc));
}

TEST_CASE("Slow precompiled marks: another magic or version is no marks, then started again",
          "[video_core][precompiled]") {
    TempDir dir;
    for (const std::string& header :
         {Header("NX2PSLWX"), Header(PrecompiledSlowRecords::Magic, 2), std::string{"NX2"}}) {
        WriteBytes(dir.Slow(), header + Entry(0x1111));
        PrecompiledSlowRecords slow;
        slow.Load(dir.Slow());
        REQUIRE(slow.Count() == 0);
        REQUIRE(slow.Note(0x2222));
        PrecompiledSlowRecords reloaded;
        reloaded.Load(dir.Slow());
        REQUIRE(reloaded.Count() == 1);
        REQUIRE(reloaded.Contains(0x2222));
    }
}

TEST_CASE("Slow precompiled marks: a torn last entry is dropped", "[video_core][precompiled]") {
    TempDir dir;
    WriteBytes(dir.Slow(), Header() + Entry(0x1111) + std::string("\x22\x22\x22", 3));
    PrecompiledSlowRecords slow;
    slow.Load(dir.Slow());
    REQUIRE(slow.Count() == 1);
    REQUIRE(slow.Contains(0x1111));
    // The next mark lands on an entry boundary.
    REQUIRE(slow.Note(0x3333));
    PrecompiledSlowRecords reloaded;
    reloaded.Load(dir.Slow());
    REQUIRE(reloaded.Count() == 2);
    REQUIRE(reloaded.Contains(0x1111));
    REQUIRE(reloaded.Contains(0x3333));
}

TEST_CASE("Slow precompiled marks stop at the cap", "[video_core][precompiled]") {
    TempDir dir;
    std::string bytes = Header();
    for (u64 key = 0; key < PrecompiledSlowRecords::MaxEntries + 10; ++key) {
        bytes += Entry(key);
    }
    WriteBytes(dir.Slow(), bytes);
    PrecompiledSlowRecords slow;
    slow.Load(dir.Slow());
    REQUIRE(slow.Count() == PrecompiledSlowRecords::MaxEntries);
    REQUIRE_FALSE(slow.Note(0xffff'ffff));
    REQUIRE_FALSE(slow.Contains(0xffff'ffff));
}

TEST_CASE("Slow precompiled marks: an unreadable or unwritable file is no marks",
          "[video_core][precompiled]") {
    TempDir dir;
    // A directory where the file should be: nothing read, nothing written, the mark holds for
    // this session only.
    std::filesystem::create_directories(dir.Slow());
    PrecompiledSlowRecords slow;
    slow.Load(dir.Slow());
    REQUIRE(slow.Count() == 0);
    REQUIRE_FALSE(slow.Note(0x1234));
    REQUIRE(slow.Contains(0x1234));
    // A file in a directory that isn't there, as a full or read-only disk fails an append.
    PrecompiledSlowRecords missing_dir;
    missing_dir.Load(dir.path / "missing" / "precompiled_slow.bin");
    REQUIRE_FALSE(missing_dir.Note(0x5678));
    REQUIRE(missing_dir.Contains(0x5678));
    // A valid file whose appends fail.
    WriteBytes(dir.path / "valid.bin", Header() + Entry(0x1111));
    PrecompiledSlowRecords valid;
    valid.Load(dir.path / "valid.bin");
    std::filesystem::remove(dir.path / "valid.bin");
    std::filesystem::create_directories(dir.path / "valid.bin");
    REQUIRE_FALSE(valid.Note(0x2222));
    REQUIRE(valid.Contains(0x1111));
    REQUIRE(valid.Contains(0x2222));
}

TEST_CASE("Slow precompiled marks leave the kept store's files as they are",
          "[video_core][precompiled]") {
    TempDir dir;
    const auto data = dir.path / "kept.bin";
    const auto index = dir.path / "kept_index.bin";
    {
        VideoCommon::PrecompiledStore store;
        VideoCommon::PrecompiledStore::Loaded loaded;
        REQUIRE(store.Open(data, index, "stamp\n", 4, loaded));
        REQUIRE(store.MarkStarted(1));
        VideoCommon::PrecompiledStore::Record record;
        record.index = 1;
        record.key_hash = 0x42;
        record.failed = true;
        REQUIRE(store.AddRecord(record));
    }
    const std::string data_before = ReadBytes(data);
    const std::string index_before = ReadBytes(index);
    PrecompiledSlowRecords slow;
    slow.Load(dir.Slow());
    REQUIRE(slow.Note(0x42));
    REQUIRE(ReadBytes(data) == data_before);
    REQUIRE(ReadBytes(index) == index_before);
    // The store, written in the format build 14 reads, opens as before.
    VideoCommon::PrecompiledStore store;
    VideoCommon::PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(data, index, "stamp\n", 4, loaded));
    REQUIRE(loaded.resumed);
    REQUIRE(loaded.states[1] == VideoCommon::PrecompiledStore::RecordState::Prepared);
}
