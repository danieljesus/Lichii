// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <ios>
#include <memory>
#include <new>
#include <ostream>
#include <streambuf>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/pipeline_cache_data.h"

namespace {

using Vulkan::PipelineCacheData;
using Vulkan::PipelineCacheReadAttempts;

constexpr size_t Header = Vulkan::MinPipelineCacheDataSize;

// A driver pipeline cache. `grow` pipelines build into it, one after each size query, before the
// read. A read into a smaller buffer gets nothing as on MoltenVK, or, `conforming`, as much as
// fits as the spec has it (whole entries of 8 bytes after the header).
struct FakeCache {
    std::vector<char> data = std::vector<char>(Header + 16, 1);
    bool conforming = false;
    int grow = 0;
    int calls = 0;

    VkResult Read(size_t* size, void* out) {
        ++calls;
        if (out == nullptr) {
            *size = data.size();
            if (grow > 0) {
                --grow;
                data.resize(data.size() + 8, static_cast<char>(data.size()));
            }
            return VK_SUCCESS;
        }
        if (*size >= data.size()) {
            std::memcpy(out, data.data(), data.size());
            *size = data.size();
            return VK_SUCCESS;
        }
        *size = conforming && *size >= Header ? Header + (*size - Header) / 8 * 8 : 0;
        std::memcpy(out, data.data(), *size);
        return VK_INCOMPLETE;
    }
};

PipelineCacheData Read(FakeCache& cache, int* progress = nullptr) {
    return Vulkan::ReadPipelineCacheData(
        [&cache](size_t* size, void* out) { return cache.Read(size, out); },
        [progress] {
            if (progress) {
                ++*progress;
            }
        });
}

std::vector<char> Bytes(const PipelineCacheData& data) {
    return {data.bytes.get(), data.bytes.get() + data.size};
}

// Takes `limit` bytes, then no more, as a full disk does. No buffer of its own, so each write
// reaches it as it is made.
class LimitedBuffer : public std::streambuf {
public:
    explicit LimitedBuffer(size_t limit_) : limit{limit_} {}

    std::string taken;

protected:
    std::streamsize xsputn(const char* data, std::streamsize count) override {
        const auto room = static_cast<std::streamsize>(limit - taken.size());
        const std::streamsize n = (std::min)(count, room);
        taken.append(data, static_cast<size_t>(n));
        return n;
    }
    int_type overflow(int_type ch) override {
        if (traits_type::eq_int_type(ch, traits_type::eof()) || taken.size() >= limit) {
            return traits_type::eof();
        }
        taken.push_back(traits_type::to_char_type(ch));
        return ch;
    }

private:
    size_t limit;
};

constexpr std::array<char, 8> TestMagic{'m', 'a', 'g', 'i', 'c', '-', '-', '!'};
constexpr size_t TestHeader = TestMagic.size() + sizeof(std::uint32_t);

} // Anonymous namespace

TEST_CASE("A driver pipeline cache that holds still is read once",
          "[video_core][vulkan_pipeline_cache]") {
    FakeCache cache;
    int progress = 0;
    const auto data = Read(cache, &progress);
    CHECK(data.Whole());
    CHECK(Bytes(data) == cache.data);
    CHECK(cache.calls == 2);
    CHECK(progress == 1);
}

TEST_CASE("A driver pipeline cache that reads back fewer bytes than asked is whole",
          "[video_core][vulkan_pipeline_cache]") {
    int calls = 0;
    const auto data = Vulkan::ReadPipelineCacheData(
        [&](size_t* size, void* out) {
            ++calls;
            if (out == nullptr) {
                *size = Header + 64;
            } else {
                *size = Header + 8;
                std::memset(out, 7, *size);
            }
            return VK_SUCCESS;
        },
        [] {});
    CHECK(data.Whole());
    CHECK(data.size == Header + 8);
    CHECK(calls == 2);
}

TEST_CASE("A driver pipeline cache read that returns less than a header is no data",
          "[video_core][vulkan_pipeline_cache]") {
    // The size query said a cache, the read gave less than its header: the file is kept.
    int calls = 0;
    const auto data = Vulkan::ReadPipelineCacheData(
        [&](size_t* size, void* out) {
            ++calls;
            *size = out == nullptr ? Header + 64 : 16;
            return VK_SUCCESS;
        },
        [] {});
    CHECK_FALSE(data.Usable());
    CHECK(data.result == VK_SUCCESS);
    CHECK(calls == 2);
}

