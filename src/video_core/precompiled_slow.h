// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "common/common_types.h"

namespace VideoCommon {

/// A precompiled record whose driver stage ran this long is slow: later preparations take it last
/// and one at a time. On the Steam Deck with an empty driver cache a few records take from 27 s to
/// about 3 minutes each, while most take milliseconds.
inline constexpr std::chrono::seconds PrecompiledSlowDriverStage{10};

[[nodiscard]] constexpr bool IsSlowDriverStage(std::chrono::steady_clock::duration duration) {
    return duration > PrecompiledSlowDriverStage;
}

/// The preparation keeps its pipelines in the driver's own cache, which can lose them while the
/// store still says they are prepared: Windows' Disk Cleanup ("DirectX Shader Cache"), a manual
/// wipe, a new cache folder. The shader cache's boot load builds the pipelines the last sessions
/// drew, which the driver compiled then: from an intact driver cache nearly all come back in a few
/// milliseconds (an RTX 5080: 1,006 of 1,029 under 10 ms), from a lost one most are compiled again
/// (89 of 967 under 10 ms after a wipe; a Steam Deck's RADV: 937 of 954 kept, 291 of 954 cold).
/// Measured on those two drivers only, so only they are checked. Fewer than half from the cache is
/// a lost cache; a boot load of fewer builds than this says too little either way. Only the boot
/// load is checked: a size limit that evicts the least recently used pipelines drops prepared ones
/// unseen, and shows only once the boot load's go too. A boot load that builds pipelines this
/// driver never built (a shader cache imported or merged, building all cached shaders newly on)
/// reads lost once.
inline constexpr size_t DriverCacheCheckMinBuilds = 50;

enum class DriverCacheVerdict : u8 {
    Kept,            ///< Most boot builds came from the driver's cache
    Lost,            ///< Most were compiled again: what the store says is prepared is not
    TooFewBuilds,    ///< The boot load built too few pipelines to tell
    NothingPrepared, ///< Nothing to lose: the store holds no record the driver built
};

/// `fast_builds` of the boot load's `builds` took under 10 ms (DriverBuildTimes); `prepared`
/// records of the store are prepared and did not fail.
[[nodiscard]] constexpr DriverCacheVerdict JudgeDriverCache(size_t fast_builds, size_t builds,
                                                            size_t prepared) {
    if (prepared == 0) {
        return DriverCacheVerdict::NothingPrepared;
    }
    if (builds < DriverCacheCheckMinBuilds) {
        return DriverCacheVerdict::TooFewBuilds;
    }
    return fast_builds * 2 < builds ? DriverCacheVerdict::Lost : DriverCacheVerdict::Kept;
}

/// When a store's records were last prepared again after the driver's cache lost them.
struct DriverCacheHistory {
    u32 repreparations{}; ///< How many began, each at most DriverCacheForgetAfter after the last
    u32 began_at{};       ///< When the last one began, in seconds since 1970 (UTC)
    bool waiting{};       ///< A loss was noted since, and no re-preparation began for it yet
};

/// A re-preparation is the whole file's work again, and what empties the driver's cache may empty
/// it again soon. So the time since the last one began decides when the next may, whatever the
/// cause: the first at once, then a day, a week, and 30 days from then on.
[[nodiscard]] constexpr std::chrono::seconds DriverCacheWait(u32 repreparations) {
    switch (repreparations) {
    case 0:
        return std::chrono::seconds{0};
    case 1:
        return std::chrono::days{1};
    case 2:
        return std::chrono::days{7};
    default:
        return std::chrono::days{30};
    }
}

/// A last re-preparation that began longer ago than this is forgotten: the next is a first one.
inline constexpr std::chrono::seconds DriverCacheForgetAfter = std::chrono::days{60};

/// Whether a re-preparation may begin at `now`. A clock set back to before the last one began
/// does not hold it.
[[nodiscard]] constexpr bool MayPrepareAgain(const DriverCacheHistory& history, u32 now) {
    return now < history.began_at || std::chrono::seconds{now - history.began_at} >=
                                         DriverCacheWait(history.repreparations);
}

/// `history` once a re-preparation begins at `now`.
[[nodiscard]] constexpr DriverCacheHistory AfterPreparingAgain(const DriverCacheHistory& history,
                                                               u32 now) {
    const bool forgotten = now >= history.began_at &&
                           std::chrono::seconds{now - history.began_at} > DriverCacheForgetAfter;
    return {
        .repreparations = (forgotten ? 0 : history.repreparations) + 1,
        .began_at = now,
        .waiting = false,
    };
}

/// Whether a launch's boot load counts as complete, so a later launch's boot build times can be
/// judged: only boot builds are timed, and this launch builds the next one's boot set. Not when it
/// built nothing from the cache (`built_at_boot` false: an earlier boot load never finished), nor
/// when it was stopped.
[[nodiscard]] constexpr bool IsBootLoadComplete(bool built_at_boot, bool stopped) {
    return built_at_boot && !stopped;
}

/// Which queue a pending record goes to. Slow compute records go first: a compute pipeline a
/// dispatch needs and doesn't have stalls the game until it is built, for as long as its driver
/// compile takes. Slow graphics records go last: most of their draws can wait or be skipped.
enum class PrecompiledQueue : u8 {
    SlowCompute,  ///< In one lane, before every other record, shortest recorded time first
    Normal,       ///< The preparation's own order
    SlowGraphics, ///< In one lane, after every other record
};

[[nodiscard]] constexpr PrecompiledQueue QueueOf(bool slow, bool compute) {
    return !slow     ? PrecompiledQueue::Normal
           : compute ? PrecompiledQueue::SlowCompute
                     : PrecompiledQueue::SlowGraphics;
}

/// What the preparation submits next.
enum class PrecompiledPick : u8 {
    SlowCompute,
    Normal,
    SlowGraphics,
    Wait, ///< Only slow records are left and one is in flight
    Done,
};

static_assert(static_cast<u8>(PrecompiledPick::SlowCompute) ==
                  static_cast<u8>(PrecompiledQueue::SlowCompute) &&
              static_cast<u8>(PrecompiledPick::Normal) ==
                  static_cast<u8>(PrecompiledQueue::Normal) &&
              static_cast<u8>(PrecompiledPick::SlowGraphics) ==
                  static_cast<u8>(PrecompiledQueue::SlowGraphics));

/// One slow record in flight at most, so the other workers keep going through the rest and a Skip
/// waits for one slow driver stage at most. Slow compute records take the slow lane whenever it is
/// free, normal records fill the other lanes, and slow graphics records take the lane once the
/// rest are all submitted.
[[nodiscard]] constexpr PrecompiledPick PickPrecompiled(bool slow_compute_left, bool normal_left,
                                                        bool slow_graphics_left,
                                                        size_t slow_in_flight) {
    if (slow_compute_left && slow_in_flight == 0) {
        return PrecompiledPick::SlowCompute;
    }
    if (normal_left) {
        return PrecompiledPick::Normal;
    }
    if (slow_graphics_left && slow_in_flight == 0) {
        return PrecompiledPick::SlowGraphics;
    }
    return slow_compute_left || slow_graphics_left ? PrecompiledPick::Wait : PrecompiledPick::Done;
}

/// A slow compute record waiting for the slow lane: its position in the preparation's own order
/// and the driver time last noted for it.
struct SlowComputeRecord {
    u32 index{};
    u32 milliseconds{};
};

/// The slow compute queue's order: the shortest recorded driver time first, so a Skip early on
/// the loading screen finds a short one in flight, and the longest at the queue's end; equal times
/// keep the preparation's own order.
inline void OrderSlowCompute(std::vector<SlowComputeRecord>& records) {
    std::ranges::stable_sort(records, {}, &SlowComputeRecord::milliseconds);
}

/// The records a title's preparations found slow, by pipeline key hash, with the driver time last
/// measured for each (only stages over PrecompiledSlowDriverStage are noted). A file of its own
/// next to the kept store (precompiled_slow.fork-v<N>.bin), so the store's format is unchanged and
/// a build that doesn't know this file never reads it. The kept store starts over when its stamp
/// changes (driver, build, settings); these marks don't, since that is when they matter: a driver
/// cache made cold again makes the same records slow again. A record that later compiles fast
/// keeps its mark and its last slow time for the same reason.
///
/// The file: the magic, a u32 version, then 16-byte entries (u64 key hash, u32 milliseconds, u32
/// zero), appended; a later entry for a key replaces its time (an entry written while the stage
/// still ran holds the bound, NoteRunning, until its end writes the full time). A torn last entry
/// is dropped; another magic or version (version 1 had 8-byte entries without a time) starts the
/// file again on the next mark.
class PrecompiledSlowRecords {
public:
    static constexpr std::string_view Magic{"NX2PSLW1"};
    static constexpr u32 Version = 2;
    /// Records marked at most; past it no more are added
    static constexpr size_t MaxEntries = 4096;
    /// Entries read at most (a record's time can be noted again)
    static constexpr size_t MaxFileEntries = 4 * MaxEntries;

