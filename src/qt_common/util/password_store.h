// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>

#include <QString>

/// Keeps passwords with the system: Windows Credential Manager, the keychain of macOS, or the
/// Secret Service of a Linux desktop (GNOME Keyring, KWallet, KeePassXC). These can wait for the
/// player to unlock it, so call them on a thread of their own.
namespace QtCommon::PasswordStore {

enum class Result {
    Done,
    /// This system has no such place, or it stays locked.
    NoStore,
    Failed,
};

Result Save(const QString& account, const QString& password);
std::optional<QString> Load(const QString& account);
void Remove(const QString& account);

} // namespace QtCommon::PasswordStore
