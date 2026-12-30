// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>

#include <catch2/catch_test_macros.hpp>

#include "web_service/retry.h"
#include "web_service/web_result.h"

namespace WebService {

using namespace std::chrono_literals;
using Code = WebResult::Code;

TEST_CASE("RetryDelay: the waits grow up to 5 minutes", "[web_service]") {
    CHECK(RetryDelay(FirstRetryDelay, 0, 0.0) == 15s);
    CHECK(RetryDelay(FirstRetryDelay, 1, 0.0) == 30s);
    CHECK(RetryDelay(FirstRetryDelay, 2, 0.0) == 1min);
    CHECK(RetryDelay(FirstRetryDelay, 3, 0.0) == 2min);
    CHECK(RetryDelay(FirstRetryDelay, 4, 0.0) == 5min);
    CHECK(RetryDelay(FirstRetryDelay, 1000, 0.0) == 5min);
    CHECK(RetryDelay(FirstRetryDelay, 0, -1.0) == 12s);
    CHECK(RetryDelay(FirstRetryDelay, 4, 1.0) == 6min);

    RetryDelays delays{FirstRetryDelay};
    for (int i = 0; i < 10; ++i) {
        delays.Next();
    }
    const auto last = delays.Next();
    CHECK((last >= 4min && last <= 6min));
    delays.Reset();
    const auto first = delays.Next();
    CHECK((first >= 12s && first <= 18s));
}

TEST_CASE("IsFinalError: only a request that can't be sent", "[web_service]") {
    for (const char* const status : {"302", "400", "401", "403", "404", "429", "500", "503"}) {
        CAPTURE(status);
        CHECK_FALSE(IsFinalError({Code::HttpError, status, ""}));
    }
    CHECK(IsFinalError({Code::InvalidURL, "", ""}));
    CHECK(IsFinalError({Code::CredentialsMissing, "", ""}));
    CHECK(IsFinalError({Code::NoWebservice, "", ""}));
    CHECK_FALSE(IsFinalError({Code::LibError, "Null response", ""}));
    CHECK_FALSE(IsFinalError({Code::WrongContent, "", ""}));
}

} // namespace WebService
