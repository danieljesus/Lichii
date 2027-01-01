// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <mutex>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/kernel_helpers.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_util.h"
#include "hid_core/resources/applet_resource.h"
#include "hid_core/resources/npad/npad.h"
#include "hid_core/resources/shared_memory_format.h"
#include "hid_core/resources/six_axis/six_axis.h"
#include "input_common/input_engine.h"
#include "input_common/input_poller.h"
#include "tests/core/system_test_context.h"

TEST_CASE("Newly added Joy-Cons replace the previous Npad assignment mode", "[hid][npad]") {
    using namespace Service::HID;
    using Core::HID::NpadIdType;
    using Core::HID::NpadStyleIndex;
    using Core::HID::NpadStyleSet;

    ScopedSystemTestContext environment;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    constexpr u64 aruid = 1;
    constexpr auto player = NpadIdType::Player1;
    Service::KernelHelpers::ServiceContext service_context{system, "npad-test"};
    auto applet_resource = std::make_shared<AppletResource>(system);
    std::recursive_mutex shared_mutex;
    NPad npad{system.HIDCore(), service_context};
    npad.SetNpadExternals(applet_resource, &shared_mutex, std::make_shared<HandheldConfig>(),
                          nullptr, nullptr, nullptr);
    REQUIRE(applet_resource->RegisterAppletResourceUserId(aruid, true).IsSuccess());
    REQUIRE(applet_resource->CreateAppletResource(aruid).IsSuccess());
    REQUIRE(npad.RegisterAppletResourceUserId(aruid).IsSuccess());
    REQUIRE(npad.ActivateNpadResource(aruid).IsSuccess());
    REQUIRE(npad.Activate(aruid).IsSuccess());
    REQUIRE(npad.SetSupportedNpadStyleSet(
                    kernel, aruid,
                    NpadStyleSet::JoyDual | NpadStyleSet::JoyLeft | NpadStyleSet::JoyRight)
                .IsSuccess());

    SharedMemoryFormat* shared_memory{};
    REQUIRE(applet_resource->GetSharedMemoryFormat(&shared_memory, aruid).IsSuccess());
    REQUIRE(shared_memory != nullptr);
    auto& state = shared_memory->npad.npad_entry[NpadIdTypeToIndex(player)].internal_state;
    const auto add_controller = [&](NpadStyleIndex style, NpadStyleSet style_tag,
                                    NpadJoyAssignmentMode mode) {
        CAPTURE(style);
        npad.AddNewControllerAt(kernel, aruid, style, player);
        REQUIRE(state.style_tag.raw == style_tag);
        CHECK(state.assignment_mode == mode);
    };

    state.assignment_mode = NpadJoyAssignmentMode::Single;
    add_controller(NpadStyleIndex::JoyconDual, NpadStyleSet::JoyDual, NpadJoyAssignmentMode::Dual);
    add_controller(NpadStyleIndex::JoyconLeft, NpadStyleSet::JoyLeft, NpadJoyAssignmentMode::Single);
    add_controller(NpadStyleIndex::JoyconDual, NpadStyleSet::JoyDual, NpadJoyAssignmentMode::Dual);
    add_controller(NpadStyleIndex::JoyconRight, NpadStyleSet::JoyRight, NpadJoyAssignmentMode::Single);
}

