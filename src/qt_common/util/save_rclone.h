// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

#include <QString>

#include "qt_common/util/save_remote.h"

/// Saves go through the rclone that the player has set up. Lichii starts it for each step and
/// never reads or changes its configuration.
namespace QtCommon::SaveSync {

/// The rclone of this PC, or nothing.
std::filesystem::path FindRclone();

/// Opens the configuration of rclone if it has a password. Nothing if the player has to type it.
using RclonePassword = std::function<std::optional<QString>()>;

/// The names of the places that the player added to rclone, without the colon.
RemoteError ListRclonePlaces(const std::filesystem::path& program, const RclonePassword& password,
                             std::vector<std::string>& names, std::stop_token stop);

/// `folder` has the form "name:folder" and has to exist. Lichii makes a folder of its own in it.
std::unique_ptr<Remote> OpenRclone(std::filesystem::path program, const std::string& folder,
                                   RclonePassword password);

} // namespace QtCommon::SaveSync
