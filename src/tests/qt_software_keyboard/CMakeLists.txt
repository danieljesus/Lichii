# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.16)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(qt_software_keyboard_tests LANGUAGES CXX)
    enable_testing()
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
find_package(Qt6 REQUIRED COMPONENTS Widgets)

set(fixtures "${CMAKE_CURRENT_BINARY_DIR}/fixtures")
file(GENERATE OUTPUT "${fixtures}/common/logging.h" CONTENT [=[
#pragma once
#define LOG_INFO(...) (void)0
#define LOG_ERROR(...) (void)0
#define LOG_WARNING(...) (void)0
#define LOG_DEBUG(...) (void)0
]=])
file(GENERATE OUTPUT "${fixtures}/common/settings.h" CONTENT [=[
#pragma once
#include "common/common_types.h"
]=])
file(GENERATE OUTPUT "${fixtures}/common/string_util.h" CONTENT [=[
#pragma once
#include <cstddef>
#include <string>
#include <string_view>
#include "common/common_types.h"
namespace Common {
inline std::u16string U16StringFromBuffer(const u16* input, std::size_t length) {
    return std::u16string(reinterpret_cast<const char16_t*>(input), length);
}
inline std::string UTF16ToUTF8(std::u16string_view) {
    return {};
}
}
]=])
file(GENERATE OUTPUT "${fixtures}/hid_core/hid_types.h" CONTENT [=[
#pragma once
#include "common/common_types.h"
namespace Core::HID {
enum class NpadButton : u64 {
    A, B, X, Y, StickL, StickR, L, R, Plus, Left, Up, Right, Down,
    StickLLeft, StickLUp, StickLRight, StickLDown, StickRLeft, StickRUp, StickRRight, StickRDown,
};
enum class NpadStyleIndex : u32 {
    Fullkey, GameCube, JoyconDual, JoyconLeft, JoyconRight, Handheld,
};
enum class NpadIdType : u32 { Player1, Handheld };
}
]=])
file(GENERATE OUTPUT "${fixtures}/hid_core/frontend/emulated_controller.h" CONTENT [=[
#pragma once
#include "hid_core/hid_types.h"
namespace Core::HID {
class EmulatedController {
public:
    bool IsConnected() const { return false; }
    NpadStyleIndex GetNpadStyleIndex() const { return NpadStyleIndex::Fullkey; }
};
}
]=])
file(GENERATE OUTPUT "${fixtures}/hid_core/hid_core.h" CONTENT [=[
#pragma once
#include "hid_core/frontend/emulated_controller.h"
namespace Core::HID {
class HIDCore {
public:
    EmulatedController* GetEmulatedController(NpadIdType) { return &controller; }
private:
    EmulatedController controller;
};
}
]=])
file(GENERATE OUTPUT "${fixtures}/hid_core/frontend/input_interpreter.h" CONTENT [=[
#pragma once
#include "hid_core/hid_types.h"
namespace Core { class System; }
class InputInterpreter {
public:
    explicit InputInterpreter(Core::System&) {}
    void PollInput() {}
    bool IsButtonPressedOnce(Core::HID::NpadButton) { return false; }
    bool IsButtonHeld(Core::HID::NpadButton) { return false; }
    void ResetButtonStates() {}
};
]=])
file(GENERATE OUTPUT "${fixtures}/core/core.h" CONTENT [=[
#pragma once
#include "hid_core/hid_core.h"
namespace Core {
class System {
public:
    bool IsPoweredOn() const { return false; }
    HID::HIDCore& HIDCore() { return hid_core; }
private:
    HID::HIDCore hid_core;
};
}
]=])
file(GENERATE OUTPUT "${fixtures}/lichii/util/controller_navigation.h" CONTENT [=[
#pragma once
enum class ControllerNavAction {
    Up, Down, Left, Right, Confirm, Back, ContextMenu, Search, PagePrev, PageNext, Settings,
    ExitBigPicture, Guide,
};
]=])
file(GENERATE OUTPUT "${fixtures}/lichii/util/overlay_dialog.h" CONTENT [=[
#pragma once
#include <QDialog>
class QWidget;
namespace Core { class System; }
class OverlayDialog final : public QDialog {
public:
    OverlayDialog(QWidget* parent, Core::System&, const QString&, const QString&, const QString&,
                  const QString&, Qt::Alignment = Qt::AlignCenter, bool = false)
        : QDialog(parent) {}
    int exec() override { return Accepted; }
};
]=])
file(GENERATE OUTPUT "${fixtures}/lichii/spotlight/big_picture.h" CONTENT [=[
#pragma once
#include <QObject>
#include <QString>
namespace Spotlight {
enum class ControllerGlyph { Dpad, A, B, X, Y, Plus, Minus, L, R, Home };
class ControllerHints : public QObject {
    Q_OBJECT
public:
    static ControllerHints& Instance() {
        static ControllerHints instance;
        return instance;
    }
signals:
    void Changed();
};
inline QString ControllerGlyphLabel(ControllerGlyph) { return {}; }
inline bool IsBigPictureActive() { return false; }
}
]=])
file(GENERATE OUTPUT "${fixtures}/lichii/spotlight/theme.h" CONTENT [=[
#pragma once
#include <QColor>
#include <QFont>
#include <QIcon>
#include <QPixmap>
#include <QStringView>
namespace Spotlight {
inline bool IsLight() { return false; }
inline QFont Font(int, int = 500) { return {}; }
inline QFont DisplayFont(int) { return {}; }
inline QPixmap IconPixmap(QStringView, int, const QColor&, qreal) { return {}; }
inline QIcon Icon(QStringView, const QColor&, int = 20) { return {}; }
namespace Color {
inline QColor Purple() { return {}; }
inline QColor TextSecondary() { return {}; }
}
}
]=])
file(GENERATE OUTPUT "${fixtures}/lichii/main_window.h" CONTENT [=[
#pragma once
#include <QObject>
#include <string>
#include "common/common_types.h"
#include "core/frontend/applets/software_keyboard.h"
class MainWindow : public QObject {
    Q_OBJECT
public:
    void SoftwareKeyboardInitialize(bool, Core::Frontend::KeyboardInitializeParameters) {}
    void SoftwareKeyboardShowNormal() {}
    void SoftwareKeyboardShowTextCheck(Service::AM::Frontend::SwkbdTextCheckResult, std::u16string) {}
    void SoftwareKeyboardShowInline(Core::Frontend::InlineAppearParameters) {}
    void SoftwareKeyboardHideInline() {}
    void SoftwareKeyboardInlineTextChanged(Core::Frontend::InlineTextParameters) {}
    void SoftwareKeyboardExit() {}
signals:
    void SoftwareKeyboardSubmitNormalText(Service::AM::Frontend::SwkbdResult, std::u16string, bool);
    void SoftwareKeyboardSubmitInlineText(Service::AM::Frontend::SwkbdReplyType, std::u16string, s32);
};
]=])

add_executable(qt_software_keyboard_tests
    software_keyboard.cpp
    ../../lichii/applets/qt_software_keyboard.cpp
    ../../lichii/applets/qt_software_keyboard.h
    ../../lichii/applets/qt_software_keyboard.ui
    "${fixtures}/lichii/spotlight/big_picture.h"
    "${fixtures}/lichii/main_window.h"
)
target_compile_features(qt_software_keyboard_tests PRIVATE cxx_std_20)
target_include_directories(qt_software_keyboard_tests BEFORE PRIVATE "${fixtures}" ../..)
target_link_libraries(qt_software_keyboard_tests PRIVATE Qt6::Widgets)
if(NOT MSVC)
    target_compile_options(qt_software_keyboard_tests PRIVATE -Wall -Wextra)
endif()

add_test(NAME qt_software_keyboard COMMAND qt_software_keyboard_tests)
set_tests_properties(qt_software_keyboard PROPERTIES
    ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    TIMEOUT 60
)
