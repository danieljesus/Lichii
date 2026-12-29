// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wdeprecated-declarations" // for deprecated OpenSSL functions
#endif
#include <jwt/jwt.hpp>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include <algorithm>
#include <exception>
#include <system_error>
#include <openssl/err.h>
#include <openssl/pem.h>
#include "common/logging.h"
#include "web_service/verify_user_jwt.h"
#include "web_service/web_backend.h"
#include "web_service/web_result.h"

namespace WebService {

// Whether tokens can be checked with it: read as cpp-jwt does, and RSA as RS256 needs
static bool IsRsaPublicKey(const std::string& pem) {
    const jwt::BIO_uptr bio{BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())),
                            jwt::bio_deletor};
    const jwt::EC_PKEY_uptr key{PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr),
                                jwt::ev_pkey_deletor};
    ERR_clear_error();
    return key != nullptr && EVP_PKEY_id(key.get()) == EVP_PKEY_RSA;
}

// The key, or the error in place of it
static WebResult GetPublicKey(const std::string& host, std::chrono::seconds timeout,
                              std::chrono::seconds reply_timeout) {
    static std::mutex mutex;
    static std::string public_key;
    static std::string key_host;
    {
        std::scoped_lock lock{mutex};
        if (!public_key.empty() && key_host == host) {
            return WebResult{WebResult::Code::Success, "", public_key};
        }
    }
    Client client(host, "", "", timeout, reply_timeout); // no need for credentials here
    WebResult result = client.GetPlain("/jwt/external/key.pem", true);
    if (result.result_code == WebResult::Code::Success && !IsRsaPublicKey(result.returned_data)) {
        result = WebResult{WebResult::Code::WrongContent, "Not an RSA public key", ""};
    }
    if (result.result_code == WebResult::Code::Success) {
        LOG_INFO(WebService, "Fetched external JWT public key (size={})",
                 result.returned_data.size());
        std::scoped_lock lock{mutex};
        public_key = result.returned_data;
        key_host = host;
    }
    return result;
}

VerifyUserJWT::VerifyUserJWT(const std::string& host, std::chrono::milliseconds first_retry_delay) {
    // Whether there is nothing left to ask for
    const auto fetch = [this, host](std::chrono::seconds timeout,
                                    std::chrono::seconds reply_timeout = {}) {
        const WebResult result = GetPublicKey(host, timeout, reply_timeout);
        if (result.result_code == WebResult::Code::Success) {
            std::scoped_lock lock{pub_key_mutex};
            pub_key = result.returned_data;
            return true;
        }
        const bool is_final = IsFinalError(result);
        LOG_ERROR(WebService,
                  "Could not fetch external JWT public key ({}): accounts are not verified{}",
                  result.result_string, is_final ? "" : " until a later try gets it");
        return is_final;
    };
    if (fetch(Client::DefaultTimeout)) {
        return;
    }
    retry_thread = std::jthread([fetch, first_retry_delay](std::stop_token stop_token) {
        // Closing the room waits for the request in flight
        constexpr std::chrono::seconds RetryTimeout{5};
        RetryDelays delays{first_retry_delay};
        while (Common::StoppableTimedWait(stop_token, delays.Next())) {
            if (fetch(RetryTimeout, RetryTimeout)) {
                break;
            }
        }
    });
}

Network::VerifyUser::UserData VerifyUserJWT::LoadUserData(const std::string& verify_uid,
                                                          const std::string& token) try {
    // cpp-jwt expects ASCII and does not check it. It also copies the JSON recursively, and the
    // size limits how deep that goes.
    constexpr std::size_t MaxTokenSize = 4096;
    if (token.size() > MaxTokenSize ||
        std::ranges::any_of(token, [](char c) { return static_cast<unsigned char>(c) > 0x7F; })) {
        LOG_INFO(WebService, "Verification failed: the token is too long or not ASCII");
        return {};
    }
    const std::string audience = fmt::format("external-{}", verify_uid);
    using namespace jwt::params;
    std::error_code error;
    std::string key;
    {
        std::scoped_lock lock{pub_key_mutex};
        key = pub_key;
    }

    // We use the Citra backend so the issuer is citra-core
    auto decoded =
        jwt::decode(token, algorithms({"rs256"}), error, secret(key), issuer("citra-core"),
                    aud(audience), validate_iat(true), validate_jti(true));
    if (error) {
        LOG_INFO(WebService, "Verification failed: category={}, code={}, message={}",
                 error.category().name(), error.value(), error.message());
        return {};
    }
    Network::VerifyUser::UserData user_data{};
    if (decoded.payload().has_claim("username")) {
        user_data.username = decoded.payload().get_claim_value<std::string>("username");
    }
    if (decoded.payload().has_claim("displayName")) {
        user_data.display_name = decoded.payload().get_claim_value<std::string>("displayName");
    }
    if (decoded.payload().has_claim("avatarUrl")) {
        user_data.avatar_url = decoded.payload().get_claim_value<std::string>("avatarUrl");
    }
    if (decoded.payload().has_claim("roles")) {
        auto roles = decoded.payload().get_claim_value<std::vector<std::string>>("roles");
        user_data.moderator = std::find(roles.begin(), roles.end(), "moderator") != roles.end();
    }
    return user_data;
} catch (const std::exception&) {
    // cpp-jwt throws when a field has another type, even when it is given an error code
    LOG_INFO(WebService, "Verification failed: the token has unexpected contents");
    return {};
}

} // namespace WebService
