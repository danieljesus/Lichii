// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <vector>

#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>

#include "common/param_package.h"
#include "common/settings.h"
#include "core/core.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_util.h"
#include "input_common/main.h"
#include "lichii/util/controller_auto_assign.h"
#include "tests/core/system_test_context.h"

#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"

namespace {

using Core::HID::NpadIdType;

constexpr Uint16 XboxOneS = 0x02e0;
constexpr Uint16 XboxOneSNewFirmware = 0x02fd;

class VirtualPad {
public:
    /// SDL's XInput driver puts the slot in the name, which changes the CRC in the GUID.
    VirtualPad(InputCommon::InputSubsystem& input_, int slot, Uint16 product = XboxOneS)
        : VirtualPad{input_, "XInput Controller #" + std::to_string(slot), product,
                     SDL_JOYSTICK_TYPE_GAMEPAD} {}

    VirtualPad(InputCommon::InputSubsystem& input_, const std::string& name, Uint16 product,
               SDL_JoystickType type)
        : input{input_} {
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = static_cast<Uint16>(type);
        desc.vendor_id = 0x045e;
        desc.product_id = product;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.name = name.c_str();
        id = SDL_AttachVirtualJoystick(&desc);
        REQUIRE(id != 0);
        input.PumpEvents();
    }

    ~VirtualPad() {
        SDL_DetachVirtualJoystick(id);
        input.PumpEvents();
    }

    VirtualPad(const VirtualPad&) = delete;
    VirtualPad& operator=(const VirtualPad&) = delete;

    Common::ParamPackage Device() const {
        return input.GetGamepadDevice(id);
    }

    int Port() const {
        return Device().Get("port", -1);
    }

    SDL_JoystickID Id() const {
        return id;
    }

    void HoldA(bool down) {
        REQUIRE(SDL_SetJoystickVirtualButton(SDL_GetJoystickFromID(id), SDL_GAMEPAD_BUTTON_EAST,
                                             down));
        input.PumpEvents();
    }

    void HoldLeftStick(bool right) {
        REQUIRE(SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(id), SDL_GAMEPAD_AXIS_LEFTX,
                                           right ? 32767 : 0));
        input.PumpEvents();
    }

private:
    InputCommon::InputSubsystem& input;
    SDL_JoystickID id{};
};