TEST_CASE("A driver pipeline cache read that reports more than its buffer is held to it",
          "[video_core][vulkan_pipeline_cache]") {
    const auto data = Vulkan::ReadPipelineCacheData(
        [](size_t* size, void* out) {
            if (out == nullptr) {
                *size = Header + 8;
            } else {
                std::memset(out, 7, *size);
                *size = Header + 4096;
            }
            return VK_SUCCESS;
        },
        [] {});
    CHECK(data.Whole());
    CHECK(data.size == Header + 8);
}

TEST_CASE("A driver pipeline cache smaller than a header is no data",
          "[video_core][vulkan_pipeline_cache]") {
    // A live cache always holds a header: a size of 0, or less than one, would replace a good
    // file with an empty cache.
    for (const size_t size : {size_t{0}, Header - 1}) {
        FakeCache cache{.data = std::vector<char>(size, 1)};
        const auto data = Read(cache);
        CHECK_FALSE(data.Usable());
        CHECK(data.result == VK_SUCCESS);
        CHECK(cache.calls == 1);
    }
}

TEST_CASE("A driver pipeline cache that returns nothing when it grows is asked again",
          "[video_core][vulkan_pipeline_cache]") {
    // MoltenVK: no bytes until the size is asked for again.
    FakeCache cache{.grow = 1};
    const auto data = Read(cache);
    CHECK(data.Whole());
    CHECK(Bytes(data) == cache.data);
    CHECK(cache.calls == 4);
}

TEST_CASE("A driver pipeline cache that returns nothing each time it grows is not saved",
          "[video_core][vulkan_pipeline_cache]") {
    // MoltenVK: what it returned would replace the file with an empty cache.
    FakeCache cache{.grow = 100};
    int progress = 0;
    const auto data = Read(cache, &progress);
    CHECK_FALSE(data.Usable());
    CHECK(data.result == VK_INCOMPLETE);
    CHECK(data.reads == PipelineCacheReadAttempts);
    CHECK(cache.calls == 2 * PipelineCacheReadAttempts);
    CHECK(progress == PipelineCacheReadAttempts);
}

TEST_CASE("A driver pipeline cache that returns part of itself when it grows saves that part",
          "[video_core][vulkan_pipeline_cache]") {
    // A conforming driver: the part is a valid, smaller cache, taken at once as nx2 took it,
    // rather than serializing the whole cache again for a result as partial.
    FakeCache cache{.conforming = true, .grow = 100};
    const auto data = Read(cache);
    REQUIRE(data.Partial());
    CHECK(data.size == Header + 16);
    CHECK(std::equal(data.bytes.get(), data.bytes.get() + data.size, cache.data.begin()));
    CHECK(cache.calls == 2);
}

TEST_CASE("A driver pipeline cache part of a header alone is asked again",
          "[video_core][vulkan_pipeline_cache]") {
    // A header and nothing after it holds no pipeline; it must not replace a full file.
    FakeCache cache{.data = std::vector<char>(Header, 1), .conforming = true, .grow = 100};
    const auto data = Read(cache);
    REQUIRE(data.Partial());
    CHECK(data.size == Header + 8);
    CHECK(cache.calls == 4);
}

TEST_CASE("A driver pipeline cache whose read fails is not saved",
          "[video_core][vulkan_pipeline_cache]") {
    int calls = 0;
    const auto failing = Vulkan::ReadPipelineCacheData(
        [&](size_t* size, void* out) {
            ++calls;
            *size = 64;
            return out == nullptr ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
        },
        [] {});
    CHECK_FALSE(failing.Usable());
    CHECK(failing.result == VK_ERROR_OUT_OF_HOST_MEMORY);
    CHECK(calls == 2);
    const auto failing_size = Vulkan::ReadPipelineCacheData(
        [](size_t*, void*) { return VK_ERROR_OUT_OF_HOST_MEMORY; }, [] {});
    CHECK_FALSE(failing_size.Usable());
    CHECK(failing_size.result == VK_ERROR_OUT_OF_HOST_MEMORY);
}

