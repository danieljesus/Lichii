// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>

namespace Vulkan {

/// Whether a precompiled preparation logs its progress line now. On the loading screen the line
/// comes every 10 s, while the game runs every 30 s, and never in the first 10 s, so a short
/// preparation logs none.
/// @param since_begin    Time since the preparation began
/// @param since_last_log Time since its last progress line, or since it began if it has none
/// @param loading_screen Whether the loading screen shows the preparation
[[nodiscard]] constexpr bool PrecompiledProgressLogDue(
    std::chrono::steady_clock::duration since_begin,
    std::chrono::steady_clock::duration since_last_log, bool loading_screen) {
    using std::chrono::seconds;
    return since_begin >= seconds{10} &&
           since_last_log >= (loading_screen ? seconds{10} : seconds{30});
}

} // namespace Vulkan
