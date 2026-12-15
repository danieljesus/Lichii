// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <istream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

#include "common/common_types.h"

/// When the library offers to build a game's precompiled shaders from the player's own play.
/// Kept apart from MainWindow so the rules can be tested without a window.
namespace PlayBuildOffer {

/// What is known of a precompiled file built from the player's own play
/// (<shader dir>/<title>/precompiled_from_play.fork-v<N>.txt): built from how many recorded
/// pipelines, or the player declined at how many, or never wants to be asked. A "built" state
/// also keeps the count a rebuild offer was last declined at (asked), so the next offer waits for
/// more play than that. The file's format is "<kind> <recorded>[ <asked>]".
struct State {
    enum class Kind { None, Built, Declined, Never } kind{Kind::None};
    u64 recorded{};
    u64 asked{};
};

/// Recorded pipelines before the first offer to build a precompiled file from them.
constexpr u64 FirstThreshold = 1000;

inline State Parse(std::istream& file) {
    std::string kind;
    u64 recorded = 0;
    u64 asked = 0;
    if (!(file >> kind)) {
        return {};
    }
    file >> recorded;
    if (!(file >> asked)) {
        asked = 0;
    }
    if (kind == "built") {
        return {State::Kind::Built, recorded, asked};
    }
    if (kind == "declined") {
        return {State::Kind::Declined, recorded};
    }
    if (kind == "never") {
        return {State::Kind::Never, recorded};
    }
    return {};
}

inline State Parse(std::string_view text) {
    std::istringstream stream{std::string{text}};
    return Parse(stream);
}

inline std::string Format(std::string_view kind, u64 recorded, u64 asked = 0) {
    std::string line{kind};
    line += ' ';
    line += std::to_string(recorded);
    if (asked != 0) {
        line += ' ';
        line += std::to_string(asked);
    }
    line += '\n';
    return line;
}

/// How many recorded pipelines an offer needs, or nothing when the game is never offered: the
/// player said never, or its precompiled file came from elsewhere (the nx2-precompile tool).
inline std::optional<u64> Wanted(const State& state, bool have_file) {
    switch (state.kind) {
    case State::Kind::Never:
        return std::nullopt;
    case State::Kind::None:
        if (have_file) {
            return std::nullopt;
        }
        return FirstThreshold;
    case State::Kind::Built: {
        if (!have_file) {
            return FirstThreshold;
        }
        // A quarter more, at least 1000; after a declined offer, that much more than when it was
        // declined, so a game that records shaders fast is not asked after every session.
        u64 wanted = state.recorded + std::max<u64>(FirstThreshold, state.recorded / 4);
        if (state.asked != 0) {
            wanted = std::max(wanted, state.asked + std::max<u64>(FirstThreshold, state.asked / 4));
        }
        return wanted;
    }
    case State::Kind::Declined:
        // A file that appeared after the declined offer came from elsewhere: leave it alone.
        if (have_file) {
            return std::nullopt;
        }
        return state.recorded + FirstThreshold;
    }
    return std::nullopt;
}

enum class Offer { None, First, Rebuild };

/// The offer for a game whose play has recorded this many pipelines.
inline Offer Decide(const State& state, bool have_file, u64 recorded) {
    const auto wanted = Wanted(state, have_file);
    if (!wanted || recorded < *wanted) {
        return Offer::None;
    }
    return state.kind == State::Kind::Built && have_file ? Offer::Rebuild : Offer::First;
}

/// The state line each answer leaves. An unanswered offer (the window closed with it open)
/// leaves nothing, so the game is offered again after its next session.
inline std::string AnswerNotNow(const State& state, Offer offer, u64 recorded) {
    if (offer == Offer::Rebuild) {
        return Format("built", state.recorded, recorded);
    }
    return Format("declined", recorded);
}

inline std::string AnswerNever(u64 recorded) {
    return Format("never", recorded);
}

} // namespace PlayBuildOffer
