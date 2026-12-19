// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <charconv>
#include <exception>
#include <map>
#include <optional>
#include <string_view>
#include <system_error>

#include "common/fs/file_lock.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "video_core/precompiled_old_versions.h"

namespace VideoCommon {
namespace {

constexpr std::array<std::string_view, 3> StoreStems{
    "precompiled_kept",
    "precompiled_kept_index",
    "precompiled_slow",
};
constexpr std::string_view VersionMark = ".fork-v";
constexpr std::string_view Suffix = ".bin";

/// The version in a store file's name, written as fmt writes it: digits only, no leading zero
std::optional<u32> StoreFileVersion(std::string_view name) {
    for (const std::string_view stem : StoreStems) {
        if (!name.starts_with(stem) || !name.substr(stem.size()).starts_with(VersionMark)) {
            continue;
        }
        std::string_view rest = name.substr(stem.size() + VersionMark.size());
        if (!rest.ends_with(Suffix)) {
            return std::nullopt;
        }
        rest.remove_suffix(Suffix.size());
        if (rest.empty() || (rest.size() > 1 && rest.front() == '0')) {
            return std::nullopt;
        }
        u32 version{};
        const auto [end, error] = std::from_chars(rest.data(), rest.data() + rest.size(), version);
        if (error != std::errc{} || end != rest.data() + rest.size()) {
            return std::nullopt;
        }
        return version;
    }
    return std::nullopt;
}

} // Anonymous namespace

std::vector<OldPrecompiledStore> FindOldPrecompiledStores(
    std::span<const PrecompiledDirEntry> entries, u32 version, std::span<const u32> compatible,
    std::filesystem::file_time_type now) {
    struct Found {
        OldPrecompiledStore store;
        bool recent{};
    };
    std::map<u32, Found> found;
    for (const PrecompiledDirEntry& entry : entries) {
        const std::optional<u32> file_version = StoreFileVersion(entry.name);
        if (!file_version || *file_version >= version ||
            std::ranges::find(compatible, *file_version) != compatible.end()) {
            continue;
        }
        Found& old = found[*file_version];
        old.store.version = *file_version;
        old.store.files.push_back(entry.name);
        old.recent |= entry.written > now - OldPrecompiledStoreIdle;
    }
    std::vector<OldPrecompiledStore> result;
    for (auto& [store_version, old] : found) {
        if (!old.recent) {
            std::ranges::sort(old.store.files);
            result.push_back(std::move(old.store));
        }
    }
    return result;
}

size_t RemoveOldPrecompiledStores(const std::filesystem::path& directory, u32 version,
                                  std::span<const u32> compatible) {
    std::vector<PrecompiledDirEntry> entries;
    bool unreadable_name = false;
    std::error_code error;
    for (std::filesystem::directory_iterator it{directory, error}, end; !error && it != end;
         it.increment(error)) {
        std::error_code entry_error;
        if (!it->is_regular_file(entry_error)) {
            continue;
        }
        const auto written = it->last_write_time(entry_error);
        if (entry_error) {
            continue;
        }
        try {
            // A name that isn't valid UTF-16 on Windows doesn't convert
            entries.push_back({Common::FS::PathToUTF8String(it->path().filename()), written});
        } catch (const std::exception&) {
            unreadable_name = true;
        }
    }
    if (error) {
        LOG_WARNING(Render, "Precompiled pipelines: cannot list {} for older stores: {}",
                    Common::FS::PathToUTF8String(directory), error.message());
        return 0;
    }
    if (unreadable_name) {
        LOG_WARNING(Render, "Precompiled pipelines: skipped file names in {} that don't convert",
                    Common::FS::PathToUTF8String(directory));
    }
    size_t removed = 0;
    for (const OldPrecompiledStore& store : FindOldPrecompiledStores(
             entries, version, compatible, std::filesystem::file_time_type::clock::now())) {
        // A build of that version preparing its store holds this lock, and the store stays then.
        // The lock file itself stays: one held must keep its identity. Every name found is ASCII,
        // so it converts the same on every system.
        const Common::FS::FileLock lock{directory / ("precompiled_kept_index.fork-v" +
                                                     std::to_string(store.version) + ".bin.lock")};
        if (!lock.Held()) {
            LOG_WARNING(Render,
                        "Precompiled pipelines: the cache version {} store in {} is {}; left as "
                        "it is",
                        store.version, Common::FS::PathToUTF8String(directory),
                        lock.Busy() ? "in use by another emulator" : "not lockable");
            continue;
        }
        for (const std::string& name : store.files) {
            const std::filesystem::path path = directory / name;
            std::error_code remove_error;
            if (std::filesystem::remove(path, remove_error)) {
                LOG_INFO(Render, "Precompiled pipelines: removed {}, of cache version {}",
                         Common::FS::PathToUTF8String(path), store.version);
                ++removed;
            } else if (remove_error) {
                LOG_WARNING(Render, "Precompiled pipelines: cannot remove {}: {}",
                            Common::FS::PathToUTF8String(path), remove_error.message());
            }
        }
    }
    return removed;
}

} // namespace VideoCommon
