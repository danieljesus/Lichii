// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/precompiled_slow.h"
#include "video_core/precompiled_store.h"

namespace {

using VideoCommon::PrecompiledPick;
using VideoCommon::PrecompiledQueue;
using VideoCommon::PrecompiledSlowRecords;
using VideoCommon::SlowStageWatch;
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

std::string Entry(u64 key, u32 milliseconds = 12000) {
    const std::array<u32, 4> words{static_cast<u32>(key), static_cast<u32>(key >> 32), milliseconds,
                                   0};
    return {reinterpret_cast<const char*>(words.data()), sizeof(words)};
}

/// Version 1's entry: the key alone
std::string EntryV1(u64 key) {
    return {reinterpret_cast<const char*>(&key), sizeof(key)};
}

} // Anonymous namespace

TEST_CASE("Slow compute records go first, slow graphics records last",
          "[video_core][precompiled]") {
    REQUIRE(VideoCommon::QueueOf(false, true) == PrecompiledQueue::Normal);
    REQUIRE(VideoCommon::QueueOf(false, false) == PrecompiledQueue::Normal);
    REQUIRE(VideoCommon::QueueOf(true, true) == PrecompiledQueue::SlowCompute);
    REQUIRE(VideoCommon::QueueOf(true, false) == PrecompiledQueue::SlowGraphics);
}

TEST_CASE("Slow compute records in the slow lane, shortest recorded time first",
          "[video_core][precompiled]") {
    std::vector<VideoCommon::SlowComputeRecord> records{{10, 182400}, {11, 14000}, {12, 27600},
                                                        {13, 28300},  {14, 45800}, {15, 14000}};
    VideoCommon::OrderSlowCompute(records);
    std::vector<u32> order;
    for (const auto& record : records) {
        order.push_back(record.index);
    }
    // Equal times keep their order.
    REQUIRE(order == std::vector<u32>{11, 15, 12, 13, 14, 10});
}

TEST_CASE("One slow precompiled record in flight at a time", "[video_core][precompiled]") {
    using VideoCommon::PickPrecompiled;
    // The slow lane is free: a slow compute record takes it before anything else.
    REQUIRE(PickPrecompiled(true, true, true, 0) == PrecompiledPick::SlowCompute);
    // It is taken: the other lanes go on with the rest.
    REQUIRE(PickPrecompiled(true, true, true, 1) == PrecompiledPick::Normal);
    REQUIRE(PickPrecompiled(false, true, true, 0) == PrecompiledPick::Normal);
    // Slow graphics records only once the rest are submitted, one at a time.
    REQUIRE(PickPrecompiled(false, false, true, 0) == PrecompiledPick::SlowGraphics);
    REQUIRE(PickPrecompiled(false, false, true, 1) == PrecompiledPick::Wait);
    REQUIRE(PickPrecompiled(true, false, false, 1) == PrecompiledPick::Wait);
    REQUIRE(PickPrecompiled(true, false, true, 0) == PrecompiledPick::SlowCompute);
    REQUIRE(PickPrecompiled(false, false, false, 0) == PrecompiledPick::Done);
    REQUIRE(PickPrecompiled(false, false, false, 1) == PrecompiledPick::Done);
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
        REQUIRE(slow.Note(0x1234, 14000));
        REQUIRE(slow.Note(0x5678, 182400));
        REQUIRE_FALSE(slow.Note(0x1234, 14000)); // already marked with that time
        REQUIRE(slow.Note(0x1234, 15000));       // a new time replaces it
    }
    PrecompiledSlowRecords slow;
    slow.Load(dir.Slow());
    REQUIRE(slow.Count() == 2);
    REQUIRE(slow.Contains(0x1234));
    REQUIRE(slow.Milliseconds(0x1234) == 15000);
    REQUIRE(slow.Milliseconds(0x5678) == 182400);
    REQUIRE_FALSE(slow.Contains(0x9abc));
    REQUIRE(slow.Milliseconds(0x9abc) == 0);
}

