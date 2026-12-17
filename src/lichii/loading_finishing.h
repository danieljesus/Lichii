// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <cstddef>

namespace LoadingFinishing {

/// A wait shorter than this shows nothing: the count would only flash.
inline constexpr std::chrono::milliseconds ShowAfter{1000};

/// The count of stages the loading screen shows while a Skip or a stop waits for the shader
/// stages already running: 0 (nothing shown) until the wait has lasted ShowAfter, and once none
/// run any more.
/// @param waiting  The wait began (a Skip was confirmed, or the core reported the wait)
/// @param running  Stages still running, as the core last reported (LoadCallbackStage::
///                 PrecompiledFinishing)
/// @param waited   Time since the wait began
[[nodiscard]] constexpr std::size_t Shown(bool waiting, std::size_t running,
                                          std::chrono::steady_clock::duration waited) {
    return waiting && running != 0 && waited >= ShowAfter ? running : 0;
}

} // namespace LoadingFinishing
