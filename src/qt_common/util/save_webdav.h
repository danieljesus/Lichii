// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <optional>

#include <QString>
#include <QUrl>

#include "qt_common/util/save_remote.h"

namespace QtCommon::SaveSync {

/// The address that the player typed, ready to use. Nothing if it can't be one.
std::optional<QUrl> ParseWebDavAddress(const QString& text);

/// Whether the server is on this PC or in the network at home, going by its name or number.
bool IsAtHome(const QUrl& address);

/// A folder on a WebDAV server, such as Nextcloud or a NAS. `address` has to exist there. Lichii
/// makes a folder of its own in it. `password` is called on the thread that uses the remote; without
/// a password nothing is sent.
std::unique_ptr<Remote> OpenWebDav(QUrl address, QString user,
                                   std::function<std::optional<QString>()> password);

/// A folder on a WebDAV server as it is, without one of Lichii's own. JKSV keeps a folder with
/// ZIPs for each game in one.
class WebDavFolder : public Remote {
public:
    /// The names of the folders in this one, or in the one that `folder` names.
    virtual RemoteError ListFolders(const std::string& folder, std::vector<std::string>& names,
                                    std::stop_token stop) = 0;
};
std::unique_ptr<WebDavFolder> OpenWebDavFolder(QUrl address, QString user,
                                               std::function<std::optional<QString>()> password);

} // namespace QtCommon::SaveSync
