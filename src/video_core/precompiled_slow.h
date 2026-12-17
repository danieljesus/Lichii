// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string_view>
#include <tuple>
#include <unordered_set>

#include "common/common_types.h"

namespace VideoCommon {

/// A precompiled record whose driver stage ran this long is slow: later preparations take it last
/// and one at a time. On the Steam Deck with an empty driver cache a few records take from 27 s to
/// about 3 minutes each, while most take milliseconds.
inline constexpr std::chrono::seconds PrecompiledSlowDriverStage{10};

[[nodiscard]] constexpr bool IsSlowDriverStage(std::chrono::steady_clock::duration duration) {
    return duration > PrecompiledSlowDriverStage;
}

/// Where a pending record goes in a preparation's order: slow records after every other, then the
/// order the preparation gives (its group and rank).
struct PrecompiledOrderKey {
    bool slow{};
    u8 group{};
    u32 rank{};

    [[nodiscard]] friend constexpr bool operator<(const PrecompiledOrderKey& a,
                                                  const PrecompiledOrderKey& b) {
        return std::tie(a.slow, a.group, a.rank) < std::tie(b.slow, b.group, b.rank);
    }
};

/// Whether the preparation may start its next record now. A slow record waits while another slow
/// one is in flight, so the other workers keep going through the rest, and a Skip waits for one
/// slow driver stage at most.
[[nodiscard]] constexpr bool MayStartPrecompiled(bool next_is_slow, size_t slow_in_flight) {
    return !next_is_slow || slow_in_flight == 0;
}

/// The records a title's preparations found slow, by pipeline key hash. A file of its own next to
/// the kept store (precompiled_slow.fork-v<N>.bin), so the store's format is unchanged and a build
/// that doesn't know this file never reads it. The kept store starts over when its stamp changes
/// (driver, build, settings); these marks don't, since that is when they matter: a driver cache
/// made cold again makes the same records slow again. A record that later compiles fast keeps its
/// mark for the same reason.
///
/// The file: the magic, a u32 version, then one u64 key hash per mark, appended. A torn last
/// entry is dropped; another magic or version starts the file again on the next mark.
class PrecompiledSlowRecords {
public:
    static constexpr std::string_view Magic{"NX2PSLW1"};
    static constexpr u32 Version = 1;
    /// Marks kept at most; past it no more are added
    static constexpr size_t MaxEntries = 4096;

    PrecompiledSlowRecords() = default;
    PrecompiledSlowRecords(const PrecompiledSlowRecords&) = delete;
    PrecompiledSlowRecords& operator=(const PrecompiledSlowRecords&) = delete;

    /// Reads the marks in `path` (none when it is missing or not this format). Not thread safe.
    void Load(const std::filesystem::path& path);

    /// Thread safe from here on.

    [[nodiscard]] bool Contains(u64 key_hash) const;
    [[nodiscard]] size_t Count() const;

    /// Adds a mark and appends it to the file. False when it was there, the cap is reached, or the
    /// file can't be written (the mark then still holds for this session).
    bool Note(u64 key_hash);

private:
    mutable std::mutex mutex;
    std::filesystem::path path;
    std::unordered_set<u64> keys;
    bool valid_file{}; ///< The file holds this format: marks are appended to it
};

} // namespace VideoCommon
