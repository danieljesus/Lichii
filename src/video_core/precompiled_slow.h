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