TEST_CASE("Slow precompiled marks: another magic or version is no marks, then started again",
          "[video_core][precompiled]") {
    TempDir dir;
    // Version 1 (8-byte entries without a time) included: only the Deck's measurement copies have
    // one, and it is started again.
    for (const std::string& file :
         {Header("NX2PSLWX") + Entry(0x1111),
          Header(PrecompiledSlowRecords::Magic, 1) + EntryV1(0x1111) + EntryV1(0x3333),
          Header(PrecompiledSlowRecords::Magic, 3) + Entry(0x1111), std::string{"NX2"}}) {
        WriteBytes(dir.Slow(), file);
        PrecompiledSlowRecords slow;
        slow.Load(dir.Slow());
        REQUIRE(slow.Count() == 0);
        REQUIRE(slow.Note(0x2222, 20000));
        PrecompiledSlowRecords reloaded;
        reloaded.Load(dir.Slow());
        REQUIRE(reloaded.Count() == 1);
        REQUIRE(reloaded.Milliseconds(0x2222) == 20000);
    }
}

TEST_CASE("Slow precompiled marks: a torn last entry is dropped", "[video_core][precompiled]") {
    TempDir dir;
    WriteBytes(dir.Slow(), Header() + Entry(0x1111) + Entry(0x2222).substr(0, 11));
    PrecompiledSlowRecords slow;
    slow.Load(dir.Slow());
    REQUIRE(slow.Count() == 1);
    REQUIRE(slow.Contains(0x1111));
    // The next mark lands on an entry boundary.
    REQUIRE(slow.Note(0x3333, 30000));
    PrecompiledSlowRecords reloaded;
    reloaded.Load(dir.Slow());
    REQUIRE(reloaded.Count() == 2);
    REQUIRE(reloaded.Contains(0x1111));
    REQUIRE(reloaded.Milliseconds(0x3333) == 30000);
}

