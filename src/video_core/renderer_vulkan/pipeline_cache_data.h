// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ios>
#include <memory>
#include <new>
#include <ostream>
#include <span>
#include <utility>

#include "common/logging.h"
#include "video_core/vulkan_common/vulkan.h"

namespace Vulkan {

/// Reads of a driver pipeline cache a save makes, each after its own size query, before it settles
/// for what it got.
inline constexpr int PipelineCacheReadAttempts = 4;

/// Less than this is no cache: by the spec, a buffer smaller than the version one header gets no
/// bytes at all.
inline constexpr size_t MinPipelineCacheDataSize = sizeof(VkPipelineCacheHeaderVersionOne);

/// Driver pipeline cache data read for a save.
struct PipelineCacheData {
    std::unique_ptr<char[]> bytes;
    size_t size = 0;
    /// VK_SUCCESS: all of it, or, with less than a header, a size that holds no cache.
    /// VK_INCOMPLETE: with more than a header, part of it, a valid cache by the spec that lacks
    /// what was built during the read; with no more, nothing usable after every read. Otherwise
    /// the error a call returned.
    VkResult result = VK_SUCCESS;
    int reads = 0;

    /// All of the cache.
    [[nodiscard]] bool Whole() const {
        return result == VK_SUCCESS && size >= MinPipelineCacheDataSize;
    }
    /// Part of it: a header and at least some of what follows.
    [[nodiscard]] bool Partial() const {
        return result == VK_INCOMPLETE && size > MinPipelineCacheDataSize;
    }
    /// Worth saving over the file: a cache holds a header at least, and a live one never less.
    [[nodiscard]] bool Usable() const {
        return Whole() || Partial();
    }
};

/// Allocates the buffer a read of the driver pipeline cache goes into.
struct PipelineCacheBuffer {
    [[nodiscard]] std::unique_ptr<char[]> operator()(size_t size) const {
        return std::make_unique<char[]>(size);
    }
};

/// Reads a driver pipeline cache through `read` (vkGetPipelineCacheData). Pipelines may build into
/// it between the size query and the read; the size is then stale and the read returns
/// VK_INCOMPLETE. A conforming driver gives back a smaller valid cache then, which is taken at
/// once, as Lichii always did: reading again would serialize the whole cache again for a result
/// as partial. MoltenVK gives none at all, and a larger buffer than the size query gave does not
/// help there: a build marks its cache dirty, which zeroes the size it serializes into, so any
/// buffer gets VK_INCOMPLETE and no bytes until the size is asked for again (asked 511 bytes, a
/// pipeline built, a read into 4607 returned 0). So the size is asked for again, and the cache
/// read again, only after a read that got nothing usable, up to PipelineCacheReadAttempts reads.
/// `progress` is called after each read: a read serializes the whole cache, gigabytes for a large
/// one, and a shutdown waits on it. One buffer is held at a time, from `allocate`; one the host
/// cannot allocate (bad_alloc, or no buffer) ends the read with VK_ERROR_OUT_OF_HOST_MEMORY and,
/// in `size`, the bytes asked for.
template <typename Read, typename Progress, typename Allocate = PipelineCacheBuffer>
PipelineCacheData ReadPipelineCacheData(Read&& read, Progress&& progress, Allocate allocate = {}) {
    for (int attempt = 1; attempt <= PipelineCacheReadAttempts; ++attempt) {
        size_t size = 0;
        if (const VkResult result = read(&size, nullptr); result != VK_SUCCESS) {
            return {.result = result, .reads = attempt};
        }
        // Less than a header is no cache: a live one always holds one.
        if (size < MinPipelineCacheDataSize) {
            return {.size = size, .reads = attempt};
        }
        const size_t asked = size;
        // Gigabytes for a large cache, which the host may not have. Failed as a read that
        // failed, so the file is kept: the exception would end the process instead, since the
        // timed flush's worker thread and the other saves' callers have no handler for it.
        std::unique_ptr<char[]> bytes;
        try {
            bytes = allocate(size);
        } catch (const std::bad_alloc&) {
            // Left without a buffer, as an allocator that returns none.
        }
        if (!bytes) {
            return {.size = size, .result = VK_ERROR_OUT_OF_HOST_MEMORY, .reads = attempt};
        }
        const VkResult result = read(&size, bytes.get());
        progress();
        // Never more than the buffer: a driver that reports more would have the write read past
        // it.
        size = std::min(size, asked);
        if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
            return {.result = result, .reads = attempt};
        }
        PipelineCacheData data{std::move(bytes), size, result, attempt};
        if (data.Usable() || result == VK_SUCCESS) {
            return data;
        }
        LOG_DEBUG(Render_Vulkan,
                  "Driver pipeline cache changed after its size ({} bytes) was read, read {} of {} "
                  "got {} bytes",
                  asked, attempt, PipelineCacheReadAttempts, size);
    }
    return {.result = VK_INCOMPLETE, .reads = PipelineCacheReadAttempts};
}