struct Setup {
    Setup() {
        // Only virtual pads: they skip SDL's filter, which refuses every real one here.
        SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT, "0x0001/0x0001");
        Settings::values.enable_joycon_driver = false;
        input.Initialize();
        for (std::size_t i = 0; i < players.size(); ++i) {
            players[i] = {};
            players[i].connected = i < 2;
        }
    }

    ~Setup() {
        system.HIDCore().UnloadInputDevices();
        input.Shutdown();
        players = previous_players;
        Settings::values.enable_joycon_driver = previous_joycon_driver;
        SDL_ResetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT);
    }

    /// Selects the pad for the player, as the Input Device list does, and saves it.
    void Give(NpadIdType player, const VirtualPad& pad) {
        auto* const controller = system.HIDCore().GetEmulatedController(player);
        controller->SetNpadStyleIndex(Core::HID::NpadStyleIndex::Fullkey);
        controller->Connect();
        for (const auto& [index, param] : input.GetButtonMappingForDevice(pad.Device())) {
            controller->SetButtonParam(static_cast<std::size_t>(index), param);
        }
        for (const auto& [index, param] : input.GetAnalogMappingForDevice(pad.Device())) {
            controller->SetStickParam(static_cast<std::size_t>(index), param);
        }
        controller->SaveCurrentConfig();
    }

    bool HoldsA(NpadIdType player) {
        return system.HIDCore().GetEmulatedController(player)->GetNpadButtons().a != 0;
    }

    void AutoAssign() {
        AutoAssignController(system.HIDCore(), input);
    }

    const Settings::PlayerInput& Saved(NpadIdType player) const {
        return players[Service::HID::NpadIdTypeToIndex(player)];
    }

    void CheckSavedUnchanged(NpadIdType player, const Settings::PlayerInput& expected) const {
        const auto& current = Saved(player);
        CHECK(current.connected == expected.connected);
        CHECK(current.controller_type == expected.controller_type);
        CHECK(current.buttons == expected.buttons);
        CHECK(current.analogs == expected.analogs);
        CHECK(current.motions == expected.motions);
        CHECK(current.profile_name == expected.profile_name);
        CHECK(current.vibration_enabled == expected.vibration_enabled);
        CHECK(current.vibration_strength == expected.vibration_strength);
    }

    bool LiveUsesDevice(NpadIdType player, const Common::ParamPackage& device) {
        const auto engine = device.Get("engine", "");
        const auto guid = device.Get("guid", "");
        const auto port = device.Get("port", -1);
        const auto matches = [&](const Common::ParamPackage& param) {
            return param.Get("engine", "") == engine && param.Get("guid", "") == guid &&
                   param.Get("port", -1) == port;
        };
        auto* const controller = system.HIDCore().GetEmulatedController(player);
        for (std::size_t i = 0; i < Settings::NativeButton::NumButtons; ++i) {
            if (matches(controller->GetButtonParam(i))) {
                return true;
            }
        }
        for (std::size_t i = 0; i < Settings::NativeAnalog::NumAnalogs; ++i) {
            if (matches(controller->GetStickParam(i))) {
                return true;
            }
        }
        return false;
    }

    bool LiveUsesPad(NpadIdType player, const VirtualPad& pad) {
        return LiveUsesDevice(player, pad.Device());
    }

    std::vector<std::string> Labels() const {
        std::vector<std::string> labels;
        for (const auto& device : input.GetInputDevices()) {
            if (device.Get("engine", "") == "sdl") {
                labels.push_back(device.Get("display", ""));
            }
        }
        std::ranges::sort(labels);
        return labels;
    }

    void CheckEachPadDrivesItsPlayer(VirtualPad& first, VirtualPad& second) {
        first.HoldA(true);
        CHECK(HoldsA(NpadIdType::Player1));
        CHECK_FALSE(HoldsA(NpadIdType::Player2));
        first.HoldA(false);
        second.HoldA(true);
        CHECK_FALSE(HoldsA(NpadIdType::Player1));
        CHECK(HoldsA(NpadIdType::Player2));
        second.HoldA(false);
    }

    ScopedSystemTestContext environment;
    std::array<Settings::PlayerInput, 10>& players = Settings::values.players.GetValue();
    const std::array<Settings::PlayerInput, 10> previous_players = players;
    const bool previous_joycon_driver = Settings::values.enable_joycon_driver.GetValue();
    InputCommon::InputSubsystem input;
    Core::System system;
};

} // namespace

TEST_CASE("Two identical controllers each drive their own player", "[input_common]") {
    Setup setup;
    auto first = std::make_unique<VirtualPad>(setup.input, 1);
    VirtualPad second{setup.input, 2};
    REQUIRE(first->Device().Get("guid", "") == second.Device().Get("guid", ""));
    CHECK(setup.Labels() ==
          std::vector<std::string>{"Xbox One Controller 0", "Xbox One Controller 1"});
    setup.Give(NpadIdType::Player1, *first);
    setup.Give(NpadIdType::Player2, second);
    setup.CheckEachPadDrivesItsPlayer(*first, second);

    first.reset();
    CHECK(setup.Labels() == std::vector<std::string>{"Xbox One Controller 1"});
    CHECK(second.Port() == 1);
    first = std::make_unique<VirtualPad>(setup.input, 1);
    CHECK(first->Port() == 0);
    setup.CheckEachPadDrivesItsPlayer(*first, second);
}

