// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QString>
#include <QStringList>

class QStandardItem;

// Names that are stored in English (config keys, saved sequences) and shown translated. Each
// function maps a stored value to its text in the UI language and is used only where the value
// is painted: the stored value itself never changes, and nothing reads the result back.
namespace DisplayNames {

/// The buttons of a stored controller hotkey sequence ("Home+Dpad_Up"), each named in the UI
/// language. Buttons that read the same in every language (A, L, ZR) are kept as they are.
[[nodiscard]] QStringList ControllerButtons(const QString& stored);

/// A stored controller hotkey sequence as shown, its buttons joined by `separator`. Text that
/// isn't a sequence (a status such as "[waiting]") is returned unchanged, and a trailing "..."
/// (a chord still being pressed) is kept.
[[nodiscard]] QString ControllerSequence(const QString& stored,
                                         const QString& separator = QStringLiteral(" + "));

/// A built-in add-on's name as the Add-Ons list shows it, keyed on its stored English name.
/// Other names are unchanged.
[[nodiscard]] QString Addon(const QString& stored);

/// An Add-Ons list version as shown: the one PatchManager composes for a built-in add-on that
/// another one replaces ("IPS, replaced by <name> when it applies"). Other versions are unchanged.
[[nodiscard]] QString AddonVersion(const QString& stored);

/// Has an Add-Ons list item show `stored` as Addon(stored) and keep `stored` in `role`.
void SetAddonName(QStandardItem& item, const QString& stored, int role);

/// The stored name of an item set by SetAddonName (its text, for an item that wasn't).
[[nodiscard]] QString StoredAddonName(const QStandardItem& item, int role);

/// An input device's display name from its driver. Names the drivers take from the device are
/// unchanged.
[[nodiscard]] QString InputDevice(const QString& stored);

} // namespace DisplayNames