/// The pieces a driver pipeline cache file is written in: a cache of tens of thousands of
/// pipelines is gigabytes, and a shutdown waiting on the write is told it still moves.
inline constexpr size_t PipelineCacheWriteChunk = size_t{64} << 20;

/// Writes a driver pipeline cache file's contents to `out`: `magic`, `version`, then `data` in
/// PipelineCacheWriteChunk pieces. `progress` is called after the header and after each piece. A
/// write the stream takes only part of throws std::ios_base::failure. That sets badbit alone
/// (libstdc++, libc++ and MSVC's STL), so both bits are armed: with failbit alone, a last piece
/// that failed with nothing left buffered, the disk full, threw nothing, and the cut file was
/// renamed over the cache. Nothing is written after the last piece here, so that write's own
/// state is what throws (a later output call's sentry would set failbit on its own in libstdc++).
template <typename Progress>
void WritePipelineCacheFile(std::ostream& out, std::span<const char> magic, std::uint32_t version,
                            std::span<const char> data, Progress&& progress) {
    out.exceptions(std::ios_base::failbit | std::ios_base::badbit);
    out.write(magic.data(), static_cast<std::streamsize>(magic.size()))
        .write(reinterpret_cast<const char*>(&version), sizeof(version));
    progress();
    for (size_t offset = 0; offset < data.size(); offset += PipelineCacheWriteChunk) {
        out.write(data.data() + offset,
                  static_cast<std::streamsize>(
                      (std::min)(PipelineCacheWriteChunk, data.size() - offset)));
        progress();
    }
}

/// What the timed flush of the driver pipeline cache is decided on. A default time point is
/// "never".
struct PipelineCacheFlushState {
    /// When the last flush that counts was queued: one that was saved, or failed for another
    /// reason than a read with nothing usable (AfterPipelineCacheSave)
    std::chrono::steady_clock::time_point last_saved;
    /// When the last attempt, timed flush or the save after the boot builds, ended
    std::chrono::steady_clock::time_point last_attempt;
    /// Whether that attempt got nothing usable from the driver
    bool last_failed = false;
    /// Pipelines built since the last flush was queued
    size_t pipelines = 0;
};

/// A flush is due once `pipelines_needed` pipelines were built, `interval` after the last flush
/// that counts (PipelineCacheFlushInterval; see AfterPipelineCacheSave), and
/// PipelineCacheFlushRetryFloor after the last attempt ended. After an attempt that got nothing
/// usable from the driver (a build overtook every read) neither the pipeline count nor the
/// interval is waited for, and the floor alone spaces the next try: the pipelines built since may
/// stay fewer than the count (the burst that overtook the reads ended), the last flush that counts
/// may be recent (the save after the boot builds, with the one after the precache overtaken), and
/// everything since that save would then reach the file only on a clean close. The floor runs
/// from the end of the attempt, so a save that itself takes longer than the floor is not queued
/// again with no pause.
inline constexpr std::chrono::seconds PipelineCacheFlushRetryFloor{30};
[[nodiscard]] inline bool PipelineCacheFlushDue(const PipelineCacheFlushState& state,
                                                std::chrono::steady_clock::time_point now,
                                                std::chrono::seconds interval,
                                                size_t pipelines_needed) {
    using TimePoint = std::chrono::steady_clock::time_point;
    if (!state.last_failed) {
        if (state.pipelines < pipelines_needed) {
            return false;
        }
        if (state.last_saved != TimePoint{} && now - state.last_saved < interval) {
            return false;
        }
    }
    return state.last_attempt == TimePoint{} ||
           now - state.last_attempt >= PipelineCacheFlushRetryFloor;
}