TEST_CASE("An applet's supported styles don't outlive it for the application", "[hid][npad]") {
    using namespace Service::HID;
    using Core::HID::NpadIdType;
    using Core::HID::NpadStyleIndex;
    using Core::HID::NpadStyleSet;

    ScopedSystemTestContext environment;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    constexpr u64 application = 1;
    constexpr u64 applet = 2;
    constexpr auto player = NpadIdType::Player1;
    Service::KernelHelpers::ServiceContext service_context{system, "npad-test"};
    auto applet_resource = std::make_shared<AppletResource>(system);
    std::recursive_mutex shared_mutex;
    NPad npad{system.HIDCore(), service_context};
    npad.SetNpadExternals(applet_resource, &shared_mutex, std::make_shared<HandheldConfig>(),
                          nullptr, nullptr, nullptr);
    REQUIRE(npad.Activate().IsSuccess());
    for (const u64 aruid : {application, applet}) {
        REQUIRE(applet_resource->RegisterAppletResourceUserId(aruid, true).IsSuccess());
        REQUIRE(applet_resource->CreateAppletResource(aruid).IsSuccess());
        REQUIRE(npad.RegisterAppletResourceUserId(aruid).IsSuccess());
        REQUIRE(npad.ActivateNpadResource(aruid).IsSuccess());
        REQUIRE(npad.Activate(aruid).IsSuccess());
        applet_resource->EnablePadInput(aruid, true);
    }

    SharedMemoryFormat* shared_memory{};
    REQUIRE(applet_resource->GetSharedMemoryFormat(&shared_memory, application).IsSuccess());
    REQUIRE(shared_memory != nullptr);
    auto& state = shared_memory->npad.npad_entry[NpadIdTypeToIndex(player)].internal_state;

    auto* controller = system.HIDCore().GetEmulatedController(player);
    controller->EnableConfiguration();
    controller->SetNpadStyleIndex(NpadStyleIndex::Fullkey);
    controller->Connect(true);
    controller->DisableConfiguration();
    REQUIRE(controller->IsConnected());

    REQUIRE(npad.SetSupportedNpadStyleSet(kernel, application, NpadStyleSet::JoyDual).IsSuccess());
    REQUIRE(controller->GetNpadStyleIndex() == NpadStyleIndex::JoyconDual);
    REQUIRE(state.style_tag.raw == NpadStyleSet::JoyDual);

    REQUIRE(npad.SetSupportedNpadStyleSet(kernel, applet,
                                          NpadStyleSet::Fullkey | NpadStyleSet::Handheld |
                                              NpadStyleSet::JoyDual)
                .IsSuccess());
    applet_resource->UnregisterAppletResourceUserId(applet);
    npad.UnregisterAppletResourceUserId(applet);
    npad.ReleaseSupportedNpadStyleSet(applet);

    CHECK(controller->IsConnected());
    CHECK(controller->GetNpadStyleIndex() == NpadStyleIndex::JoyconDual);
    CHECK(state.style_tag.raw == NpadStyleSet::JoyDual);
}

TEST_CASE("Newly added Joy-Cons populate their side's battery level", "[hid][npad]") {
    using namespace Service::HID;
    using Core::HID::NpadBatteryLevel;
    using Core::HID::NpadIdType;
    using Core::HID::NpadStyleIndex;
    using Core::HID::NpadStyleSet;

    ScopedSystemTestContext environment;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    constexpr u64 aruid = 1;
    constexpr auto player = NpadIdType::Player1;
    Service::KernelHelpers::ServiceContext service_context{system, "npad-test"};
    auto applet_resource = std::make_shared<AppletResource>(system);
    std::recursive_mutex shared_mutex;
    NPad npad{system.HIDCore(), service_context};
    npad.SetNpadExternals(applet_resource, &shared_mutex, std::make_shared<HandheldConfig>(),
                          nullptr, nullptr, nullptr);
    REQUIRE(applet_resource->RegisterAppletResourceUserId(aruid, true).IsSuccess());
    REQUIRE(applet_resource->CreateAppletResource(aruid).IsSuccess());
    REQUIRE(npad.RegisterAppletResourceUserId(aruid).IsSuccess());
    REQUIRE(npad.ActivateNpadResource(aruid).IsSuccess());
    REQUIRE(npad.Activate(aruid).IsSuccess());
    REQUIRE(npad.SetSupportedNpadStyleSet(
                    kernel, aruid,
                    NpadStyleSet::JoyDual | NpadStyleSet::JoyLeft | NpadStyleSet::JoyRight)
                .IsSuccess());

    SharedMemoryFormat* shared_memory{};
    REQUIRE(applet_resource->GetSharedMemoryFormat(&shared_memory, aruid).IsSuccess());
    REQUIRE(shared_memory != nullptr);
    const auto& state = shared_memory->npad.npad_entry[NpadIdTypeToIndex(player)].internal_state;

    npad.AddNewControllerAt(kernel, aruid, NpadStyleIndex::JoyconLeft, player);
    REQUIRE(state.style_tag.raw == NpadStyleSet::JoyLeft);
    CHECK(state.battery_level_left == NpadBatteryLevel::Full);
    CHECK(state.battery_level_dual == NpadBatteryLevel::Empty);
    CHECK(state.battery_level_right == NpadBatteryLevel::Empty);

    npad.AddNewControllerAt(kernel, aruid, NpadStyleIndex::JoyconRight, player);
    REQUIRE(state.style_tag.raw == NpadStyleSet::JoyRight);
    CHECK(state.battery_level_right == NpadBatteryLevel::Full);
    CHECK(state.battery_level_dual == NpadBatteryLevel::Empty);
    CHECK(state.battery_level_left == NpadBatteryLevel::Empty);

    npad.AddNewControllerAt(kernel, aruid, NpadStyleIndex::JoyconDual, player);
    REQUIRE(state.style_tag.raw == NpadStyleSet::JoyDual);
    CHECK(state.battery_level_dual == NpadBatteryLevel::Full);
    CHECK(state.battery_level_left == NpadBatteryLevel::Full);
    CHECK(state.battery_level_right == NpadBatteryLevel::Full);
}