    PrecompiledSlowRecords() = default;
    PrecompiledSlowRecords(const PrecompiledSlowRecords&) = delete;
    PrecompiledSlowRecords& operator=(const PrecompiledSlowRecords&) = delete;

    /// Reads the marks in `path` (none when it is missing or not this format). Not thread safe.
    void Load(const std::filesystem::path& path);

    /// Thread safe from here on.

    [[nodiscard]] bool Contains(u64 key_hash) const;
    /// The driver time last noted for a marked record, in milliseconds (0 when not marked)
    [[nodiscard]] u32 Milliseconds(u64 key_hash) const;
    [[nodiscard]] size_t Count() const;

    /// Marks a record slow with the driver time it took, and appends that to the file. False when
    /// the mark and time were there already, the cap is reached, or the file can't be written (the
    /// mark then still holds for this session).
    bool Note(u64 key_hash, u32 milliseconds);

    /// Marks a record whose driver stage is still running and has passed the slow bound, with
    /// that time so far: a stage the process doesn't survive (killed, crashed, powered off) keeps
    /// its mark. Nothing for a record marked already, whose last full time says more. Note() with
    /// the time it took replaces it once the stage ends.
    bool NoteRunning(u64 key_hash, u32 milliseconds);

private:
    mutable std::mutex mutex;
    std::filesystem::path path;
    std::unordered_map<u64, u32> keys;
    size_t file_entries{};
    bool valid_file{}; ///< The file holds this format: marks are appended to it
};

/// Calls `on_slow` once for each driver stage still running `bound` after it began, from a thread
/// of its own (the stage's own thread is inside the driver until it ends). The thread starts with
/// the first stage and sleeps while no stage is running.
class SlowStageWatch {
public:
    /// key hash, record index, milliseconds so far (the bound)
    using OnSlow = std::function<void(u64, u32, u32)>;

    SlowStageWatch(std::chrono::steady_clock::duration bound, OnSlow on_slow);
    ~SlowStageWatch();
    SlowStageWatch(const SlowStageWatch&) = delete;
    SlowStageWatch& operator=(const SlowStageWatch&) = delete;

    /// A driver stage begins; returns its ticket for End()
    [[nodiscard]] u64 Begin(u64 key_hash, u32 index);
    /// The stage ended. True when `on_slow` was called for it (or is being called).
    bool End(u64 ticket);

private:
    struct Stage {
        u64 key_hash{};
        u32 index{};
        std::chrono::steady_clock::time_point deadline;
        bool noted{};
    };

    void Run(std::stop_token stop);

    const std::chrono::steady_clock::duration bound;
    const OnSlow on_slow;
    std::mutex mutex;
    std::condition_variable_any cv;
    std::unordered_map<u64, Stage> stages;
    u64 next_ticket{};
    std::jthread thread; ///< Last: stopped and joined before the rest goes
};

} // namespace VideoCommon
