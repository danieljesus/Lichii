// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <string_view>
#include <vector>

#include "common/logging.h"
#include "common/param_package.h"
#include "common/settings.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_util.h"
#include "input_common/main.h"
#include "lichii/util/controller_auto_assign.h"

namespace {

using Core::HID::EmulatedController;
using Core::HID::NpadIdType;

bool IsControllerEngine(std::string_view engine) {
    return engine.empty() || engine == "any" || engine == "sdl" || engine == "joycon" ||
           engine == "gcpad";
}

bool IsConnectedControllerEngine(std::string_view engine) {
    return engine == "sdl" || engine == "joycon" || engine == "gcpad";
}

bool MatchesDevice(const Common::ParamPackage& param, const Common::ParamPackage& device) {
    if (param.Get("engine", "") == device.Get("engine", "") &&
        param.Get("guid", "") == device.Get("guid", "") &&
        param.Get("port", -1) == device.Get("port", -1)) {
        return true;
    }
    if (param.Has("alt")) {
        return MatchesDevice(Common::ParamPackage{param.Get("alt", "")}, device);
    }
    return false;
}

bool MatchesDevice(const std::string& input, const Common::ParamPackage& device) {
    return MatchesDevice(Common::ParamPackage{input}, device);
}

bool PlayerUsesDevice(const Settings::PlayerInput& player, const Common::ParamPackage& device) {
    return std::ranges::any_of(
               player.buttons, [&](const auto& param) { return MatchesDevice(param, device); }) ||
           std::ranges::any_of(
               player.analogs, [&](const auto& param) { return MatchesDevice(param, device); }) ||
           std::ranges::any_of(
               player.motions, [&](const auto& param) { return MatchesDevice(param, device); });
}

bool ControllerUsesDevice(const EmulatedController& controller,
                          const Common::ParamPackage& device) {
    for (std::size_t index = 0; index < Settings::NativeButton::NumButtons; ++index) {
        if (MatchesDevice(controller.GetButtonParam(index), device)) {
            return true;
        }
    }
    for (std::size_t index = 0; index < Settings::NativeAnalog::NumAnalogs; ++index) {
        if (MatchesDevice(controller.GetStickParam(index), device)) {
            return true;
        }
    }
    return false;
}

} // namespace