TEST_CASE("A split Joy-Con pair keeps both hands' input", "[hid][npad][joycon_split]") {
    using namespace Service::HID;
    using Common::Input::BatteryLevel;
    using Core::HID::NpadBatteryLevel;
    using Core::HID::NpadIdType;
    using Core::HID::NpadStyleSet;
    struct Pair final : InputCommon::InputEngine {
        Pair() : InputEngine{"joycon"} {}
        using InputEngine::SetAxis;
        using InputEngine::SetBattery;
        using InputEngine::SetButton;
        using InputEngine::SetMotion;
    };

    ScopedSystemTestContext environment;
    auto pair = std::make_shared<Pair>();
    Common::Input::RegisterInputFactory("joycon",
                                        std::make_shared<InputCommon::InputFactory>(pair));
    auto& players = Settings::values.players.GetValue();
    const auto saved = players;
    const bool motion_enabled = Settings::values.motion_enabled.GetValue();
    SCOPE_EXIT {
        players = saved;
        Settings::values.motion_enabled = motion_enabled;
        Common::Input::UnregisterInputFactory("joycon");
    };
    Settings::values.motion_enabled = true;
    players[0] = {};
    players[0].connected = true;
    players[0].controller_type = Settings::ControllerType::DualJoyconDetached;
    players[0].buttons[Settings::NativeButton::DRight] = "engine:joycon,port:0,pad:1,button:0";
    players[0].buttons[Settings::NativeButton::A] = "engine:joycon,port:0,pad:2,button:1";
    players[0].analogs[Settings::NativeAnalog::RStick] =
        "engine:joycon,port:0,pad:2,axis_x:0,axis_y:1";
    players[0].motions[0] = "engine:joycon,port:0,pad:1,motion:0";
    players[0].motions[1] = "engine:joycon,port:0,pad:2,motion:1";
    players[1] = {};
    players[1].connected = false;
    players[1].controller_type = Settings::ControllerType::RightJoycon;
    players[1].buttons[Settings::NativeButton::SLRight] = "engine:joycon,port:0,pad:2,button:2";
    players[1].buttons[Settings::NativeButton::SRRight] = "engine:joycon,port:0,pad:2,button:3";
    players[2] = {};

    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };
    constexpr u64 aruid = 1;
    constexpr auto p1 = NpadIdType::Player1;
    constexpr auto p2 = NpadIdType::Player2;
    auto& hid = system.HIDCore();
    hid.GetEmulatedController(p1)->ReloadFromSettings();
    hid.GetEmulatedController(p2)->ReloadFromSettings();
    Service::KernelHelpers::ServiceContext context{system, "split-test"};
    auto applets = std::make_shared<AppletResource>(system);
    std::recursive_mutex mutex;
    auto npad = std::make_shared<NPad>(hid, context);
    npad->SetNpadExternals(applets, &mutex, std::make_shared<HandheldConfig>(), nullptr, nullptr,
                           nullptr);
    REQUIRE(applets->RegisterAppletResourceUserId(aruid, true).IsSuccess());
    REQUIRE(applets->CreateAppletResource(aruid).IsSuccess());
    REQUIRE(npad->RegisterAppletResourceUserId(aruid).IsSuccess());
    REQUIRE(npad->ActivateNpadResource(aruid).IsSuccess());
    REQUIRE(npad->Activate().IsSuccess());
    REQUIRE(npad->Activate(aruid).IsSuccess());
    applets->EnablePadInput(aruid, true);
    SixAxis motion{hid, npad};
    motion.SetAppletResource(applets, &mutex);
    REQUIRE(motion.Activate().IsSuccess());
    SharedMemoryFormat* shared{};
    REQUIRE(applets->GetSharedMemoryFormat(&shared, aruid).IsSuccess());
    const auto& first = shared->npad.npad_entry[0].internal_state;
    const auto& second = shared->npad.npad_entry[1].internal_state;
    const auto sample = [&] {
        npad->OnUpdate(kernel);
        motion.OnUpdate(system.CoreTiming());
    };
    constexpr auto lobby = NpadStyleSet::Handheld | NpadStyleSet::JoyDual;
    constexpr auto singles = NpadStyleSet::JoyLeft | NpadStyleSet::JoyRight;
    REQUIRE(npad->SetSupportedNpadStyleSet(kernel, aruid, lobby).IsSuccess());
    REQUIRE(npad->SetNpadJoyHoldType(aruid, NpadJoyHoldType::Horizontal).IsSuccess());
    using Core::HID::GyroscopeZeroDriftMode;
    using Core::HID::NpadStyleIndex;
    const Core::HID::SixAxisSensorHandle dual_right{.npad_type = NpadStyleIndex::JoyconDual,
                                                    .npad_id = static_cast<u8>(p1),
                                                    .device_index = Core::HID::DeviceIndex::Right};
    REQUIRE(
        motion.SetGyroscopeZeroDriftMode(dual_right, GyroscopeZeroDriftMode::Standard).IsSuccess());
    const PadIdentifier left{.pad = 1};
    const PadIdentifier right{.pad = 2};
    pair->SetBattery(left, BatteryLevel::Low);
    pair->SetBattery(right, BatteryLevel::Medium);
    pair->SetMotion(left, 0, {.gyro_x = 0.25f, .delta_timestamp = 15000});
    pair->SetMotion(right, 1, {.gyro_x = -0.75f, .delta_timestamp = 15000});
    sample();
    REQUIRE(first.joy_dual_lifo.ReadCurrentEntry().state.connection_status.raw == 0x15);
    REQUIRE(first.battery_level_left == NpadBatteryLevel::Low);
    REQUIRE(first.battery_level_right == NpadBatteryLevel::High);
    REQUIRE(first.sixaxis_dual_left_lifo.lifo.ReadCurrentEntry().state.gyro[0] == 0.25f);
    REQUIRE(first.sixaxis_dual_right_lifo.lifo.ReadCurrentEntry().state.gyro[0] == -0.75f);

    REQUIRE(npad->SetSupportedNpadStyleSet(kernel, aruid, lobby | singles).IsSuccess());
    constexpr u64 overlay = 2;
    REQUIRE(applets->RegisterAppletResourceUserId(overlay, true).IsSuccess());
    REQUIRE(applets->CreateAppletResource(overlay).IsSuccess());
    REQUIRE(npad->RegisterAppletResourceUserId(overlay).IsSuccess());
    REQUIRE(npad->ActivateNpadResource(overlay).IsSuccess());
    REQUIRE(npad->Activate(overlay).IsSuccess());
    applets->EnablePadInput(overlay, true);
    REQUIRE(npad->SetSupportedNpadStyleSet(kernel, overlay, lobby | singles).IsSuccess());
    SharedMemoryFormat* overlay_memory{};
    REQUIRE(applets->GetSharedMemoryFormat(&overlay_memory, overlay).IsSuccess());
    const auto& overlay_second = overlay_memory->npad.npad_entry[1].internal_state;
    NpadIdType other{};
    REQUIRE(npad->SetNpadMode(kernel, aruid, other, p1, NpadJoyDeviceType::Left,
                              NpadJoyAssignmentMode::Single));
    REQUIRE(other == p2);
    pair->SetButton(left, 0, true);
    pair->SetButton(right, 1, true);
    sample();
    const auto& half = second.joy_dual_lifo.ReadCurrentEntry().state;
    REQUIRE(half.connection_status.raw == 0x11);
    CHECK(half.npad_buttons.raw == Core::HID::NpadButton::A);
    CHECK(second.battery_level_right == NpadBatteryLevel::High);
    CHECK(second.sixaxis_dual_right_lifo.lifo.ReadCurrentEntry().state.gyro[0] == -0.75f);
    CHECK(overlay_second.joy_dual_lifo.ReadCurrentEntry().state.connection_status.raw == 0x11);
    CHECK(overlay_second.joy_dual_lifo.ReadCurrentEntry().state.npad_buttons.raw ==
          Core::HID::NpadButton::A);
    CHECK(overlay_second.sixaxis_dual_left_lifo.lifo.ReadCurrentEntry()
              .state.attribute.is_connected == 0);
    CHECK(overlay_second.battery_level_left == NpadBatteryLevel::Empty);
    npad->SetNpadMode(kernel, aruid, other, p2, NpadJoyDeviceType::Left,
                      NpadJoyAssignmentMode::Single);
    REQUIRE(npad->SetSupportedNpadStyleSet(kernel, aruid, NpadStyleSet::Handheld | singles)
                .IsSuccess());
    const auto check = [&](const auto& l, const auto& r) {
        sample();
        REQUIRE(l.style_tag.raw == NpadStyleSet::JoyLeft);
        REQUIRE(r.style_tag.raw == NpadStyleSet::JoyRight);
        CHECK(l.assignment_mode == NpadJoyAssignmentMode::Single);
        CHECK(r.assignment_mode == NpadJoyAssignmentMode::Single);
        CHECK(l.joy_left_lifo.ReadCurrentEntry().state.npad_buttons.raw ==
              Core::HID::NpadButton::Right);
        CHECK(r.joy_right_lifo.ReadCurrentEntry().state.npad_buttons.raw ==
              Core::HID::NpadButton::A);
        CHECK(l.sixaxis_left_lifo.lifo.ReadCurrentEntry().state.gyro[0] == 0.25f);
        CHECK(r.sixaxis_right_lifo.lifo.ReadCurrentEntry().state.gyro[0] == -0.75f);
        CHECK(l.battery_level_left == NpadBatteryLevel::Low);
        CHECK(r.battery_level_right == NpadBatteryLevel::High);
    };
    check(first, second);
    pair->SetButton(right, 2, true);
    pair->SetButton(right, 3, true);
    sample();
    using Core::HID::NpadButton;
    CHECK(second.joy_right_lifo.ReadCurrentEntry().state.npad_buttons.raw ==
          (NpadButton::A | NpadButton::RightSL | NpadButton::RightSR));
    CHECK(first.joy_left_lifo.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::Right);
    pair->SetButton(right, 2, false);
    pair->SetButton(right, 3, false);
    check(first, second);
    SECTION("Moving a hand to a vacant seat keeps the original pair live") {
        constexpr auto p3 = NpadIdType::Player3;
        constexpr auto p4 = NpadIdType::Player4;
        const auto& third = shared->npad.npad_entry[2].internal_state;
        const auto& fourth = shared->npad.npad_entry[3].internal_state;
        const PadIdentifier independent{.port = 1, .pad = 2};
        players[3] = {};
        players[3].controller_type = Settings::ControllerType::RightJoycon;
        players[3].connected = true;
        players[3].buttons[Settings::NativeButton::B] = "engine:joycon,port:1,pad:2,button:4";
        players[3].motions[1] = "engine:joycon,port:1,pad:2,motion:1";
        hid.GetEmulatedController(p4)->ReloadFromSettings();
        pair->SetButton(independent, 4, true);
        pair->SetMotion(independent, 1, {.gyro_x = 0.625f, .delta_timestamp = 15000});
        REQUIRE_FALSE(hid.GetEmulatedController(p3)->IsConnected());
        REQUIRE(npad->SwapNpadAssignment(kernel, aruid, p1, p3).IsSuccess());
        check(third, second);
        for (int entry = 0; entry < 2; ++entry) {
            REQUIRE(npad->Activate(overlay).IsSuccess());
            REQUIRE(npad->SetSupportedNpadStyleSet(kernel, overlay, lobby | singles).IsSuccess());
            REQUIRE(npad->StartLrAssignmentMode(overlay).IsSuccess());
            pair->SetButton(right, 1, false);
            pair->SetAxis(right, 0, 0.4f);
            pair->SetMotion(right, 1, {.gyro_x = 0.5f, .delta_timestamp = 15000});
            pair->SetBattery(right, BatteryLevel::Low);
            sample();
            CHECK(first.style_tag.raw == NpadStyleSet::None);
            CHECK_FALSE(hid.GetEmulatedController(p1)->IsConnected());
            const auto& right_pad = second.joy_right_lifo.ReadCurrentEntry().state;
            CHECK(right_pad.npad_buttons.raw == NpadButton::None);
            CHECK(right_pad.r_stick.x > 0);
            CHECK(second.sixaxis_right_lifo.lifo.ReadCurrentEntry().state.gyro[0] == 0.5f);
            CHECK(second.battery_level_right == NpadBatteryLevel::Low);
            CHECK(fourth.joy_right_lifo.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::B);
            CHECK(fourth.sixaxis_right_lifo.lifo.ReadCurrentEntry().state.gyro[0] == 0.625f);
            REQUIRE(npad->StopLrAssignmentMode(overlay).IsSuccess());
            npad->ReleaseSupportedNpadStyleSet(overlay);
            pair->SetButton(right, 1, true);
            pair->SetAxis(right, 0, 0.0f);
            pair->SetMotion(right, 1, {.gyro_x = -0.75f, .delta_timestamp = 15000});
            pair->SetBattery(right, BatteryLevel::Medium);
            check(third, second);
            CHECK_FALSE(hid.GetEmulatedController(p1)->IsConnected());
        }
        REQUIRE(npad->SetSupportedNpadStyleSet(kernel, aruid, lobby | singles).IsSuccess());
        npad->SetNpadMode(kernel, aruid, other, p3, NpadJoyDeviceType::Left,
                          NpadJoyAssignmentMode::Dual);
        sample();
        CHECK(third.joy_dual_lifo.ReadCurrentEntry().state.connection_status.raw == 0x05);
        CHECK(second.sixaxis_right_lifo.lifo.ReadCurrentEntry().state.gyro[0] == -0.75f);
        npad->SetNpadMode(kernel, aruid, other, p3, NpadJoyDeviceType::Left,
                          NpadJoyAssignmentMode::Single);
        check(third, second);
        REQUIRE(npad->SwapNpadAssignment(kernel, aruid, p1, p3).IsSuccess());
        check(first, second);
        CHECK(third.style_tag.raw == NpadStyleSet::None);
        REQUIRE(npad->SwapNpadAssignment(kernel, aruid, p1, p3).IsSuccess());
        check(third, second);
        REQUIRE(npad->DisconnectNpad(kernel, aruid, p2).IsSuccess());
        REQUIRE(npad->DisconnectNpad(kernel, aruid, p3).IsSuccess());
        pair->SetButton(right, 1, false);
        pair->SetButton(right, 1, true);
        CHECK(hid.GetEmulatedController(p1)->IsConnected());
        CHECK_FALSE(hid.GetEmulatedController(p2)->IsConnected());
        CHECK_FALSE(hid.GetEmulatedController(p3)->IsConnected());
        REQUIRE(npad->DisconnectNpad(kernel, aruid, p1).IsSuccess());
        REQUIRE(npad->SetSupportedNpadStyleSet(kernel, aruid, lobby | singles).IsSuccess());
        npad->AddNewControllerAt(kernel, aruid, Core::HID::NpadStyleIndex::JoyconDual, p1);
        REQUIRE(npad->SetNpadMode(kernel, aruid, other, p1, NpadJoyDeviceType::Left,
                                  NpadJoyAssignmentMode::Single));
        REQUIRE(other == p2);
        npad->SetNpadMode(kernel, aruid, other, p2, NpadJoyDeviceType::Right,
                          NpadJoyAssignmentMode::Single);
        check(first, second);
        CHECK_FALSE(hid.GetEmulatedController(p3)->IsConnected());
        const PadIdentifier replacement{.port = 2, .pad = 2};
        players[2].controller_type = Settings::ControllerType::RightJoycon;
        players[2].connected = true;
        players[2].buttons[Settings::NativeButton::B] = "engine:joycon,port:2,pad:2,button:5";
        hid.GetEmulatedController(p3)->ReloadFromSettings();
        REQUIRE(npad->SwapNpadAssignment(kernel, aruid, p3, p4).IsSuccess());
        check(first, second);
        CHECK(third.joy_right_lifo.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::None);
        CHECK(fourth.joy_right_lifo.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::B);
        pair->SetButton(independent, 4, false);
        pair->SetButton(replacement, 5, true);
        sample();
        CHECK(third.joy_right_lifo.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::B);
        CHECK(fourth.joy_right_lifo.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::None);
        REQUIRE(npad->DisconnectNpad(kernel, aruid, p3).IsSuccess());
        REQUIRE(npad->DisconnectNpad(kernel, aruid, p4).IsSuccess());
    }
    const Core::HID::SixAxisSensorHandle left_handle{.npad_type = NpadStyleIndex::JoyconLeft,
                                                     .npad_id = static_cast<u8>(p1)};
    const Core::HID::SixAxisSensorHandle right_handle{.npad_type = NpadStyleIndex::JoyconRight,
                                                      .npad_id = static_cast<u8>(p2)};
    REQUIRE(motion.SetGyroscopeZeroDriftMode(left_handle, GyroscopeZeroDriftMode::Standard)
                .IsSuccess());
    REQUIRE(
        motion.SetGyroscopeZeroDriftMode(right_handle, GyroscopeZeroDriftMode::Tight).IsSuccess());
    pair->SetMotion(left, 0, {.gyro_x = 0.004f, .delta_timestamp = 15000});
    pair->SetMotion(right, 1, {.gyro_x = 0.004f, .delta_timestamp = 15000});
    sample();
    CHECK(first.sixaxis_left_lifo.lifo.ReadCurrentEntry().state.gyro[0] == 0.0f);
    CHECK(second.sixaxis_right_lifo.lifo.ReadCurrentEntry().state.gyro[0] > 0.003f);
    pair->SetMotion(left, 0, {.gyro_x = 0.25f, .delta_timestamp = 15000});
    pair->SetMotion(right, 1, {.gyro_x = -0.75f, .delta_timestamp = 15000});
    REQUIRE(npad->SwapNpadAssignment(kernel, aruid, p1, p2).IsSuccess());
    check(second, first);
    pair->SetBattery(left, BatteryLevel::Critical);
    pair->SetButton(left, 0, false);
    pair->SetMotion(left, 0, {.gyro_x = -0.5f, .delta_timestamp = 15000});
    sample();
    CHECK(second.battery_level_left == NpadBatteryLevel::Critical);
    CHECK(second.joy_left_lifo.ReadCurrentEntry().state.npad_buttons.raw ==
          Core::HID::NpadButton::None);
    CHECK(second.sixaxis_left_lifo.lifo.ReadCurrentEntry().state.gyro[0] == -0.5f);

    REQUIRE(npad->SetSupportedNpadStyleSet(kernel, aruid, lobby | singles).IsSuccess());
    REQUIRE(npad->MergeSingleJoyAsDualJoy(kernel, aruid, p1, p2).IsSuccess());
    sample();
    CHECK(first.style_tag.raw == NpadStyleSet::JoyDual);
    CHECK(first.joy_dual_lifo.ReadCurrentEntry().state.connection_status.raw == 0x15);
    CHECK(first.battery_level_left == NpadBatteryLevel::Critical);
    CHECK(first.battery_level_right == NpadBatteryLevel::High);
    CHECK(second.style_tag.raw == NpadStyleSet::None);
    CHECK_FALSE(hid.GetEmulatedController(p2)->IsConnected());
    GyroscopeZeroDriftMode reported{};
    REQUIRE(motion.GetGyroscopeZeroDriftMode(dual_right, reported).IsSuccess());
    CHECK(reported == GyroscopeZeroDriftMode::Standard);
    pair->SetMotion(right, 1, {.gyro_x = 0.0045f, .delta_timestamp = 15000});
    sample();
    CHECK(first.sixaxis_dual_right_lifo.lifo.ReadCurrentEntry().state.gyro[0] == 0.0f);

    hid.GetEmulatedController(p2)->SetButtonParam(
        Settings::NativeButton::A, Common::ParamPackage{"engine:joycon,port:3,pad:2,button:1"});
    REQUIRE(npad->SetNpadMode(kernel, aruid, other, p1, NpadJoyDeviceType::Right,
                              NpadJoyAssignmentMode::Single));
    REQUIRE(other == p2);
    pair->SetButton(left, 0, true);
    sample();
    CHECK(second.joy_dual_lifo.ReadCurrentEntry().state.connection_status.raw == 0x05);
    CHECK(second.joy_dual_lifo.ReadCurrentEntry().state.npad_buttons.raw ==
          Core::HID::NpadButton::Right);
    CHECK(second.sixaxis_dual_right_lifo.lifo.ReadCurrentEntry().state.attribute.is_connected == 0);
    CHECK(second.battery_level_left == NpadBatteryLevel::Critical);
    CHECK(second.battery_level_right == NpadBatteryLevel::Empty);
    SECTION("The next update restores the receiving seat's local battery after rebind") {
        REQUIRE(npad->SwapNpadAssignment(kernel, aruid, p1, p2).IsSuccess());
        REQUIRE(motion.GetGyroscopeZeroDriftMode(right_handle, reported).IsSuccess());
        REQUIRE(reported == GyroscopeZeroDriftMode::Tight);
        pair->SetMotion(right, 1, {.gyro_x = 0.004f, .delta_timestamp = 15000});
        sample();
        CHECK(second.sixaxis_right_lifo.lifo.ReadCurrentEntry().state.gyro[0] > 0.003f);
        const PadIdentifier local{.port = 3, .pad = 2};
        pair->SetBattery(local, BatteryLevel::Medium);
        pair->SetBattery(right, BatteryLevel::Low);
        sample();
        REQUIRE(second.battery_level_right == NpadBatteryLevel::Low);
        REQUIRE(hid.GetEmulatedController(p2)->GetBattery().right.battery_level ==
                NpadBatteryLevel::High);
        hid.GetEmulatedController(p1)->SetButtonParam(Settings::NativeButton::A, {});
        sample();
        CHECK(second.battery_level_right == NpadBatteryLevel::High);
        pair->SetBattery(local, BatteryLevel::Critical);
        sample();
        CHECK(second.battery_level_right == NpadBatteryLevel::Critical);
    }
    SECTION("Rebinding the pair stops the other slot reading it") {
        pair->SetBattery(left, BatteryLevel::Charging);
        sample();
        REQUIRE(second.system_properties.is_charging_joy_left != 0);
        REQUIRE(second.system_properties.is_charging_joy_dual != 0);
        hid.GetEmulatedController(p1)->SetButtonParam(Settings::NativeButton::A, {});
        sample();
        CHECK(second.system_properties.is_charging_joy_left == 0);
        CHECK(second.system_properties.is_charging_joy_dual == 0);
        CHECK(second.battery_level_right == NpadBatteryLevel::Empty);
        CHECK(second.joy_dual_lifo.ReadCurrentEntry().state.npad_buttons.raw == NpadButton::None);
        CHECK(second.sixaxis_dual_left_lifo.lifo.ReadCurrentEntry().state.gyro[0] == 0.0f);
    }
    SECTION("An independently reconnected slot no longer reads the pair") {
        REQUIRE(npad->DisconnectNpad(kernel, aruid, p2).IsSuccess());
        npad->AddNewControllerAt(kernel, aruid, Core::HID::NpadStyleIndex::JoyconLeft, p2);
        sample();
        CHECK(second.joy_left_lifo.ReadCurrentEntry().state.npad_buttons.raw ==
              Core::HID::NpadButton::None);
        CHECK(second.sixaxis_left_lifo.lifo.ReadCurrentEntry().state.gyro[0] == 0.0f);
        CHECK(second.battery_level_left == NpadBatteryLevel::Full);
    }
}
