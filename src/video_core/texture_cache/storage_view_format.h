// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>

#include "common/common_types.h"
#include "shader_recompiler/shader_info.h"

namespace VideoCommon {

/// The texel size of a sized storage access (SULD.D/SUST.D), or none for a typeless one, which
/// reads the image in its own format.
[[nodiscard]] constexpr std::optional<u32> StorageAccessBytes(Shader::ImageFormat format) {
    switch (format) {
    case Shader::ImageFormat::Typeless:
        return std::nullopt;
    case Shader::ImageFormat::R8_SINT:
    case Shader::ImageFormat::R8_UINT:
        return 1;
    case Shader::ImageFormat::R16_UINT:
    case Shader::ImageFormat::R16_SINT:
        return 2;
    case Shader::ImageFormat::R32_UINT:
        return 4;
    case Shader::ImageFormat::R32G32_UINT:
    case Shader::ImageFormat::R64_UINT:
        return 8;
    case Shader::ImageFormat::R32G32B32A32_UINT:
        return 16;
    }
    return std::nullopt;
}

/// Whether a sized storage access may view an image whose host texel (or block) is
/// `host_texel_bytes` in the access's own format, as far as the size goes: a texel of another size
/// is refused, with or without view format lists (the list, where there is one, is checked after
/// this). A typeless access is always allowed, and so is any access to an image whose texel size
/// is not known (0): only a known mismatch is refused.
[[nodiscard]] constexpr bool StorageAccessSizeMatches(u32 host_texel_bytes,
                                                      Shader::ImageFormat access) {
    const auto bytes = StorageAccessBytes(access);
    if (!bytes) {
        return true;
    }
    return host_texel_bytes == 0 || *bytes == host_texel_bytes;
}

} // namespace VideoCommon
