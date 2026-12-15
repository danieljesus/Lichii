// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "lichii/play_build_offer.h"

using namespace PlayBuildOffer;

TEST_CASE("Precompiled build state lines written by earlier builds read the same",
          "[play_build_offer]") {
    CHECK(Parse("").kind == State::Kind::None);
    CHECK(Parse("garbage 5").kind == State::Kind::None);

    const State declined = Parse("declined 1200\n");
    CHECK(declined.kind == State::Kind::Declined);
    CHECK(declined.recorded == 1200);

    const State never = Parse("never 3000\n");
    CHECK(never.kind == State::Kind::Never);
    CHECK(never.recorded == 3000);

    const State built = Parse("built 4000\n");
    CHECK(built.kind == State::Kind::Built);
    CHECK(built.recorded == 4000);
    CHECK(built.asked == 0);

    const State asked = Parse("built 4000 6000\n");
    CHECK(asked.kind == State::Kind::Built);
    CHECK(asked.recorded == 4000);
    CHECK(asked.asked == 6000);
}

TEST_CASE("Precompiled build state lines keep their format", "[play_build_offer]") {
    CHECK(Format("built", 4000) == "built 4000\n");
    CHECK(Format("built", 4000, 6000) == "built 4000 6000\n");
    CHECK(Format("declined", 1200) == "declined 1200\n");
    CHECK(AnswerNever(3000) == "never 3000\n");
}

TEST_CASE("The precompiled build offer waits for enough play", "[play_build_offer]") {
    const State none{};
    CHECK(Decide(none, false, 999) == Offer::None);
    CHECK(Decide(none, false, 1000) == Offer::First);

    // A file that came from elsewhere is never offered over.
    CHECK(Decide(none, true, 100000) == Offer::None);

    const State never{State::Kind::Never, 1000};
    CHECK(Decide(never, false, 100000) == Offer::None);

    // Declined at 1200: offered again 1000 later, unless a file appeared meanwhile.
    const State declined{State::Kind::Declined, 1200};
    CHECK(Decide(declined, false, 2199) == Offer::None);
    CHECK(Decide(declined, false, 2200) == Offer::First);
    CHECK(Decide(declined, true, 100000) == Offer::None);

    // Built from 8000: a rebuild needs a quarter more (2000), at least 1000.
    const State built{State::Kind::Built, 8000};
    CHECK(Decide(built, true, 9999) == Offer::None);
    CHECK(Decide(built, true, 10000) == Offer::Rebuild);
    const State small{State::Kind::Built, 1000};
    CHECK(Decide(small, true, 1999) == Offer::None);
    CHECK(Decide(small, true, 2000) == Offer::Rebuild);

    // A rebuild declined at 12000 waits for a quarter more than that.
    const State asked{State::Kind::Built, 8000, 12000};
    CHECK(Decide(asked, true, 14999) == Offer::None);
    CHECK(Decide(asked, true, 15000) == Offer::Rebuild);

    // Built, but the file is gone: offered as a first build again.
    CHECK(Decide(built, false, 1000) == Offer::First);
}

TEST_CASE("Answering Not now records where the offer was declined", "[play_build_offer]") {
    const State none{};
    CHECK(AnswerNotNow(none, Offer::First, 1500) == "declined 1500\n");
    const State built{State::Kind::Built, 8000};
    // A declined rebuild keeps the count the file was built from.
    CHECK(AnswerNotNow(built, Offer::Rebuild, 10000) == "built 8000 10000\n");
    CHECK(Parse(AnswerNotNow(built, Offer::Rebuild, 10000)).asked == 10000);
}