TEST_CASE("Discovering a controller twice leaves the other player's port free", "[input_common]") {
    Setup setup;
    auto first = std::make_unique<VirtualPad>(setup.input, 1);
    setup.Give(NpadIdType::Player1, *first);
    {
        VirtualPad second{setup.input, 2};
        setup.Give(NpadIdType::Player2, second);
    }

    const auto id = first->Id();
    SDL_Event event{};
    event.jdevice.type = SDL_EVENT_JOYSTICK_ADDED;
    event.jdevice.which = id;
    REQUIRE(SDL_PushEvent(&event));
    setup.input.PumpEvents();
    CHECK(setup.Labels().size() == 1);
    VirtualPad second{setup.input, 2};
    CHECK(second.Port() == 1);
    setup.CheckEachPadDrivesItsPlayer(*first, second);

    first.reset();
    CHECK(SDL_GetJoystickFromID(id) == nullptr);
    CHECK(setup.Labels().size() == 1);
}

TEST_CASE("Saved players find their controllers after a restart", "[input_common]") {
    Setup setup;
    {
        VirtualPad first{setup.input, 1};
        VirtualPad second{setup.input, 2};
        setup.Give(NpadIdType::Player1, first);
        setup.Give(NpadIdType::Player2, second);
    }
    setup.system.HIDCore().UnloadInputDevices();
    setup.input.Shutdown();
    setup.input.Initialize();
    setup.system.HIDCore().ReloadInputDevices();
    VirtualPad first{setup.input, 1};
    VirtualPad second{setup.input, 2};
    setup.CheckEachPadDrivesItsPlayer(first, second);
}

TEST_CASE("Controllers that share a name are listed under different numbers", "[input_common]") {
    Setup setup;
    VirtualPad first{setup.input, 1};
    auto second = std::make_unique<VirtualPad>(setup.input, 2, XboxOneSNewFirmware);
    REQUIRE(first.Device().Get("guid", "") != second->Device().Get("guid", ""));
    const std::vector<std::string> both{"Xbox One Controller 0", "Xbox One Controller 1"};
    CHECK(setup.Labels() == both);
    CHECK(first.Port() == 0);
    CHECK(second->Port() == 0);

    second.reset();
    VirtualPad third{setup.input, 2};
    CHECK(third.Port() == 1);
    second = std::make_unique<VirtualPad>(setup.input, 3, XboxOneSNewFirmware);
    CHECK(second->Port() == 0);
    CHECK(setup.Labels() == std::vector<std::string>{"Xbox One Controller 0",
                                                     "Xbox One Controller 1",
                                                     "Xbox One Controller 2"});
}

TEST_CASE("Joysticks without a name are listed under different numbers", "[input_common]") {
    Setup setup;
    VirtualPad first{setup.input, "", XboxOneS, SDL_JOYSTICK_TYPE_UNKNOWN};
    VirtualPad second{setup.input, "", XboxOneS, SDL_JOYSTICK_TYPE_UNKNOWN};
    const auto labels = setup.Labels();
    REQUIRE(labels.size() == 2);
    CHECK(labels[0] != labels[1]);
}

TEST_CASE("Player 1 does not take the controller of Player 2", "[input_common]") {
    Setup setup;
    auto first = std::make_unique<VirtualPad>(setup.input, 1);
    VirtualPad second{setup.input, 2};
    setup.Give(NpadIdType::Player1, *first);
    setup.Give(NpadIdType::Player2, second);
    setup.AutoAssign();

    first.reset();
    setup.AutoAssign();
    second.HoldA(true);
    CHECK_FALSE(setup.HoldsA(NpadIdType::Player1));
    second.HoldA(false);

    first = std::make_unique<VirtualPad>(setup.input, 1);
    setup.AutoAssign();
    setup.CheckEachPadDrivesItsPlayer(*first, second);
}

TEST_CASE("Player 1 does not take the controller that holds Player 2's sticks", "[input_common]") {
    Setup setup;
    auto first = std::make_unique<VirtualPad>(setup.input, 1);
    VirtualPad second{setup.input, 2};
    setup.Give(NpadIdType::Player1, *first);
    setup.Give(NpadIdType::Player2, second);
    setup.players[1].buttons.fill(InputCommon::GenerateKeyboardParam(0));
    first.reset();
    setup.AutoAssign();
    second.HoldA(true);
    CHECK_FALSE(setup.HoldsA(NpadIdType::Player1));
}

