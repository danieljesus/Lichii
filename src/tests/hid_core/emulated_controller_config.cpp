// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "common/input.h"
#include "common/param_package.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "hid_core/frontend/emulated_controller.h"

namespace {

using Core::HID::EmulatedController;
using Core::HID::NpadIdType;

constexpr auto LStick = Settings::NativeAnalog::LStick;
constexpr char SavedStick[] =
    "engine:sdl,port:0,guid:030000005e0400008e02000010010000,axis_x:0,axis_y:1,deadzone:0.150000";

float Deadzone(const EmulatedController& controller) {
    return controller.GetStickParam(LStick).Get("deadzone", -1.0f);
}

void SetDeadzone(EmulatedController& controller, float deadzone) {
    auto param = controller.GetStickParam(LStick);
    param.Set("deadzone", deadzone);
    controller.SetStickParam(LStick, param);
}

struct SavedPlayer {
    SavedPlayer() : saved{Settings::values.players.GetValue()[0]} {
        auto& player = Settings::values.players.GetValue()[0];
        player.connected = true;
        player.controller_type = Settings::ControllerType::ProController;
        player.analogs[LStick] = SavedStick;
    }
    ~SavedPlayer() {
        Settings::values.players.GetValue()[0] = saved;
    }
    Settings::PlayerInput saved;
};

} // namespace

TEST_CASE("Cancelled controller edits revert to the saved deadzone", "[hid][emulated_controller]") {
    const SavedPlayer player;
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();

    controller.SaveCurrentConfig();
    controller.EnableConfiguration();
    SetDeadzone(controller, 0.0f);
    REQUIRE(Deadzone(controller) == 0.0f);

    controller.RestoreConfig();
    controller.DisableConfiguration();

    REQUIRE(Deadzone(controller) == 0.15f);
    const auto& saved = Settings::values.players.GetValue()[0].analogs[LStick];
    REQUIRE(Common::ParamPackage{saved}.Get("deadzone", -1.0f) == 0.15f);
}

TEST_CASE("An applied 0% deadzone is saved and reloaded", "[hid][emulated_controller]") {
    const SavedPlayer player;
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();

    controller.SaveCurrentConfig();
    controller.EnableConfiguration();
    SetDeadzone(controller, 0.0f);
    controller.DisableConfiguration();
    controller.SaveCurrentConfig();

    const auto& saved = Settings::values.players.GetValue()[0].analogs[LStick];
    REQUIRE(Common::ParamPackage{saved}.Get("deadzone", 0.15f) == 0.0f);

    EmulatedController restarted(NpadIdType::Player1);
    restarted.ReloadFromSettings();
    REQUIRE(Deadzone(restarted) == 0.0f);
}

TEST_CASE("A press from a binding that is being replaced does not stay held",
          "[hid][emulated_controller]") {
    // Stands in for an input thread that delivers a press just before its device goes away.
    class LatePress final : public Common::Input::InputDevice {
    public:
        ~LatePress() override {
            TriggerOnChange({.type = Common::Input::InputType::Button,
                             .button_status = {.value = true}});
        }
    };
    class Factory final : public Common::Input::Factory<Common::Input::InputDevice> {
        std::unique_ptr<Common::Input::InputDevice> Create(const Common::ParamPackage&) override {
            return std::make_unique<LatePress>();
        }
    };
    Common::Input::RegisterInputFactory("late_press", std::make_shared<Factory>());
    SCOPE_EXIT {
        Common::Input::UnregisterInputFactory("late_press");
    };
    constexpr auto A = Settings::NativeButton::A;
    const auto old_binding = "engine:late_press,guid:00000000000000000000000000000001";
    const SavedPlayer player;
    auto& saved = Settings::values.players.GetValue()[0];
    saved.buttons[A] = old_binding;
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();
    REQUIRE(controller.GetButtonParam(A).Get("engine", "") == "late_press");

    const Common::ParamPackage next{"engine:none,guid:00000000000000000000000000000002"};
    SECTION("for a temporary controller") {
        Core::HID::ButtonParams buttons;
        buttons[A] = next;
        controller.SetTemporaryInputParams(buttons, {}, {});
    }
    SECTION("by the saved controller") {
        saved.buttons[A] = next.Serialize();
        controller.RestoreSavedInputParams();
    }
    SECTION("by a settings reload") {
        saved.buttons[A] = next.Serialize();
        controller.ReloadFromSettings();
    }
    SECTION("by an edit") {
        controller.SetButtonParam(A, next);
    }
    CHECK_FALSE(controller.GetButtonsValues()[A].value);
    CHECK(controller.GetNpadButtons().a == 0);
}
