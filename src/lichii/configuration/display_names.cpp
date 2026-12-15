// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <utility>
#include <QCoreApplication>
#include <QStandardItem>
#include <QStringList>
#include "lichii/configuration/display_names.h"

namespace DisplayNames {
namespace {

// The button names ConfigureHotkeys::GetButtonCombinationName stores. The face buttons, the
// shoulders and the triggers read the same in every language and aren't listed.
constexpr std::array CONTROLLER_BUTTONS{
    //: The controller's HOME button
    std::pair{"Home", QT_TRANSLATE_NOOP("DisplayNames", "Home")},
    //: The controller's Capture (screenshot) button
    std::pair{"Screenshot", QT_TRANSLATE_NOOP("DisplayNames", "Capture")},
    std::pair{"Dpad_Left", QT_TRANSLATE_NOOP("DisplayNames", "D-pad ←")},
    std::pair{"Dpad_Right", QT_TRANSLATE_NOOP("DisplayNames", "D-pad →")},
    std::pair{"Dpad_Up", QT_TRANSLATE_NOOP("DisplayNames", "D-pad ↑")},
    std::pair{"Dpad_Down", QT_TRANSLATE_NOOP("DisplayNames", "D-pad ↓")},
    std::pair{"Left_Stick", QT_TRANSLATE_NOOP("DisplayNames", "Left Stick")},
    std::pair{"Right_Stick", QT_TRANSLATE_NOOP("DisplayNames", "Right Stick")},
    //: The controller's - (Minus) button
    std::pair{"Minus", QT_TRANSLATE_NOOP("DisplayNames", "Minus")},
    //: The controller's + (Plus) button
    std::pair{"Plus", QT_TRANSLATE_NOOP("DisplayNames", "Plus")},
};

// The built-in add-ons' names in core/file_sys/patch_manager.cpp that PatchManager::GetPatches
// lists. Those it never lists (the DLSS render scales and the patches another one requires) are
// only logged, and aren't here.
constexpr std::array BUILTIN_ADDONS{
    QT_TRANSLATE_NOOP("DisplayNames", "Max Resolution (built-in)"),
    QT_TRANSLATE_NOOP("DisplayNames", "Texture Pool x2 (built-in)"),
    QT_TRANSLATE_NOOP("DisplayNames", "FPS Unlock (built-in)"),
    QT_TRANSLATE_NOOP("DisplayNames", "Dynamic FPS by Dark (built-in)"),
    QT_TRANSLATE_NOOP("DisplayNames", "Text Speed Instant (built-in)"),
    QT_TRANSLATE_NOOP("DisplayNames", "Text Speed 4x (built-in)"),
    QT_TRANSLATE_NOOP("DisplayNames", "Text Speed 2x (built-in)"),
    QT_TRANSLATE_NOOP("DisplayNames", "Texture heap compaction interval (built-in)"),
    QT_TRANSLATE_NOOP("DisplayNames", "Full Scene Resolution with FXAA (built-in)"),
    QT_TRANSLATE_NOOP("DisplayNames", "60 FPS (built-in)"),
};

// Display names the input drivers and the device list set themselves (input_common/main.cpp,
// input_common/drivers, ConfigureInputPlayer::UpdateInputDevices).
constexpr std::array INPUT_DEVICES{
    //: An input device: whichever controller is connected
    QT_TRANSLATE_NOOP("DisplayNames", "Any"),
    QT_TRANSLATE_NOOP("DisplayNames", "Keyboard Only"),
    QT_TRANSLATE_NOOP("DisplayNames", "Keyboard/Mouse"),
    //: An input device without a name
    QT_TRANSLATE_NOOP("DisplayNames", "Unknown"),
};

QString Translate(const char* source) {
    return QCoreApplication::translate("DisplayNames", source);
}

template <std::size_t N>
QString FromTable(const std::array<const char*, N>& table, const QString& stored) {
    for (const char* name : table) {
        if (stored == QLatin1String(name)) {
            return Translate(name);
        }
    }
    return stored;
}

} // Anonymous namespace

QStringList ControllerButtons(const QString& stored) {
    QStringList buttons = stored.split(QLatin1Char('+'), Qt::SkipEmptyParts);
    for (QString& button : buttons) {
        for (const auto& [name, source] : CONTROLLER_BUTTONS) {
            if (button == QLatin1String(name)) {
                button = Translate(source);
                break;
            }
        }
    }
    return buttons;
}

QString ControllerSequence(const QString& stored, const QString& separator) {
    static const QString ellipsis = QStringLiteral("...");
    const bool pressing = stored.endsWith(ellipsis);
    const QString sequence = pressing ? stored.chopped(ellipsis.size()) : stored;
    if (sequence.isEmpty()) {
        return stored;
    }
    return ControllerButtons(sequence).join(separator) + (pressing ? ellipsis : QString{});
}

QString Addon(const QString& stored) {
    return FromTable(BUILTIN_ADDONS, stored);
}

QString AddonVersion(const QString& stored) {
    // PatchManager::GetPatches: "IPS, replaced by <built-in add-on> when it applies".
    static const QString prefix = QStringLiteral("IPS, replaced by ");
    static const QString suffix = QStringLiteral(" when it applies");
    // The prefix ends and the suffix starts with a space, so a string without a name between them
    // can match both.
    if (stored.size() < prefix.size() + suffix.size() || !stored.startsWith(prefix) ||
        !stored.endsWith(suffix)) {
        return stored;
    }
    const QString name =
        stored.sliced(prefix.size(), stored.size() - prefix.size() - suffix.size());
    //: An add-on's version column; %1 is the built-in add-on that replaces it
    return QCoreApplication::translate("DisplayNames", "IPS, replaced by %1 when it applies")
        .arg(Addon(name));
}

void SetAddonName(QStandardItem& item, const QString& stored, int role) {
    item.setText(Addon(stored));
    item.setData(stored, role);
}

QString StoredAddonName(const QStandardItem& item, int role) {
    const auto stored = item.data(role);
    return stored.isValid() ? stored.toString() : item.text();
}

QString InputDevice(const QString& stored) {
    return FromTable(INPUT_DEVICES, stored);
}

} // namespace DisplayNames