TEST_CASE("Slow precompiled marks: replaced times are compacted", "[video_core][precompiled]") {
    TempDir dir;
    std::string bytes = Header();
    for (u32 i = 0; i < PrecompiledSlowRecords::MaxFileEntries; ++i) {
        bytes += Entry(0x1111, 11000 + i);
    }
    WriteBytes(dir.Slow(), bytes);
    PrecompiledSlowRecords slow;
    slow.Load(dir.Slow());
    REQUIRE(slow.Count() == 1);
    REQUIRE(slow.Milliseconds(0x1111) == 11000 + PrecompiledSlowRecords::MaxFileEntries - 1);
    // The next mark writes the file again with one entry per record.
    REQUIRE(slow.Note(0x2222, 22000));
    REQUIRE(std::filesystem::file_size(dir.Slow()) == Header().size() + 2 * Entry(0).size());
    PrecompiledSlowRecords reloaded;
    reloaded.Load(dir.Slow());
    REQUIRE(reloaded.Count() == 2);
    REQUIRE(reloaded.Milliseconds(0x1111) == 11000 + PrecompiledSlowRecords::MaxFileEntries - 1);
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
    REQUIRE_FALSE(slow.Note(0xffff'ffff, 12000));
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
    REQUIRE_FALSE(slow.Note(0x1234, 12000));
    REQUIRE(slow.Contains(0x1234));
    // A file in a directory that isn't there, as a full or read-only disk fails an append.
    PrecompiledSlowRecords missing_dir;
    missing_dir.Load(dir.path / "missing" / "precompiled_slow.bin");
    REQUIRE_FALSE(missing_dir.Note(0x5678, 12000));
    REQUIRE(missing_dir.Contains(0x5678));
    // A valid file whose appends fail.
    WriteBytes(dir.path / "valid.bin", Header() + Entry(0x1111));
    PrecompiledSlowRecords valid;
    valid.Load(dir.path / "valid.bin");
    std::filesystem::remove(dir.path / "valid.bin");
    std::filesystem::create_directories(dir.path / "valid.bin");
    REQUIRE_FALSE(valid.Note(0x2222, 12000));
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
    REQUIRE(slow.Note(0x42, 12000));
    REQUIRE(ReadBytes(data) == data_before);
    REQUIRE(ReadBytes(index) == index_before);
    // The store, written in the format build 14 reads, opens as before.
    VideoCommon::PrecompiledStore store;
    VideoCommon::PrecompiledStore::Loaded loaded;
    REQUIRE(store.Open(data, index, "stamp\n", 4, loaded));
    REQUIRE(loaded.resumed);
    REQUIRE(loaded.states[1] == VideoCommon::PrecompiledStore::RecordState::Prepared);
}

TEST_CASE("A driver stage still running past the bound is marked while it runs, and keeps the "
          "mark through a kill until its end replaces the time",
          "[video_core][precompiled][precompiled_slow_running]") {
    TempDir dir;
    PrecompiledSlowRecords slow;
    slow.Load(dir.Slow());
    std::atomic<int> calls{};
    std::atomic<u32> called_index{};
    SlowStageWatch watch{50ms, [&](u64 key_hash, u32 index, u32 ms) {
                             slow.NoteRunning(key_hash, ms);
                             called_index = index;
                             ++calls;
                         }};
    const u64 ticket = watch.Begin(0x4242, 7);
    const auto give_up = std::chrono::steady_clock::now() + 10s;
    while (calls == 0 && std::chrono::steady_clock::now() < give_up) {
        std::this_thread::sleep_for(5ms);
    }
    REQUIRE(calls == 1);
    REQUIRE(called_index == 7);
    // Marked while the stage still runs, with the bound as its time so far
    REQUIRE(slow.Contains(0x4242));
    REQUIRE(slow.Milliseconds(0x4242) == 50);
    {
        // The process dies here: the next launch reads the mark from the file.
        PrecompiledSlowRecords next_launch;
        next_launch.Load(dir.Slow());
        REQUIRE(next_launch.Contains(0x4242));
        REQUIRE(next_launch.Milliseconds(0x4242) == 50);
    }
    // Once only, however long it runs
    std::this_thread::sleep_for(150ms);
    REQUIRE(calls == 1);
    // The stage ends: its full time replaces the bound.
    REQUIRE(watch.End(ticket));
    REQUIRE(slow.Note(0x4242, 182400));
    PrecompiledSlowRecords next_launch;
    next_launch.Load(dir.Slow());
    REQUIRE(next_launch.Milliseconds(0x4242) == 182400);
}

TEST_CASE("A driver stage that ends within the bound is not marked",
          "[video_core][precompiled][precompiled_slow_running]") {
    std::atomic<int> calls{};
    SlowStageWatch watch{100ms, [&](u64, u32, u32) { ++calls; }};
    const u64 first = watch.Begin(1, 1);
    const u64 second = watch.Begin(2, 2);
    REQUIRE_FALSE(watch.End(first));
    REQUIRE_FALSE(watch.End(second));
    REQUIRE_FALSE(watch.End(second)); // ended already
    std::this_thread::sleep_for(300ms);
    REQUIRE(calls == 0);
}

TEST_CASE("A running stage doesn't replace a marked record's last full time",
          "[video_core][precompiled][precompiled_slow_running]") {
    TempDir dir;
    PrecompiledSlowRecords slow;
    slow.Load(dir.Slow());
    REQUIRE(slow.Note(0x77, 27100));
    REQUIRE_FALSE(slow.NoteRunning(0x77, 10000));
    REQUIRE(slow.Milliseconds(0x77) == 27100);
    REQUIRE(slow.NoteRunning(0x78, 10000));
    REQUIRE(slow.Milliseconds(0x78) == 10000);
    PrecompiledSlowRecords next_launch;
    next_launch.Load(dir.Slow());
    REQUIRE(next_launch.Milliseconds(0x77) == 27100);
    REQUIRE(next_launch.Milliseconds(0x78) == 10000);
}

TEST_CASE("Driver cache check: most boot builds from the cache is kept, most compiled is lost",
          "[video_core][precompiled]") {
    using VideoCommon::DriverCacheVerdict;
    using VideoCommon::JudgeDriverCache;
    // An RTX 5080's boot loads: the driver folder intact, then a new empty one.
    REQUIRE(JudgeDriverCache(1006, 1029, 66152) == DriverCacheVerdict::Kept);
    REQUIRE(JudgeDriverCache(89, 967, 63096) == DriverCacheVerdict::Lost);
    // Half from the cache is not under half.
    REQUIRE(JudgeDriverCache(50, 100, 1) == DriverCacheVerdict::Kept);
    REQUIRE(JudgeDriverCache(49, 100, 1) == DriverCacheVerdict::Lost);
    // Too few builds to tell, however they went; an empty boot load (a first launch) too.
    static_assert(VideoCommon::DriverCacheCheckMinBuilds == 50);
    REQUIRE(JudgeDriverCache(0, 49, 1000) == DriverCacheVerdict::TooFewBuilds);
    REQUIRE(JudgeDriverCache(0, 0, 1000) == DriverCacheVerdict::TooFewBuilds);
    REQUIRE(JudgeDriverCache(0, 50, 1000) == DriverCacheVerdict::Lost);
    // Nothing prepared: nothing to lose.
    REQUIRE(JudgeDriverCache(0, 967, 0) == DriverCacheVerdict::NothingPrepared);
}

TEST_CASE("Driver cache check: the time since the last re-preparation decides the next",
          "[video_core][precompiled]") {
    using VideoCommon::AfterPreparingAgain;
    using VideoCommon::DriverCacheHistory;
    using VideoCommon::MayPrepareAgain;
    constexpr u32 Day = 24 * 60 * 60;
    u32 now = 1'000'000'000;
    DriverCacheHistory history;
    // The first at once.
    REQUIRE(MayPrepareAgain(history, now));
    history = AfterPreparingAgain({.waiting = true}, now);
    REQUIRE(history.repreparations == 1);
    REQUIRE(history.began_at == now);
    REQUIRE_FALSE(history.waiting);
    // Then a day, a week, and 30 days from then on after the last one began.
    for (const u32 days : {1, 7, 30, 30, 30}) {
        REQUIRE_FALSE(MayPrepareAgain(history, now));
        REQUIRE_FALSE(MayPrepareAgain(history, now + days * Day - 1));
        REQUIRE(MayPrepareAgain(history, now + days * Day));
        // A clock set back does not hold it.
        REQUIRE(MayPrepareAgain(history, now - 1));
        now += days * Day;
        const u32 before = history.repreparations;
        history = AfterPreparingAgain(history, now);
        REQUIRE(history.repreparations == before + 1);
    }
    // 60 days after the last one still counts on; later it counts from the start.
    REQUIRE(AfterPreparingAgain(history, now + 60 * Day).repreparations ==
            history.repreparations + 1);
    history = AfterPreparingAgain(history, now + 60 * Day + 1);
    REQUIRE(history.repreparations == 1);
    now += 60 * Day + 1;
    REQUIRE_FALSE(MayPrepareAgain(history, now + Day - 1));
    REQUIRE(MayPrepareAgain(history, now + Day));
}

TEST_CASE(
    "Driver cache check: a boot load that built from the cache and ran to its end is complete",
    "[video_core][precompiled]") {
    using VideoCommon::IsBootLoadComplete;
    REQUIRE(IsBootLoadComplete(true, false));
    // Built nothing from the cache: an earlier boot load never finished.
    REQUIRE_FALSE(IsBootLoadComplete(false, false));
    // Stopped.
    REQUIRE_FALSE(IsBootLoadComplete(true, true));
    REQUIRE_FALSE(IsBootLoadComplete(false, true));
}
