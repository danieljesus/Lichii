// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/settings.h"

namespace VideoCore::Tests {

// Sets Settings' ASTC recompression override for its lifetime, and clears it again however the
// test ends (a failed REQUIRE or a SKIP included).
struct AstcRecompressionOverride {
    explicit AstcRecompressionOverride(Settings::AstcRecompression recompression) {
        Settings::SetAstcRecompressionOverride(recompression);
    }
    ~AstcRecompressionOverride() {
        Settings::SetAstcRecompressionOverride(std::nullopt);
    }
    AstcRecompressionOverride(const AstcRecompressionOverride&) = delete;
    AstcRecompressionOverride& operator=(const AstcRecompressionOverride&) = delete;
};

} // namespace VideoCore::Tests
