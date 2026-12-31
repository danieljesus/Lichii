// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdlib>
#include <filesystem>
#include <system_error>

namespace Common {

/// On NVIDIA, Lichii keeps no driver pipeline cache of its own (DriverCachesPipelines) and relies on
/// the driver's disk cache, whose default limit is 1 GiB for the whole cache folder. A large Ocarina
/// of Time cache (~20,000 pipelines) fills it, and every boot then compiles the pipelines that no
/// longer fit again. Before anything loads the driver, give Lichii its own cache folder, so another
/// application running with the default limit can't trim it, and raise the limit to 10 GiB. A value
/// the user set for either variable is kept. Other drivers ignore both.
///
/// On Windows the driver honours the size variable too, and its default for Vulkan's cache
/// (GLCache) also stopped near 1 GiB per application: too small for a precompiled preparation, so
/// the driver drops prepared pipelines and the store prepares them again. 16 GiB holds about two
/// builds' preparations (older builds' entries stay in the folder until evicted) and the boot
/// pipelines. The variable wins over the NVIDIA Control Panel's "Shader Cache Size" either way, so
/// a limit raised above this there is lowered to it for Lichii; a value the user set for the
/// variable is kept. The folder stays the driver's: moving it would make every player prepare again
/// from nothing.
inline void SetUpNvidiaShaderDiskCache() {
#if defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
    if (std::getenv("__GL_SHADER_DISK_CACHE_PATH") == nullptr) {
        const char* const xdg_cache = std::getenv("XDG_CACHE_HOME");
        const char* const home = std::getenv("HOME");
        std::filesystem::path base;
        if (xdg_cache != nullptr && xdg_cache[0] == '/') {
            base = xdg_cache;
        } else if (home != nullptr && home[0] == '/') {
            base = std::filesystem::path{home} / ".cache";
        }
        if (!base.empty()) {
            const std::filesystem::path folder = base / "lichii" / "nvidia";
            std::error_code ec;
            std::filesystem::create_directories(folder, ec);
            if (!ec) {
                setenv("__GL_SHADER_DISK_CACHE_PATH", folder.c_str(), 0);
            }
        }
    }
    setenv("__GL_SHADER_DISK_CACHE_SIZE", "10737418240", 0);
#elif defined(_WIN32)
    if (std::getenv("__GL_SHADER_DISK_CACHE_SIZE") == nullptr) {
        _putenv_s("__GL_SHADER_DISK_CACHE_SIZE", "17179869184");
    }
#endif
}

} // namespace Common