void AutoAssignController(Core::HID::HIDCore& hid_core,
                          InputCommon::InputSubsystem& input_subsystem) {
    auto& players = Settings::values.players.GetValue();
    if (players.empty()) {
        return;
    }

    // In docked mode the pad the user holds is Player 1, in handheld mode it is the Handheld
    // entry. Only a connected entry is reconciled, and Player 1 wins if both are connected.
    const NpadIdType candidates[2]{NpadIdType::Player1, NpadIdType::Handheld};
    Settings::PlayerInput* active{};
    NpadIdType active_id{};
    for (const auto id : candidates) {
        const auto index = Service::HID::NpadIdTypeToIndex(id);
        if (index >= players.size() || !players[index].connected) {
            continue;
        }
        active = &players[index];
        active_id = id;
        break;
    }
    if (active == nullptr) {
        return;
    }
    auto& player = *active;
    const char* const player_name =
        active_id == NpadIdType::Handheld ? "Handheld" : "Player 1";

    // Only take over when the buttons are controller mappings, "any" or nothing at all.
    // Keyboard, mouse and UDP mappings are explicit choices and are left alone.
    for (const auto& button : player.buttons) {
        if (!IsControllerEngine(Common::ParamPackage{button}.Get("engine", ""))) {
            return;
        }
    }

    auto* controller = hid_core.GetEmulatedController(active_id);
    if (controller == nullptr || controller->IsConfiguring()) {
        return;
    }

    std::vector<Common::ParamPackage> controllers;
    for (const auto& device : input_subsystem.GetInputDevices()) {
        if (IsConnectedControllerEngine(device.Get("engine", ""))) {
            controllers.push_back(device);
        }
    }

    const auto is_used_by_other = [&](const Common::ParamPackage& device) {
        for (std::size_t index = 0; index < players.size(); ++index) {
            const auto id = Service::HID::IndexToNpadIdType(index);
            const auto& other = players[index];
            if (!other.connected || id == NpadIdType::Player1 || id == NpadIdType::Handheld) {
                continue;
            }
            if (PlayerUsesDevice(other, device)) {
                return true;
            }
        }
        return false;
    };

    const auto names_one = [](const std::string& input) {
        return IsConnectedControllerEngine(Common::ParamPackage{input}.Get("engine", ""));
    };
    // The buttons say which controller is the saved one. Without any, a stick or motion binding
    // does, and that controller still has to be given the buttons below.
    const bool buttons_name_one = std::ranges::any_of(player.buttons, names_one);
    const auto saved = std::ranges::find_if(controllers, [&](const auto& device) {
        if (!buttons_name_one) {
            return PlayerUsesDevice(player, device);
        }
        return std::ranges::any_of(
            player.buttons, [&](const auto& button) { return MatchesDevice(button, device); });
    });
    const bool saved_connected = saved != controllers.end();

    if (saved_connected) {
        if (controller->HasTemporaryInputParams() && !ControllerUsesDevice(*controller, *saved)) {
            controller->RestoreSavedInputParams();
            LOG_INFO(Frontend, "Restored saved assignment for {}", player_name);
        }
        if (buttons_name_one) {
            return;
        }
    }

    if (controller->HasTemporaryInputParams()) {
        const bool replacement_available = std::ranges::any_of(controllers, [&](const auto& device) {
            return ControllerUsesDevice(*controller, device) && !is_used_by_other(device);
        });
        if (replacement_available) {
            return;
        }
        controller->RestoreSavedInputParams();
        LOG_INFO(Frontend, "Restored saved assignment for {} after its replacement left",
                 player_name);
    }

    // Leave the choice to the user when more than one controller is connected.
    if (!saved_connected && controllers.size() != 1) {
        return;
    }
    const auto& device = saved_connected ? *saved : controllers.front();
    if (is_used_by_other(device)) {
        return;
    }

    const auto display = device.Get("display", "controller");
    const auto buttons = input_subsystem.GetButtonMappingForDevice(device);
    if (buttons.empty()) {
        return;
    }

    // A source that isn't a controller, or a binding the user set up for this controller, stays.
    const auto keeps = [&device](const Common::ParamPackage& param) {
        return !IsControllerEngine(param.Get("engine", "")) || MatchesDevice(param, device);
    };

    Core::HID::ButtonParams new_buttons{};
    Core::HID::StickParams new_sticks{};
    Core::HID::ControllerMotionParams new_motions{};
    for (std::size_t index = 0; index < new_buttons.size(); ++index) {
        const auto param = Common::ParamPackage{player.buttons[index]};
        new_buttons[index] = keeps(param) ? param : Common::ParamPackage{};
    }
    for (std::size_t index = 0; index < new_sticks.size(); ++index) {
        const auto param = Common::ParamPackage{player.analogs[index]};
        new_sticks[index] = keeps(param) ? param : Common::ParamPackage{};
    }
    for (std::size_t index = 0; index < new_motions.size(); ++index) {
        const auto param = Common::ParamPackage{player.motions[index]};
        new_motions[index] = keeps(param) ? param : Common::ParamPackage{};
    }

    for (const auto& [index, mapping] : buttons) {
        auto param = mapping;
        param.Set("display", display);
        new_buttons[static_cast<std::size_t>(index)] = std::move(param);
    }
    for (const auto& [index, mapping] : input_subsystem.GetAnalogMappingForDevice(device)) {
        const auto slot = static_cast<std::size_t>(index);
        if (slot >= new_sticks.size() || keeps(Common::ParamPackage{player.analogs[slot]})) {
            continue;
        }
        auto param = mapping;
        param.Set("display", display);
        new_sticks[slot] = std::move(param);
    }
    for (const auto& [index, mapping] : input_subsystem.GetMotionMappingForDevice(device)) {
        const auto slot = static_cast<std::size_t>(index);
        if (slot >= new_motions.size() || keeps(Common::ParamPackage{player.motions[slot]})) {
            continue;
        }
        auto param = mapping;
        param.Set("display", display);
        new_motions[slot] = std::move(param);
    }

    const bool names_controller = buttons_name_one ||
                                  std::ranges::any_of(player.analogs, names_one) ||
                                  std::ranges::any_of(player.motions, names_one);
    if (!names_controller) {
        // No controller to wait for: this one becomes the saved one.
        const auto serialize = [](const Common::ParamPackage& param) { return param.Serialize(); };
        std::ranges::transform(new_buttons, player.buttons.begin(), serialize);
        std::ranges::transform(new_sticks, player.analogs.begin(), serialize);
        std::ranges::transform(new_motions, player.motions.begin(), serialize);
        controller->RestoreSavedInputParams();
        LOG_INFO(Frontend, "Auto-assigned {} to {} (engine={} guid={} port={})", player_name,
                 display, device.Get("engine", ""), device.Get("guid", ""), device.Get("port", -1));
        return;
    }

    controller->SetTemporaryInputParams(new_buttons, new_sticks, new_motions);
    LOG_INFO(Frontend,
             "Auto-assigned {} to {} temporarily (engine={} guid={} port={}); saved mapping kept",
             player_name, display, device.Get("engine", ""), device.Get("guid", ""),
             device.Get("port", -1));
}