TEST_CASE("Player 1 takes the only controller when nobody uses it", "[input_common]") {
    Setup setup;
    auto first = std::make_unique<VirtualPad>(setup.input, 1);
    VirtualPad second{setup.input, 2};
    setup.Give(NpadIdType::Player1, *first);
    setup.Give(NpadIdType::Player2, second);
    first.reset();
    setup.AutoAssign();

    setup.players[1].connected = false;
    setup.AutoAssign();
    second.HoldA(true);
    CHECK(setup.HoldsA(NpadIdType::Player1));
}

TEST_CASE("Player 1 keeps its saved controller and profile across a dropout",
          "[input_common]") {
    Setup setup;
    auto first = std::make_unique<VirtualPad>(setup.input, 1);
    VirtualPad second{setup.input, 2};
    setup.Give(NpadIdType::Player1, *first);
    setup.players[0].profile_name = "Player one profile";
    setup.players[1].connected = true;
    setup.players[1].buttons.fill(InputCommon::GenerateKeyboardParam(0));
    const auto saved_p1 = setup.Saved(NpadIdType::Player1);
    const auto saved_p2 = setup.Saved(NpadIdType::Player2);
    const std::vector<std::string> both{"Xbox One Controller 0", "Xbox One Controller 1"};
    CHECK(setup.Labels() == both);

    first.reset();
    CHECK(setup.Labels() == std::vector<std::string>{"Xbox One Controller 1"});
    setup.AutoAssign();
    second.HoldA(true);
    CHECK(setup.HoldsA(NpadIdType::Player1));
    second.HoldA(false);
    setup.CheckSavedUnchanged(NpadIdType::Player1, saved_p1);
    setup.CheckSavedUnchanged(NpadIdType::Player2, saved_p2);

    first = std::make_unique<VirtualPad>(setup.input, 1);
    CHECK(setup.Labels() == both);
    setup.AutoAssign();
    first->HoldA(true);
    CHECK(setup.HoldsA(NpadIdType::Player1));
    first->HoldA(false);
    second.HoldA(true);
    CHECK_FALSE(setup.HoldsA(NpadIdType::Player1));
    CHECK_FALSE(setup.HoldsA(NpadIdType::Player2));
    second.HoldA(false);
    CHECK(setup.LiveUsesPad(NpadIdType::Player1, *first));
    CHECK_FALSE(setup.LiveUsesPad(NpadIdType::Player1, second));
    setup.CheckSavedUnchanged(NpadIdType::Player1, saved_p1);
    setup.CheckSavedUnchanged(NpadIdType::Player2, saved_p2);
}

TEST_CASE("Opening controls during a temporary replacement keeps the saved mapping",
          "[input_common]") {
    Setup setup;
    auto first = std::make_unique<VirtualPad>(setup.input, 1);
    VirtualPad second{setup.input, 2, XboxOneSNewFirmware};
    setup.Give(NpadIdType::Player1, *first);
    setup.players[1].connected = false;
    const auto saved_p1 = setup.Saved(NpadIdType::Player1);
    auto* const controller =
        setup.system.HIDCore().GetEmulatedController(NpadIdType::Player1);

    first.reset();
    setup.AutoAssign();
    second.HoldA(true);
    second.HoldLeftStick(true);
    CHECK(setup.HoldsA(NpadIdType::Player1));
    CHECK(controller->GetSticks().left.x > 0);
    CHECK(setup.LiveUsesPad(NpadIdType::Player1, second));

    // What the controls page does before it shows the saved bindings.
    controller->SaveCurrentConfig();
    setup.CheckSavedUnchanged(NpadIdType::Player1, saved_p1);
    controller->EnableConfiguration();
    controller->ReloadFromSettings();
    CHECK_FALSE(setup.HoldsA(NpadIdType::Player1));
    CHECK(controller->GetSticks().left.x == 0);
    controller->DisableConfiguration();
    controller->RestoreConfig();
    setup.CheckSavedUnchanged(NpadIdType::Player1, saved_p1);
    second.HoldA(false);
    second.HoldLeftStick(false);

    setup.AutoAssign();
    second.HoldA(true);
    CHECK(setup.HoldsA(NpadIdType::Player1));
    second.HoldA(false);
    first = std::make_unique<VirtualPad>(setup.input, 1);
    setup.AutoAssign();
    first->HoldA(true);
    CHECK(setup.HoldsA(NpadIdType::Player1));
    first->HoldA(false);
    setup.CheckSavedUnchanged(NpadIdType::Player1, saved_p1);
}

