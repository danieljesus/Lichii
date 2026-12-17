// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <system_error>
#include <vector>

#include "video_core/precompiled_slow.h"

namespace VideoCommon {

void PrecompiledSlowRecords::Load(const std::filesystem::path& path_) {
    path = path_;
    keys.clear();
    file_entries = 0;
    valid_file = false;
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return;
    }
    std::array<char, Magic.size()> magic{};
    u32 version{};
    file.read(magic.data(), magic.size());
    file.read(reinterpret_cast<char*>(&version), sizeof(version));
    if (!file || std::string_view{magic.data(), magic.size()} != Magic || version != Version) {
        return;
    }
    valid_file = true;
    std::array<u32, 4> entry{}; // key low, key high, milliseconds, zero
    while (file_entries < MaxFileEntries &&
           file.read(reinterpret_cast<char*>(entry.data()), sizeof(entry))) {
        ++file_entries;
        const u64 key = u64{entry[0]} | (u64{entry[1]} << 32);
        if (keys.size() < MaxEntries || keys.contains(key)) {
            keys[key] = entry[2];
        }
    }
}

bool PrecompiledSlowRecords::Contains(u64 key_hash) const {
    std::scoped_lock lock{mutex};
    return keys.contains(key_hash);
}

u32 PrecompiledSlowRecords::Milliseconds(u64 key_hash) const {
    std::scoped_lock lock{mutex};
    const auto it = keys.find(key_hash);
    return it != keys.end() ? it->second : 0;
}

size_t PrecompiledSlowRecords::Count() const {
    std::scoped_lock lock{mutex};
    return keys.size();
}

bool PrecompiledSlowRecords::Note(u64 key_hash, u32 milliseconds) {
    std::scoped_lock lock{mutex};
    const auto it = keys.find(key_hash);
    if (it != keys.end() ? it->second == milliseconds : keys.size() >= MaxEntries) {
        return false;
    }
    keys[key_hash] = milliseconds;
    if (path.empty()) {
        return false;
    }
    const auto put = [](std::ofstream& file, u64 key, u32 ms) {
        const std::array<u32, 4> entry{static_cast<u32>(key), static_cast<u32>(key >> 32), ms, 0};
        file.write(reinterpret_cast<const char*>(entry.data()), sizeof(entry));
    };
    if (!valid_file || file_entries >= MaxFileEntries) {
        // Missing, another format, or full of replaced times: written again from this session's
        // marks.
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file.write(Magic.data(), Magic.size());
        file.write(reinterpret_cast<const char*>(&Version), sizeof(Version));
        for (const auto& [key, ms] : keys) {
            put(file, key, ms);
        }
        file.flush();
        valid_file = static_cast<bool>(file);
        file_entries = valid_file ? keys.size() : 0;
        return valid_file;
    }
    // A torn last entry from a crash is cut off first, so this one lands on an entry boundary.
    constexpr u64 EntrySize = 4 * sizeof(u32);
    std::error_code error;
    const u64 size = std::filesystem::file_size(path, error);
    const u64 header = Magic.size() + sizeof(Version);
    if (!error && size > header && (size - header) % EntrySize != 0) {
        std::filesystem::resize_file(path, size - (size - header) % EntrySize, error);
    }
    std::ofstream file(path, std::ios::binary | std::ios::app);
    put(file, key_hash, milliseconds);
    file.flush();
    if (!file) {
        return false;
    }
    ++file_entries;
    return true;
}

} // namespace VideoCommon