/// Whether a timed flush is still due when it starts, given `queued`, the state its check read
/// (with the pipelines it counted: the count, or fewer on the retry path), and `current`, the
/// state now. The save after the shader precache runs on the same serialization thread and can end
/// ahead of it. If that save got nothing, it stamped the attempt: the flush is then checked again
/// on the current state (with the interval from when it was queued), so it does not read the cache
/// right after an attempt that got nothing. A save that was written stamps nothing (the flush
/// timing is left as nx2 left it there), so the flush still runs behind it, as before this check.
/// Otherwise the check made when it was queued holds. One that is no longer due is not run and
/// changes nothing: the failed flag the save stored stays set, so the next pipeline built past the
/// retry floor queues it again.
[[nodiscard]] inline bool PipelineCacheFlushStillDue(const PipelineCacheFlushState& queued,
                                                     PipelineCacheFlushState current,
                                                     std::chrono::steady_clock::time_point now,
                                                     std::chrono::seconds interval,
                                                     size_t pipelines_needed) {
    if (current.last_attempt == queued.last_attempt && current.last_saved == queued.last_saved) {
        return true;
    }
    // The queueing path zeroed its count (and LoadFlushState has none): the ones it counted.
    current.pipelines = queued.pipelines;
    return PipelineCacheFlushDue(current, now, interval, pipelines_needed);
}

/// The timed flush's interval: a second per MiB of the cache last read, and no less than the
/// retry floor, as nx2 had it.
[[nodiscard]] inline std::chrono::seconds PipelineCacheFlushInterval(size_t cache_bytes) {
    return std::chrono::seconds{std::max<std::chrono::seconds::rep>(
        PipelineCacheFlushRetryFloor.count(),
        static_cast<std::chrono::seconds::rep>(cache_bytes / (1024 * 1024)))};
}

/// How a save of the driver pipeline cache ended.
enum class PipelineCacheSaveOutcome {
    /// All of the cache was written.
    Whole,
    /// Part of it was written: pipelines were built into it while it was read.
    Partial,
    /// The driver gave nothing usable, so the file was kept: a build overtook every read
    /// (MoltenVK), or it reported less than a header.
    NothingUsable,
    /// Reading it failed with an error, or the file could not be opened, written or replaced.
    Failed,
};

/// The flush state after an attempt queued at `queued` ended at `ended`. Only a read that got
/// nothing usable is tried again soon, at the retry floor: that is the failure a build overtaking
/// the read makes, and it passes. Any other attempt counts as a flush, as on nx2, whether it was
/// written or not: one that failed to write (a full disk, a directory it cannot write) would fail
/// again, and reading a large cache whole every floor would stall frames for nothing.
[[nodiscard]] inline PipelineCacheFlushState AfterPipelineCacheSave(
    PipelineCacheFlushState state, PipelineCacheSaveOutcome outcome,
    std::chrono::steady_clock::time_point queued, std::chrono::steady_clock::time_point ended,
    bool record_waiting = false) {
    state.last_attempt = ended;
    // A part saved while a precache's record waits for a whole save is retried the same way: the
    // prebuild that overtook it passes, and the record would otherwise wait for 128 runtime
    // pipelines and the interval, all session for a well-cached game.
    state.last_failed = outcome == PipelineCacheSaveOutcome::NothingUsable ||
                        (outcome == PipelineCacheSaveOutcome::Partial && record_waiting);
    if (!state.last_failed) {
        state.last_saved = queued;
    }
    return state;
}

/// Whether the end of the background prebuild queues a save of the driver pipeline cache for
/// the precache's record, which a save overtaken by the prebuild left held. Only where the driver
/// can read its cache during builds: elsewhere the save would read it at once, on the frame
/// thread, while runtime builds may run on the workers (the read that crashes there). The record
/// then waits for the game change or shutdown save, as it did before the prebuild end saved it.
[[nodiscard]] constexpr bool SavesRecordAfterPrebuild(bool record_held,
                                                      bool can_read_during_builds) noexcept {
    return record_held && can_read_during_builds;
}

/// Whether most records of a precompiled store were made on a device with other dynamic state
/// (extended dynamic state, vertex input, color write enable), so this device can prepare only
/// its compute pipelines and the few graphics ones that fit: a store made on a PC with extended
/// dynamic state, read on MoltenVK, fits there in 4081 of 124129 records.
[[nodiscard]] constexpr bool MostRecordsNotForDevice(size_t not_for_device,
                                                     size_t total) noexcept {
    return not_for_device > total - not_for_device;
}

} // namespace Vulkan