TEST_CASE("Editing one button of a temporary controller saves that whole controller",
          "[input_common]") {
    Setup setup;
    auto first = std::make_unique<VirtualPad>(setup.input, 1);
    VirtualPad second{setup.input, 2, XboxOneSNewFirmware};
    setup.Give(NpadIdType::Player1, *first);
    setup.players[1].connected = false;
    first.reset();
    setup.AutoAssign();

    auto* const controller = setup.system.HIDCore().GetEmulatedController(NpadIdType::Player1);
    controller->EnableConfiguration();
    controller->SetButtonParam(Settings::NativeButton::B,
                               controller->GetButtonParam(Settings::NativeButton::X));
    controller->DisableConfiguration();
    controller->SaveCurrentConfig();
    controller->ReloadFromSettings();

    setup.AutoAssign();
    second.HoldA(true);
    CHECK(setup.HoldsA(NpadIdType::Player1));
    second.HoldA(false);
    second.HoldLeftStick(true);
    CHECK(controller->GetSticks().left.x > 0);
    second.HoldLeftStick(false);
}

TEST_CASE("The only controller is saved when the mapping names none", "[input_common]") {
    Setup setup;
    VirtualPad pad{setup.input, 1};
    setup.players[1].connected = false;
    setup.players[0].buttons.fill("engine:any");
    setup.AutoAssign();
    pad.HoldA(true);
    CHECK(setup.HoldsA(NpadIdType::Player1));
    pad.HoldA(false);
    auto* const controller = setup.system.HIDCore().GetEmulatedController(NpadIdType::Player1);
    CHECK_FALSE(controller->HasTemporaryInputParams());
    const Common::ParamPackage saved{
        setup.Saved(NpadIdType::Player1).buttons[Settings::NativeButton::A]};
    CHECK(saved.Get("guid", "") == pad.Device().Get("guid", ""));
}

TEST_CASE("A controller named only by a stick comes back when it reconnects", "[input_common]") {
    Setup setup;
    auto first = std::make_unique<VirtualPad>(setup.input, 1);
    const VirtualPad second{setup.input, 2};
    setup.Give(NpadIdType::Player1, *first);
    setup.players[1].connected = false;
    setup.players[0].buttons.fill("engine:any");
    Common::ParamPackage inverted{setup.players[0].analogs[0]};
    inverted.Set("invert_x", "-");
    setup.players[0].analogs[0] = inverted.Serialize();
    const auto saved_p1 = setup.Saved(NpadIdType::Player1);

    first.reset();
    setup.AutoAssign();
    CHECK(setup.LiveUsesPad(NpadIdType::Player1, second));
    setup.CheckSavedUnchanged(NpadIdType::Player1, saved_p1);

    first = std::make_unique<VirtualPad>(setup.input, 1);
    for (int scan = 0; scan < 2; ++scan) {
        setup.AutoAssign();
        CHECK(setup.LiveUsesPad(NpadIdType::Player1, *first));
        CHECK_FALSE(setup.LiveUsesPad(NpadIdType::Player1, second));
        first->HoldA(true);
        CHECK(setup.HoldsA(NpadIdType::Player1));
        first->HoldA(false);
        first->HoldLeftStick(true);
        CHECK(setup.system.HIDCore()
                  .GetEmulatedController(NpadIdType::Player1)
                  ->GetSticks()
                  .left.x < 0);
        first->HoldLeftStick(false);
        setup.CheckSavedUnchanged(NpadIdType::Player1, saved_p1);
    }
}

