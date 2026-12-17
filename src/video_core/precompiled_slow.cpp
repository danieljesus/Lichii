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
    u64 key{};
    while (keys.size() < MaxEntries && file.read(reinterpret_cast<char*>(&key), sizeof(key))) {
        keys.insert(key);
    }
}

bool PrecompiledSlowRecords::Contains(u64 key_hash) const {
    std::scoped_lock lock{mutex};
    return keys.contains(key_hash);
}

size_t PrecompiledSlowRecords::Count() const {
    std::scoped_lock lock{mutex};
    return keys.size();
}

bool PrecompiledSlowRecords::Note(u64 key_hash) {
    std::scoped_lock lock{mutex};
    if (keys.size() >= MaxEntries || !keys.insert(key_hash).second) {
        return false;
    }
    if (path.empty()) {
        return false;
    }
    if (!valid_file) {
        // Missing, or another format: started again with this mark's set.
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file.write(Magic.data(), Magic.size());
        file.write(reinterpret_cast<const char*>(&Version), sizeof(Version));
        for (const u64 key : keys) {
            file.write(reinterpret_cast<const char*>(&key), sizeof(key));
        }
        file.flush();
        valid_file = static_cast<bool>(file);
        return valid_file;
    }
    // A torn last entry from a crash is cut off first, so this one lands on an entry boundary.
    std::error_code error;
    const u64 size = std::filesystem::file_size(path, error);
    const u64 header = Magic.size() + sizeof(Version);
    if (!error && size > header && (size - header) % sizeof(u64) != 0) {
        std::filesystem::resize_file(path, size - (size - header) % sizeof(u64), error);
    }
    std::ofstream file(path, std::ios::binary | std::ios::app);
    file.write(reinterpret_cast<const char*>(&key_hash), sizeof(key_hash));
    file.flush();
    return static_cast<bool>(file);
}

} // namespace VideoCommon
