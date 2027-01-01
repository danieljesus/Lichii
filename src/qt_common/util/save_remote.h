// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

#include "common/common_types.h"

/// The places that saves are synced through. They only move whole files. What the files mean, and
/// whether one of them is complete, is up to save_sync.h.
namespace QtCommon::SaveSync {

enum class Problem {
    None,
    /// No connection, or the folder or server isn't there.
    Unreachable,
    /// A server doesn't answer. `detail` says why.
    NoServer,
    /// The certificate of a server isn't trusted, so it got no password.
    Untrusted,
    /// The address isn't a folder that files can be kept in.
    WrongAddress,
    /// The server refused the name or password, or there is no password.
    SignIn,
    /// rclone can't be started.
    NoRclone,
    /// `detail` is what rclone said.
    Rclone,
    /// The folder that the player chose at the place isn't there.
    NoFolder,
    NoRoom,
    /// The place can only be read.
    NotAllowed,
    /// This one file is not there.
    Missing,
    Cancelled,
    Failed,
    /// The place had saves before and has none now.
    Emptied,
    /// Another PC names a file that is not there in full yet.
    NotThereYet,
    /// The saves are no longer the ones that the player chose from.
    Outdated,
    /// Another window is syncing.
    Busy,
    /// Something on this PC, such as no room for a backup.
    Local,
};

/// The detail of Problem::SignIn if there is no password to try.
inline constexpr char NoPassword[] = "no password";

struct RemoteError {
    Problem problem = Problem::None;
    /// For the log and as a detail for the player. Never holds a password.
    std::string detail{};

    explicit operator bool() const {
        return problem != Problem::None;
    }
};

struct RemoteFile {
    std::string name;
    u64 size = 0;
    /// Milliseconds since 1970, or 0 if the place doesn't say.
    s64 modified = 0;
};

/// Blocks, so call it on a thread of its own. Paths have the form "folder/file".
class Remote {
public:
    virtual ~Remote() = default;

    /// The files in a folder. None if that folder isn't there but the place is.
    virtual RemoteError List(const std::string& folder, std::vector<RemoteFile>& files,
                             std::stop_token stop) = 0;
    virtual RemoteError Get(const std::string& path, const std::filesystem::path& to,
                            std::stop_token stop) = 0;
    /// Makes the folder if needed. Succeeds only once the place has the whole file.
    virtual RemoteError Put(const std::filesystem::path& from, const std::string& path,
                            std::stop_token stop) = 0;
    virtual RemoteError Remove(const std::string& path, std::stop_token stop) = 0;
    /// Gets every file in a folder that is no larger than `limit`.
    virtual RemoteError GetAll(const std::string& folder, const std::filesystem::path& to,
                               u64 limit, std::stop_token stop);
};

/// A folder that another app syncs, or one on a network drive. `root` has to exist. Lichii makes a
/// folder of its own in it.
std::unique_ptr<Remote> OpenFolder(const std::filesystem::path& root);

/// The folder that Lichii makes in the place the player chose.
inline constexpr char RemoteFolderName[] = "Lichii saves";

} // namespace QtCommon::SaveSync
