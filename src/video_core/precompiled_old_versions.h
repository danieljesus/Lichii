// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include "common/common_types.h"

namespace VideoCommon {

/// How long none of an older store's files must have been written before it is removed. A build
/// of that version that still runs (a test build beside the one played, sharing the user folder)
/// writes them when it prepares or plays, so its store stays.
inline constexpr std::chrono::days OldPrecompiledStoreIdle{30};

/// A file in a title's shader directory, and when it was last written
struct PrecompiledDirEntry {
    std::string name;
    std::filesystem::file_time_type written;
};

/// A precompiled store of an older cache version: its precompiled_kept, precompiled_kept_index and
/// precompiled_slow .fork-v<N>.bin files. Only a build of that version reads them, so once no such
/// build runs they stay behind for good (the kept data alone is often hundreds of MB).
struct OldPrecompiledStore {
    u32 version{};
    /// The store files of this version in the directory, by name
    std::vector<std::string> files;

    bool operator==(const OldPrecompiledStore&) const = default;
};

/// The precompiled stores among `entries` that can be removed at `now`: those of a version below
/// `version`, not in `compatible`, and with no file written within OldPrecompiledStoreIdle. Lock
/// files are never named (one another emulator holds must keep its identity), so a version with
/// only its lock left is not found. Ordered by version; any other name is left out.
[[nodiscard]] std::vector<OldPrecompiledStore> FindOldPrecompiledStores(
    std::span<const PrecompiledDirEntry> entries, u32 version, std::span<const u32> compatible,
    std::filesystem::file_time_type now);

/// Removes the stores FindOldPrecompiledStores names among the regular files of `directory`, each
/// while holding its lock (precompiled_kept_index.fork-v<N>.bin.lock): a store whose lock another
/// emulator holds is left as it is. Lock files stay. Logs each file removed, and a warning for each
/// one that can't be. Returns the number of files removed.
size_t RemoveOldPrecompiledStores(const std::filesystem::path& directory, u32 version,
                                  std::span<const u32> compatible);

} // namespace VideoCommon
