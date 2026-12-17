// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <catch2/catch_test_macros.hpp>

#include "lichii/loading_finishing.h"

using namespace std::chrono_literals;
using LoadingFinishing::Shown;

TEST_CASE("Loading screen: no finishing count before a Skip waits", "[lichii][loading]") {
    // Before the press: preparing, nothing finishing.
    REQUIRE(Shown(false, 4, 0s) == 0);
    REQUIRE(Shown(false, 4, 30s) == 0);
}

TEST_CASE("Loading screen: the finishing count shows after a second of waiting",
          "[lichii][loading]") {
    // At the press, and while the wait is shorter than a second: nothing, so a short wait
    // doesn't flash a count.
    REQUIRE(Shown(true, 0, 0s) == 0); // the core hasn't reported yet
    REQUIRE(Shown(true, 4, 0s) == 0);
    REQUIRE(Shown(true, 4, 999ms) == 0);
    // Then the count of stages still running, as each ends.
    REQUIRE(Shown(true, 4, 1s) == 4);
    REQUIRE(Shown(true, 3, 25s) == 3);
    REQUIRE(Shown(true, 1, 170s) == 1);
    // None left: nothing.
    REQUIRE(Shown(true, 0, 172s) == 0);
}
