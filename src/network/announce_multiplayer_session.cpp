// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <vector>
#include "announce_multiplayer_session.h"
#include "common/announce_multiplayer_room.h"
#include "common/logging.h"
#include "common/settings.h"
#include "network/network.h"

#ifdef ENABLE_WEB_SERVICE
#include "web_service/announce_room_json.h"
#endif

namespace Core {

namespace {

std::shared_ptr<AnnounceMultiplayerRoom::Backend> MakeBackend() {
#ifdef ENABLE_WEB_SERVICE
    return std::make_shared<WebService::RoomJson>(Settings::values.web_api_url.GetValue(),
                                                  Settings::values.eden_username.GetValue(),
                                                  Settings::values.eden_token.GetValue());
#else
    return std::make_shared<AnnounceMultiplayerRoom::NullBackend>();
#endif
}

} // Anonymous namespace

AnnounceMultiplayerSession::AnnounceMultiplayerSession() : backend{MakeBackend()} {}

AnnounceMultiplayerSession::AnnounceMultiplayerSession(
    std::unique_ptr<AnnounceMultiplayerRoom::Backend> backend_, std::chrono::milliseconds interval)
    : backend{std::move(backend_)}, announce_interval{interval} {}

WebService::WebResult AnnounceMultiplayerSession::Register() {
    auto room = Network::GetRoom().lock();
    if (!room) {
        return WebService::WebResult{WebService::WebResult::Code::LibError,
                                     "Network is not initialized", ""};
    }
    if (room->GetState() != Network::Room::State::Open) {
        return WebService::WebResult{WebService::WebResult::Code::LibError, "Room is not open", ""};
    }
    UpdateBackendData(room);
    WebService::WebResult result = GetBackend()->Register();
    if (result.result_code != WebService::WebResult::Code::Success) {
        return result;
    }
    LOG_INFO(WebService, "Room has been registered");
    room->SetVerifyUID(result.returned_data);
    registered = true;
    return WebService::WebResult{WebService::WebResult::Code::Success, "", ""};
}

void AnnounceMultiplayerSession::Start() {
    if (announce_multiplayer_thread.has_value()) {
        Stop();
    }
    // Still set when the last thread ended before Stop() asked it to
    shutdown_event.Reset();
    announce_multiplayer_thread.emplace([&] {
        // Invokes all current bound error callbacks.
        const auto ErrorCallback = [this](WebService::WebResult result) {
            std::lock_guard lock(callback_mutex);
            for (auto callback : error_callbacks)
                (*callback)(result);
        };

        WebService::RetryDelays register_delays{announce_interval};
        auto next_time = std::chrono::steady_clock::now();
        while (!shutdown_event.WaitUntil(next_time)) {
            next_time = std::chrono::steady_clock::now() + announce_interval;
            auto room = Network::GetRoom().lock();
            if (!room) {
                break;
            }
            if (room->GetState() != Network::Room::State::Open) {
                break;
            }
            if (!registered) {
                const WebService::WebResult result = Register();
                if (result.result_code == WebService::WebResult::Code::Success) {
                    register_delays.Reset();
                    continue;
                }
                ErrorCallback(result);
                if (WebService::IsFinalError(result)) {
                    LOG_ERROR(WebService,
                              "The room can't be put in the public list ({}): it stays open but "
                              "unlisted",
                              result.result_string);
                    break;
                }
                const auto delay = register_delays.Next();
                LOG_WARNING(WebService,
                            "The room is not in the public list yet ({}): next try in {} s",
                            result.result_string,
                            std::chrono::duration_cast<std::chrono::seconds>(delay).count());
                next_time = std::chrono::steady_clock::now() + delay;
                continue;
            }
            UpdateBackendData(room);
            WebService::WebResult result = GetBackend()->Update();
            if (result.result_code != WebService::WebResult::Code::Success) {
                ErrorCallback(result);
            }
            if (result.result_string == "404") {
                // Needs to register the room again
                registered = false;
                next_time = std::chrono::steady_clock::now();
            }
        }
    });
}

void AnnounceMultiplayerSession::Stop() {
    if (announce_multiplayer_thread.has_value()) {
        shutdown_event.Set();
        announce_multiplayer_thread.reset();
        GetBackend()->Delete();
        registered = false;
    }
}

AnnounceMultiplayerSession::CallbackHandle AnnounceMultiplayerSession::BindErrorCallback(
    std::function<void(const WebService::WebResult&)> function) {
    std::lock_guard lock(callback_mutex);
    auto handle = std::make_shared<std::function<void(const WebService::WebResult&)>>(function);
    error_callbacks.insert(handle);
    return handle;
}

void AnnounceMultiplayerSession::UnbindErrorCallback(CallbackHandle handle) {
    std::lock_guard lock(callback_mutex);
    error_callbacks.erase(handle);
}

AnnounceMultiplayerSession::~AnnounceMultiplayerSession() {
    Stop();
}

void AnnounceMultiplayerSession::UpdateBackendData(std::shared_ptr<Network::Room> room) {
    Network::RoomInformation room_information = room->GetRoomInformation();
    std::vector<AnnounceMultiplayerRoom::Member> memberlist = room->GetRoomMemberList();
    const auto current = GetBackend();
    current->SetRoomInformation(room_information.name, room_information.description,
                                room_information.port, room_information.member_slots,
                                Network::network_version, room->HasPassword(),
                                room_information.preferred_game);
    current->ClearPlayers();
    for (const auto& member : memberlist) {
        current->AddPlayer(member);
    }
}

AnnounceMultiplayerRoom::RoomList AnnounceMultiplayerSession::GetRoomList() {
    return GetBackend()->GetRoomList();
}

std::shared_ptr<AnnounceMultiplayerRoom::Backend> AnnounceMultiplayerSession::GetBackend() const {
    std::lock_guard lock(backend_mutex);
    return backend;
}

void AnnounceMultiplayerSession::UpdateCredentials() {
    if (IsRunning()) {
        LOG_ERROR(WebService, "The credentials can't change while a room is announced");
        return;
    }
    auto last = MakeBackend();
    {
        std::lock_guard lock(backend_mutex);
        backend.swap(last);
    }
    // The last one goes away here, or when the GetRoomList that uses it ends
}

} // namespace Core