TEST_CASE("A driver pipeline cache whose buffer cannot be allocated is not saved",
          "[video_core][vulkan_pipeline_cache]") {
    // The buffer of the read numbered `fails` is not given (bad_alloc, or with `null` no
    // buffer); the ones before it are. The first read's bad_alloc is #2725's case
    // (vulkan_pipeline_cache_save_oom.cpp).
    const auto read_failing_at = [](FakeCache& cache, int fails, int& progress, bool null) {
        int allocations = 0;
        return Vulkan::ReadPipelineCacheData(
            [&cache](size_t* size, void* out) { return cache.Read(size, out); },
            [&progress] { ++progress; },
            [&allocations, fails, null](size_t size) -> std::unique_ptr<char[]> {
                if (++allocations == fails) {
                    if (null) {
                        return nullptr;
                    }
                    throw std::bad_alloc{};
                }
                return std::make_unique<char[]>(size);
            });
    };
    SECTION("An allocator that gives no buffer") {
        FakeCache cache;
        int progress = 0;
        const auto data = read_failing_at(cache, 1, progress, true);
        CHECK_FALSE(data.Usable());
        CHECK(data.result == VK_ERROR_OUT_OF_HOST_MEMORY);
        CHECK(data.reads == 1);
        CHECK_FALSE(static_cast<bool>(data.bytes));
        // The size asked for is kept for the log; only the size was read.
        CHECK(data.size != 0);
        CHECK(cache.calls == 1);
        CHECK(progress == 0);
    }
    SECTION("The buffer of the read after one that got nothing") {
        // A pipeline builds after the first size query: as on MoltenVK, the read gets nothing.
        FakeCache cache{.grow = 1};
        int progress = 0;
        const auto data = read_failing_at(cache, 2, progress, false);
        CHECK_FALSE(data.Usable());
        CHECK(data.result == VK_ERROR_OUT_OF_HOST_MEMORY);
        CHECK(data.reads == 2);
        CHECK_FALSE(static_cast<bool>(data.bytes));
        CHECK(cache.calls == 3);
        CHECK(progress == 1);
    }
}

TEST_CASE("A driver pipeline cache flush waits for its pipelines and its interval",
          "[video_core][vulkan_pipeline_cache]") {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Vulkan::PipelineCacheFlushDue;
    const Clock::time_point start = Clock::now();
    const std::chrono::seconds interval{300}; // a 300 MB cache
    constexpr size_t Needed = 128;
    // Never saved nor tried: due once enough pipelines were built.
    CHECK(PipelineCacheFlushDue({.pipelines = Needed}, start, interval, Needed));
    CHECK_FALSE(PipelineCacheFlushDue({.pipelines = Needed - 1}, start, interval, Needed));
    // Saved a minute ago: not due until the interval has passed.
    const Vulkan::PipelineCacheFlushState saved{
        .last_saved = start, .last_attempt = start, .pipelines = Needed};
    CHECK_FALSE(PipelineCacheFlushDue(saved, start + 60s, interval, Needed));
    CHECK(PipelineCacheFlushDue(saved, start + 300s, interval, Needed));
}

TEST_CASE("A failed driver pipeline cache flush is tried again after the retry floor",
          "[video_core][vulkan_pipeline_cache]") {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Vulkan::PipelineCacheFlushDue;
    using Vulkan::PipelineCacheFlushRetryFloor;
    const Clock::time_point start = Clock::now();
    const std::chrono::seconds interval{300};
    constexpr size_t Needed = 128;
    // A timed flush that failed 400 s after the last good save, ending at `ended`.
    const auto ended = start + 400s;
    const Vulkan::PipelineCacheFlushState failed{
        .last_saved = start, .last_attempt = ended, .last_failed = true, .pipelines = 1};
    // Inside the floor: not due, however many pipelines.
    CHECK_FALSE(PipelineCacheFlushDue(failed, ended + 10s, interval, Needed));
    CHECK_FALSE(PipelineCacheFlushDue({.last_saved = start,
                                       .last_attempt = ended,
                                       .last_failed = true,
                                       .pipelines = Needed},
                                      ended + 10s, interval, Needed));
    // Past it: due with the next pipeline, though fewer than the count were built since.
    CHECK(PipelineCacheFlushDue(failed, ended + PipelineCacheFlushRetryFloor, interval, Needed));
    // Not failed, under the count: not due, the floor long past.
    CHECK_FALSE(PipelineCacheFlushDue({.last_saved = start, .last_attempt = ended, .pipelines = 1},
                                      ended + 600s, interval, Needed));
    // The save after the boot builds failed, with none before it: the same floor.
    const Vulkan::PipelineCacheFlushState boot_failed{
        .last_attempt = start, .last_failed = true, .pipelines = 1};
    CHECK_FALSE(PipelineCacheFlushDue(boot_failed, start + 10s, interval, Needed));
    CHECK(PipelineCacheFlushDue(boot_failed, start + PipelineCacheFlushRetryFloor, interval,
                                Needed));
}

