// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/precompiled_progress_log.h"

using namespace std::chrono_literals;
using Vulkan::PrecompiledProgressLogDue;

TEST_CASE("A short precompiled preparation logs no progress line", "[video_core][precompiled]") {
    for (const bool loading_screen : {true, false}) {
        REQUIRE_FALSE(PrecompiledProgressLogDue(0s, 0s, loading_screen));
        REQUIRE_FALSE(PrecompiledProgressLogDue(9s, 9s, loading_screen));
        REQUIRE_FALSE(PrecompiledProgressLogDue(9999ms, 9999ms, loading_screen));
    }
}

TEST_CASE("The loading screen logs progress every 10 s", "[video_core][precompiled]") {
    REQUIRE(PrecompiledProgressLogDue(10s, 10s, true));
    REQUIRE_FALSE(PrecompiledProgressLogDue(25s, 9s, true));
    REQUIRE(PrecompiledProgressLogDue(25s, 10s, true));
    // Twenty-two minutes in, a line is still due every 10 s.
    REQUIRE(PrecompiledProgressLogDue(22min, 10s, true));
}

TEST_CASE("A preparation while the game runs logs progress every 30 s",
          "[video_core][precompiled]") {
    REQUIRE_FALSE(PrecompiledProgressLogDue(10s, 10s, false));
    REQUIRE_FALSE(PrecompiledProgressLogDue(29s, 29s, false));
    REQUIRE(PrecompiledProgressLogDue(30s, 30s, false));
    REQUIRE_FALSE(PrecompiledProgressLogDue(2min, 29s, false));
    REQUIRE(PrecompiledProgressLogDue(2min, 30s, false));
}
