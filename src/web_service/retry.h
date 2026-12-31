// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <random>

#include "common/common_types.h"
#include "web_service/web_result.h"

namespace WebService {

constexpr std::chrono::milliseconds FirstRetryDelay = std::chrono::seconds{15};

/// Whether the same request can't even be sent later. No reply of the service is final: a proxy in
/// front of it can answer any error for a while.
inline bool IsFinalError(const WebResult& result) {
    switch (result.result_code) {
    case WebResult::Code::InvalidURL:
    case WebResult::Code::CredentialsMissing:
    case WebResult::Code::NoWebservice:
        return true;
    default:
        return false;
    }
}

/// The wait after a failure: 1, 2, 4, 8 and then always 20 times the first one, 20 % more or less
/// as spread goes from -1 to 1.
inline std::chrono::milliseconds RetryDelay(std::chrono::milliseconds first, std::size_t failures,
                                            double spread) {
    constexpr std::array factors{1, 2, 4, 8, 20};
    const auto delay = first * factors[std::min(failures, factors.size() - 1)];
    return std::chrono::milliseconds{
        static_cast<s64>(static_cast<double>(delay.count()) * (1.0 + 0.2 * spread))};
}

/// The waits between attempts, at random so that not every room asks at once when the service is
/// back.
class RetryDelays {
public:
    explicit RetryDelays(std::chrono::milliseconds first_) : first{first_} {}

    std::chrono::milliseconds Next() {
        return RetryDelay(first, failures++, std::uniform_real_distribution{-1.0, 1.0}(random));
    }

    void Reset() {
        failures = 0;
    }

private:
    std::chrono::milliseconds first;
    std::size_t failures{};
    std::minstd_rand random{std::random_device{}()};
};

} // namespace WebService