TEST_CASE("A timed flush that waited behind a failed save is checked again before it reads",
          "[video_core][vulkan_pipeline_cache]") {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Vulkan::PipelineCacheFlushDue;
    using Vulkan::PipelineCacheFlushRetryFloor;
    using Vulkan::PipelineCacheFlushStillDue;
    using Vulkan::PipelineCacheSaveOutcome;
    const Clock::time_point start = Clock::now();
    const std::chrono::seconds interval{300};
    constexpr size_t Needed = 128;
    // The last attempt got nothing at t=100; at t=131 a pipeline build finds a flush due.
    const auto failed_at = start + 100s;
    const Vulkan::PipelineCacheFlushState queued{
        .last_attempt = failed_at, .last_failed = true, .pipelines = 1};
    REQUIRE(PipelineCacheFlushDue(queued, start + 131s, interval, Needed));
    // Nothing ended while it waited: the check made when it was queued holds.
    CHECK(PipelineCacheFlushStillDue(queued, {.last_attempt = failed_at}, start + 135s, interval,
                                     Needed));
    // The save after the shader precache, queued before it on the same thread, got nothing too,
    // ending at t=140: the flush that starts right after it is not due until the floor from there.
    const auto after_save = Vulkan::AfterPipelineCacheSave({.last_attempt = failed_at},
                                                           PipelineCacheSaveOutcome::NothingUsable,
                                                           start + 140s, start + 140s);
    CHECK_FALSE(PipelineCacheFlushStillDue(queued, after_save, start + 140s, interval, Needed));
    CHECK_FALSE(PipelineCacheFlushStillDue(
        queued, after_save, start + 140s + PipelineCacheFlushRetryFloor - 1s, interval, Needed));
    CHECK(PipelineCacheFlushStillDue(
        queued, after_save, start + 140s + PipelineCacheFlushRetryFloor, interval, Needed));
    // A precache save that was written stamps nothing, so the flush sees the state as queued: the
    // same branch as "nothing ended" above, kept to say that this case runs as before.
    CHECK(PipelineCacheFlushStillDue(queued, {.last_attempt = failed_at}, start + 140s, interval,
                                     Needed));
}

TEST_CASE("A timed flush queued on its count is checked again when an attempt ended meanwhile",
          "[video_core][vulkan_pipeline_cache]") {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Vulkan::PipelineCacheFlushStillDue;
    using Vulkan::PipelineCacheSaveOutcome;
    const Clock::time_point start = Clock::now();
    const std::chrono::seconds interval{300};
    constexpr size_t Needed = 128;
    // Saved at t=0, due at t=300 with its count; queued then, not failed.
    const Vulkan::PipelineCacheFlushState queued{
        .last_saved = start, .last_attempt = start, .pipelines = Needed};
    REQUIRE(Vulkan::PipelineCacheFlushDue(queued, start + 300s, interval, Needed));
    // A precache save got nothing at t=305: the stamps changed, and the count the check counted
    // still counts (the queueing path zeroed it), so only the floor holds it.
    const auto after_save = Vulkan::AfterPipelineCacheSave(
        {.last_saved = start, .last_attempt = start}, PipelineCacheSaveOutcome::NothingUsable,
        start + 305s, start + 305s);
    CHECK_FALSE(PipelineCacheFlushStillDue(queued, after_save, start + 306s, interval, Needed));
    CHECK(PipelineCacheFlushStillDue(queued, after_save, start + 335s, interval, Needed));
    // Only last_saved differs: a synthetic state (AfterPipelineCacheSave moves last_attempt too),
    // for the comparison's other stamp. Checked again, and its interval runs from the new save.
    const Vulkan::PipelineCacheFlushState saved_again{
        .last_saved = start + 302s, .last_attempt = start, .pipelines = 0};
    CHECK_FALSE(PipelineCacheFlushStillDue(queued, saved_again, start + 306s, interval, Needed));
    // Past that interval it is due on the pipelines the check counted, not on none.
    CHECK(PipelineCacheFlushStillDue(queued, saved_again, start + 602s, interval, Needed));
}

