// SPDX-FileCopyrightText: Copyright 2018 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <mutex>
#include <string>
#include <thread>

#include <fmt/ranges.h>
#include "common/polyfill_thread.h"
#include "network/verify_user.h"
#include "web_service/retry.h"
#include "web_service/web_backend.h"

namespace WebService {

class VerifyUserJWT final : public Network::VerifyUser::Backend {
public:
    /// Asks for the key accounts are verified with. When that fails, a thread keeps trying, and
    /// until it gets the key players join without a verified account.
    explicit VerifyUserJWT(const std::string& host,
                           std::chrono::milliseconds first_retry_delay = FirstRetryDelay);
    ~VerifyUserJWT() = default;

    Network::VerifyUser::UserData LoadUserData(const std::string& verify_uid,
                                               const std::string& token) override;

private:
    std::mutex pub_key_mutex;
    std::string pub_key;
    std::jthread retry_thread;
};

} // namespace WebService