TEST_CASE("A valid manual controller is not replaced by a second connected pad",
          "[input_common]") {
    Setup setup;
    VirtualPad first{setup.input, 1};
    VirtualPad second{setup.input, 2};
    setup.Give(NpadIdType::Player1, first);
    setup.players[1].connected = false;
    const auto saved_p1 = setup.Saved(NpadIdType::Player1);
    setup.AutoAssign();
    first.HoldA(true);
    CHECK(setup.HoldsA(NpadIdType::Player1));
    first.HoldA(false);
    second.HoldA(true);
    CHECK_FALSE(setup.HoldsA(NpadIdType::Player1));
    second.HoldA(false);
    CHECK(setup.LiveUsesPad(NpadIdType::Player1, first));
    CHECK_FALSE(setup.LiveUsesPad(NpadIdType::Player1, second));
    setup.CheckSavedUnchanged(NpadIdType::Player1, saved_p1);
}

TEST_CASE("A keyboard assignment stays when the only controller connects", "[input_common]") {
    Setup setup;
    VirtualPad first{setup.input, 1};
    setup.players[0].buttons.fill(InputCommon::GenerateKeyboardParam(0));
    setup.players[1].connected = false;
    const auto saved_p1 = setup.Saved(NpadIdType::Player1);
    setup.AutoAssign();
    first.HoldA(true);
    CHECK_FALSE(setup.HoldsA(NpadIdType::Player1));
    first.HoldA(false);
    setup.CheckSavedUnchanged(NpadIdType::Player1, saved_p1);
}

TEST_CASE("A temporary replacement keeps a keyboard stick", "[input_common]") {
    Setup setup;
    auto first = std::make_unique<VirtualPad>(setup.input, 1);
    VirtualPad second{setup.input, 2};
    setup.Give(NpadIdType::Player1, *first);
    setup.players[1].connected = false;
    const auto keyboard_stick = Common::ParamPackage{InputCommon::GenerateAnalogParamFromKeys(
        26, 22, 4, 7, 225, 0.5f)};
    setup.players[0].analogs[0] = keyboard_stick.Serialize();
    setup.system.HIDCore()
        .GetEmulatedController(NpadIdType::Player1)
        ->SetStickParam(0, keyboard_stick);
    const auto saved_p1 = setup.Saved(NpadIdType::Player1);

    first.reset();
    setup.AutoAssign();
    second.HoldA(true);
    CHECK(setup.HoldsA(NpadIdType::Player1));
    second.HoldA(false);
    const auto live_stick =
        setup.system.HIDCore()
            .GetEmulatedController(NpadIdType::Player1)
            ->GetStickParam(0);
    CHECK(live_stick.Get("engine", "") == "analog_from_button");
    CHECK(live_stick.Get("up", "") == keyboard_stick.Get("up", ""));
    setup.CheckSavedUnchanged(NpadIdType::Player1, saved_p1);
}

TEST_CASE("Player 1 does not take Player 2's alt-only controller", "[input_common]") {
    Setup setup;
    auto first = std::make_unique<VirtualPad>(setup.input, 1);
    VirtualPad second{setup.input, 2};
    setup.Give(NpadIdType::Player1, *first);
    auto* const p2 = setup.system.HIDCore().GetEmulatedController(NpadIdType::Player2);
    p2->SetNpadStyleIndex(Core::HID::NpadStyleIndex::Fullkey);
    p2->Connect();
    for (const auto& [index, param] : setup.input.GetButtonMappingForDevice(second.Device())) {
        Common::ParamPackage binding{InputCommon::GenerateKeyboardParam(0)};
        binding.Set("alt", param.Serialize());
        setup.players[1].buttons[static_cast<std::size_t>(index)] = binding.Serialize();
        p2->SetButtonParam(static_cast<std::size_t>(index), binding);
    }
    p2->SaveCurrentConfig();
    const auto saved_p1 = setup.Saved(NpadIdType::Player1);
    const auto saved_p2 = setup.Saved(NpadIdType::Player2);

    second.HoldA(true);
    CHECK(setup.HoldsA(NpadIdType::Player2));
    CHECK_FALSE(setup.HoldsA(NpadIdType::Player1));
    second.HoldA(false);

    first.reset();
    setup.AutoAssign();
    second.HoldA(true);
    CHECK_FALSE(setup.HoldsA(NpadIdType::Player1));
    CHECK(setup.HoldsA(NpadIdType::Player2));
    second.HoldA(false);
    setup.CheckSavedUnchanged(NpadIdType::Player1, saved_p1);
    setup.CheckSavedUnchanged(NpadIdType::Player2, saved_p2);
}