TEST_CASE("A retry skipped behind a failed save is due again past the floor only with the flag set",
          "[video_core][vulkan_pipeline_cache]") {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Vulkan::PipelineCacheFlushDue;
    using Vulkan::PipelineCacheFlushStillDue;
    using Vulkan::PipelineCacheSaveOutcome;
    const Clock::time_point start = Clock::now();
    const std::chrono::seconds interval{300};
    constexpr size_t Needed = 128;
    // A retry queued with one pipeline after a failure at t=100; the precache save stores another
    // failure at t=140 before it runs, and the flush is skipped. What follows depends on the failed
    // flag the skip leaves: set (the queueing no longer clears it), the next pipeline past the
    // floor finds a flush due; cleared (as the queueing did before), it would not, with one
    // pipeline.
    const Vulkan::PipelineCacheFlushState queued{
        .last_attempt = start + 100s, .last_failed = true, .pipelines = 1};
    const auto current = Vulkan::AfterPipelineCacheSave(
        {.last_attempt = start + 100s, .last_failed = true},
        PipelineCacheSaveOutcome::NothingUsable, start + 140s, start + 140s);
    REQUIRE(current.last_failed);
    CHECK_FALSE(PipelineCacheFlushStillDue(queued, current, start + 141s, interval, Needed));
    CHECK(PipelineCacheFlushDue(
        {.last_attempt = current.last_attempt, .last_failed = current.last_failed, .pipelines = 1},
        start + 170s, interval, Needed));
    CHECK_FALSE(PipelineCacheFlushDue({.last_attempt = current.last_attempt, .pipelines = 1},
                                      start + 170s, interval, Needed));
}

TEST_CASE("A driver pipeline cache flush that failed to write waits out the interval, as on nx2",
          "[video_core][vulkan_pipeline_cache]") {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Vulkan::PipelineCacheSaveOutcome;
    const Clock::time_point queued = Clock::now();
    const auto ended = queued + 5s;
    const std::chrono::seconds interval{300};
    constexpr size_t Needed = 128;
    // A full disk, a directory it cannot write: it would fail again, and a large cache read
    // whole every floor stalls frames.
    for (const auto outcome : {PipelineCacheSaveOutcome::Failed, PipelineCacheSaveOutcome::Whole,
                               PipelineCacheSaveOutcome::Partial}) {
        auto state = Vulkan::AfterPipelineCacheSave({}, outcome, queued, ended);
        CHECK_FALSE(state.last_failed);
        state.pipelines = Needed;
        CHECK_FALSE(Vulkan::PipelineCacheFlushDue(state, ended + 60s, interval, Needed));
        CHECK(Vulkan::PipelineCacheFlushDue(state, queued + interval, interval, Needed));
    }
}

TEST_CASE("A driver pipeline cache flush that read nothing usable is due at the floor",
          "[video_core][vulkan_pipeline_cache]") {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    const Clock::time_point saved = Clock::now();
    const auto queued = saved + 400s;
    const auto ended = queued + 5s;
    auto state = Vulkan::AfterPipelineCacheSave({.last_saved = saved, .last_attempt = saved},
                                                Vulkan::PipelineCacheSaveOutcome::NothingUsable,
                                                queued, ended);
    CHECK(state.last_failed);
    CHECK(state.last_saved == saved);
    state.pipelines = 1;
    CHECK_FALSE(Vulkan::PipelineCacheFlushDue(state, ended + 10s, std::chrono::seconds{300}, 128));
    CHECK(Vulkan::PipelineCacheFlushDue(state, ended + Vulkan::PipelineCacheFlushRetryFloor,
                                        std::chrono::seconds{300}, 128));
}

