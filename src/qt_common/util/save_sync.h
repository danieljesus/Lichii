// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <vector>

#include "qt_common/util/save_backups.h"
#include "qt_common/util/save_remote.h"

/// Keeps the saves of several PCs in step through a place that all of them can reach.
///
/// The place holds the backup ZIPs in "saves/" and one small file for each PC in "pcs/", which
/// says what that PC sent. A PC only ever writes files that have its own id in their name, and a
/// ZIP never changes, so two PCs can't overwrite each other. Each version carries the newest
/// version of every PC that it builds on. That alone tells whether one save continues another or
/// both changed; clocks and file dates don't matter.
namespace QtCommon::SaveSync {

struct Error {
    Problem problem = Problem::None;
    std::string detail{};
    /// Problem::Local
    SaveBackups::Error local{};

    explicit operator bool() const {
        return problem != Problem::None;
    }
};

/// Whose saves these are at the place. Profiles have another id on every PC.
struct Player {
    std::string id;
    std::string name;

    bool operator==(const Player&) const = default;
};

enum class PlaceKind { Folder, WebDav, Rclone };

struct Settings {
    bool on = false;
    PlaceKind kind = PlaceKind::Folder;
    /// The folder that another app syncs.
    std::string folder;
    /// Of a folder on a WebDAV server, or "name:folder" for rclone.
    std::string address;
    std::string user;
    /// Where rclone is.
    std::string program;
    /// The configuration of rclone has a password.
    bool rclone_locked = false;
    /// The player let Lichii keep the password without the help of the system.
    bool password_in_file = false;
    /// How the other PCs call this one.
    std::string pc_name;
    /// The profiles that are synced, by SaveKey::owner. Saves that all profiles share are too.
    std::map<std::string, Player> players;
    /// Items that stay on this PC.
    std::set<std::string> off;
};

/// Whether the player has to type a password for this place, or Lichii keeps one.
bool HasPassword(const Settings& settings);

/// `state` is SaveBackups::Folders::state. Everything about syncing stays with this PC and is not
/// part of the settings that can be exported.
Settings ReadSettings(const std::filesystem::path& state);
bool WriteSettings(const std::filesystem::path& state, const Settings& settings);

struct Context {
    SaveBackups::Folders folders;
    std::filesystem::path save_root;
    std::size_t keep = 10;
    /// Tells a copy of Lichii's folder on another PC from the PC it was copied from.
    std::string machine;
    std::shared_ptr<Remote> remote;
    std::stop_token stop{};
};

enum class State {
    UpToDate,
    /// Changed here only, or not at the place yet.
    GoesUp,
    /// The save there continues the one here, or there is none here.
    Newer,
    /// Both changed. The player has to choose.
    TwoVersions,
    Off,
};

struct Side {
    /// The PC that saved it.
    std::string pc;
    /// Milliseconds since 1970.
    s64 saved = 0;
    u64 size = 0;
    u32 files = 0;
    /// SaveBackups::Version::contents, or empty for no save.
    std::string contents;
};

struct Item {
    /// The title and the player, the same on every PC.
    std::string id;
    SaveBackups::Save save;
    State state = State::UpToDate;
    Side here;
    /// The newest versions at the place that aren't here. More than one if PCs disagree.
    std::vector<Side> there;
    /// The player deleted the save on this PC.
    bool deleted_here = false;
    Error error;
};

/// What is at a place before this PC uses it.
struct Preview {
    struct Found {
        Player player;
        std::vector<std::string> pcs;
    };
    std::vector<Found> players;
    std::vector<std::string> pcs;
};
Error Look(const Context& context, Preview& out);

/// Starts to use a place. Writes only the file of this PC, which shows that the place works.
Error Connect(const Context& context, const Settings& settings);
/// After Problem::Emptied: sends everything again.
Error StartAgain(const Context& context);

/// Call this before a game starts, with or without a connection. A save that the game makes where
/// one was deleted starts over, so the other PCs are asked before it takes the place of theirs.
Error NoteDeleted(const Context& context);

/// Compares without changing anything.
Error Check(const Context& context, std::vector<Item>& items, std::optional<u64> title_id = {});

enum class Direction { Up, Both };
/// Sends what changed here and, with Both, gets what only changed elsewhere. Saves that changed in
/// two places stay as they are. `progress` gets each save before its turn.
Error Run(const Context& context, Direction direction, std::vector<Item>& items,
          const std::function<void(const Item& item, std::size_t number, std::size_t count)>&
              progress = {});

/// Goes on with the save that has these contents, here or there. Every other one is kept as a
/// pinned backup first. The next Run sends the choice.
Error Choose(const Context& context, const Item& item, const std::string& contents);

/// Versions of each save that a PC leaves at the place.
inline constexpr std::size_t VersionsThere = 5;

} // namespace QtCommon::SaveSync