TEST_CASE("Restoring a different controller releases held inputs", "[input_common]") {
    Setup setup;
    auto first = std::make_unique<VirtualPad>(setup.input, 1);
    VirtualPad second{setup.input, 2, XboxOneSNewFirmware};
    REQUIRE(first->Device().Get("guid", "") != second.Device().Get("guid", ""));
    setup.Give(NpadIdType::Player1, *first);
    setup.players[1].connected = false;
    const auto saved_p1 = setup.Saved(NpadIdType::Player1);

    first.reset();
    setup.AutoAssign();
    second.HoldA(true);
    second.HoldLeftStick(true);
    auto* const controller =
        setup.system.HIDCore().GetEmulatedController(NpadIdType::Player1);
    CHECK(setup.HoldsA(NpadIdType::Player1));
    CHECK(controller->GetSticks().left.x > 0);

    first = std::make_unique<VirtualPad>(setup.input, 1);
    setup.AutoAssign();
    CHECK_FALSE(setup.HoldsA(NpadIdType::Player1));
    CHECK(controller->GetSticks().left.x == 0);
    second.HoldA(false);
    second.HoldLeftStick(false);
    CHECK_FALSE(setup.HoldsA(NpadIdType::Player1));
    CHECK(controller->GetSticks().left.x == 0);
    setup.CheckSavedUnchanged(NpadIdType::Player1, saved_p1);
}

TEST_CASE("A temporary replacement is released when the replacement disconnects",
          "[input_common]") {
    Setup setup;
    auto first = std::make_unique<VirtualPad>(setup.input, 1);
    auto second = std::make_unique<VirtualPad>(setup.input, 2);
    setup.Give(NpadIdType::Player1, *first);
    setup.players[1].connected = false;
    const auto saved_p1 = setup.Saved(NpadIdType::Player1);
    const auto second_device = second->Device();

    first.reset();
    setup.AutoAssign();
    CHECK(setup.LiveUsesDevice(NpadIdType::Player1, second_device));
    second.reset();
    setup.AutoAssign();
    CHECK_FALSE(setup.LiveUsesDevice(NpadIdType::Player1, second_device));
    setup.CheckSavedUnchanged(NpadIdType::Player1, saved_p1);

    first = std::make_unique<VirtualPad>(setup.input, 1);
    setup.AutoAssign();
    first->HoldA(true);
    CHECK(setup.HoldsA(NpadIdType::Player1));
    first->HoldA(false);
    setup.CheckSavedUnchanged(NpadIdType::Player1, saved_p1);
}

TEST_CASE("Handheld keeps its saved controller and profile across a dropout",
          "[input_common]") {
    Setup setup;
    setup.players[0].connected = false;
    auto first = std::make_unique<VirtualPad>(setup.input, 1);
    VirtualPad second{setup.input, 2};
    setup.Give(NpadIdType::Handheld, *first);
    setup.players[8].profile_name = "Handheld profile";
    setup.players[1].connected = false;
    const auto saved = setup.Saved(NpadIdType::Handheld);

    first.reset();
    setup.AutoAssign();
    second.HoldA(true);
    CHECK(setup.HoldsA(NpadIdType::Handheld));
    second.HoldA(false);
    setup.CheckSavedUnchanged(NpadIdType::Handheld, saved);

    first = std::make_unique<VirtualPad>(setup.input, 1);
    setup.AutoAssign();
    first->HoldA(true);
    CHECK(setup.HoldsA(NpadIdType::Handheld));
    first->HoldA(false);
    second.HoldA(true);
    CHECK_FALSE(setup.HoldsA(NpadIdType::Handheld));
    second.HoldA(false);
    setup.CheckSavedUnchanged(NpadIdType::Handheld, saved);
}