TEST_CASE("A driver pipeline cache save overtaken soon after a good one is due at the floor",
          "[video_core][vulkan_pipeline_cache]") {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    // The save after the boot builds worked; the one after the precache, a minute later, was
    // overtaken by the prebuild. The cache is 600 MiB, so the interval is ten minutes.
    const Clock::time_point boot_saved = Clock::now();
    const auto ended = boot_saved + 60s;
    const auto interval = Vulkan::PipelineCacheFlushInterval(size_t{600} * 1024 * 1024);
    auto state =
        Vulkan::AfterPipelineCacheSave({.last_saved = boot_saved, .last_attempt = boot_saved},
                                       Vulkan::PipelineCacheSaveOutcome::NothingUsable, ended,
                                       ended);
    state.pipelines = 1;
    CHECK_FALSE(Vulkan::PipelineCacheFlushDue(state, ended + 10s, interval, 128));
    // The floor after the attempt, not the interval after the boot save.
    CHECK(Vulkan::PipelineCacheFlushDue(state, ended + Vulkan::PipelineCacheFlushRetryFloor,
                                        interval, 128));
    // The retry is written: the interval counts again, from when it was queued.
    const auto retried = ended + Vulkan::PipelineCacheFlushRetryFloor;
    state = Vulkan::AfterPipelineCacheSave(state, Vulkan::PipelineCacheSaveOutcome::Whole, retried,
                                           retried + 2s);
    state.pipelines = 128;
    CHECK_FALSE(Vulkan::PipelineCacheFlushDue(state, retried + 599s, interval, 128));
    CHECK(Vulkan::PipelineCacheFlushDue(state, retried + 600s, interval, 128));
}

TEST_CASE("A driver pipeline cache flush that failed to write waits the interval its size gives",
          "[video_core][vulkan_pipeline_cache]") {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    // A second per MiB of the cache last read, no less than the floor, as on nx2.
    CHECK(Vulkan::PipelineCacheFlushInterval(0) == Vulkan::PipelineCacheFlushRetryFloor);
    CHECK(Vulkan::PipelineCacheFlushInterval(size_t{10} << 20) == 30s);
    // A 600 MB cache read whole and not written (a full disk): its size is still what the
    // interval is computed from, so the next flush waits 600 s, not 30.
    const size_t read_bytes = size_t{600} << 20;
    const auto interval = Vulkan::PipelineCacheFlushInterval(read_bytes);
    CHECK(interval == 600s);
    const Clock::time_point queued = Clock::now();
    auto state = Vulkan::AfterPipelineCacheSave({}, Vulkan::PipelineCacheSaveOutcome::Failed,
                                                queued, queued + 20s);
    state.pipelines = 128;
    CHECK_FALSE(Vulkan::PipelineCacheFlushDue(state, queued + 60s, interval, 128));
    CHECK_FALSE(Vulkan::PipelineCacheFlushDue(state, queued + 599s, interval, 128));
    CHECK(Vulkan::PipelineCacheFlushDue(state, queued + 600s, interval, 128));
}

TEST_CASE("A part saved while a precache's record waits is retried at the floor",
          "[video_core][vulkan_pipeline_cache]") {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    using Vulkan::PipelineCacheSaveOutcome;
    const Clock::time_point saved = Clock::now();
    const auto queued = saved + 400s;
    const auto ended = queued + 5s;
    const Vulkan::PipelineCacheFlushState before{.last_saved = saved, .last_attempt = saved};
    // The prebuild overtook the save after the precache: its record still waits.
    auto waiting = Vulkan::AfterPipelineCacheSave(before, PipelineCacheSaveOutcome::Partial,
                                                  queued, ended, true);
    CHECK(waiting.last_failed);
    CHECK(waiting.last_saved == saved);
    waiting.pipelines = 1;
    CHECK_FALSE(Vulkan::PipelineCacheFlushDue(waiting, ended + 10s, std::chrono::seconds{300}, 128));
    CHECK(Vulkan::PipelineCacheFlushDue(waiting, ended + Vulkan::PipelineCacheFlushRetryFloor,
                                        std::chrono::seconds{300}, 128));
    // A whole save writes the record and counts as a flush, record or not; nothing usable is
    // retried at the floor either way.
    const auto whole = Vulkan::AfterPipelineCacheSave(before, PipelineCacheSaveOutcome::Whole,
                                                      queued, ended, true);
    CHECK_FALSE(whole.last_failed);
    CHECK(whole.last_saved == queued);
    for (const bool record_waiting : {false, true}) {
        const auto nothing = Vulkan::AfterPipelineCacheSave(
            before, PipelineCacheSaveOutcome::NothingUsable, queued, ended, record_waiting);
        CHECK(nothing.last_failed);
        CHECK(nothing.last_saved == saved);
    }
    // Nothing waits: a part counts as a flush, as on nx2.
    const auto plain = Vulkan::AfterPipelineCacheSave(before, PipelineCacheSaveOutcome::Partial,
                                                      queued, ended, false);
    CHECK_FALSE(plain.last_failed);
    CHECK(plain.last_saved == queued);
    // A write that failed is not retried soon, record or not.
    CHECK_FALSE(Vulkan::AfterPipelineCacheSave(before, PipelineCacheSaveOutcome::Failed, queued,
                                               ended, true)
                    .last_failed);
}

TEST_CASE("The prebuild's end saves a held record only where the cache reads during builds",
          "[video_core][vulkan_pipeline_cache]") {
    // Where reading during builds crashes, the save would read on the frame thread while runtime
    // builds run: the record waits for the game change or shutdown save there.
    CHECK(Vulkan::SavesRecordAfterPrebuild(true, true));
    CHECK_FALSE(Vulkan::SavesRecordAfterPrebuild(true, false));
    // Nothing held, nothing to save for.
    CHECK_FALSE(Vulkan::SavesRecordAfterPrebuild(false, true));
    CHECK_FALSE(Vulkan::SavesRecordAfterPrebuild(false, false));
}

TEST_CASE("A precompiled store is mostly not for the device when most records are",
          "[video_core][vulkan_pipeline_cache]") {
    // A PC store with extended dynamic state, read on MoltenVK: only its compute records fit.
    CHECK(Vulkan::MostRecordsNotForDevice(120048, 124129));
    // A store made on this device.
    CHECK_FALSE(Vulkan::MostRecordsNotForDevice(0, 6841));
    CHECK_FALSE(Vulkan::MostRecordsNotForDevice(0, 0));
    // Half is not most.
    CHECK_FALSE(Vulkan::MostRecordsNotForDevice(50, 100));
    CHECK(Vulkan::MostRecordsNotForDevice(51, 100));
}

TEST_CASE("A driver pipeline cache file written whole holds its header then its data",
          "[video_core][vulkan_pipeline_cache]") {
    const std::string data(100, 'd');
    LimitedBuffer buffer{TestHeader + data.size()};
    std::ostream out{&buffer};
    int progress = 0;
    Vulkan::WritePipelineCacheFile(out, TestMagic, 7, data, [&] { ++progress; });
    REQUIRE(buffer.taken.size() == TestHeader + data.size());
    CHECK(buffer.taken.compare(0, TestMagic.size(), TestMagic.data(), TestMagic.size()) == 0);
    std::uint32_t version = 0;
    std::memcpy(&version, buffer.taken.data() + TestMagic.size(), sizeof(version));
    CHECK(version == 7);
    CHECK(buffer.taken.compare(TestHeader, data.size(), data) == 0);
    CHECK(progress == 2);
}

TEST_CASE("A driver pipeline cache file cut short on its last piece fails the write",
          "[video_core][vulkan_pipeline_cache]") {
    // The disk fills one byte before the end: the stream takes part of the last piece, which sets
    // badbit alone, with nothing left buffered for close() to fail on.
    const std::string data(100, 'd');
    LimitedBuffer buffer{TestHeader + data.size() - 1};
    std::ostream out{&buffer};
    CHECK_THROWS_AS(Vulkan::WritePipelineCacheFile(out, TestMagic, 7, data, [] {}),
                    std::ios_base::failure);
    CHECK(buffer.taken.size() == TestHeader + data.size() - 1);
}
