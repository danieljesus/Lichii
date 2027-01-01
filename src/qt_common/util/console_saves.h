// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"
#include "qt_common/util/save_backups.h"

/// Saves from and for modified consoles, in the way the save tools JKSV and Checkpoint keep them on
/// the SD card. The formats are as in github.com/J-D-K/JKSV at d39fd80 and
/// github.com/BernardoGiordano/Checkpoint at 740f221.
namespace QtCommon::ConsoleSaves {

using SaveBackups::Error;
using SaveBackups::ErrorCode;
using SaveBackups::Folders;
using SaveBackups::Outcome;
using SaveBackups::Save;
using SaveBackups::Tree;

enum class Tool { Unknown, Jksv, Checkpoint };

/// A backup and what it says about itself, before its files are read.
struct Found {
    /// A ZIP or a folder.
    std::filesystem::path path;
    Tool tool = Tool::Unknown;
    std::optional<u64> title_id;
    /// Whether the save belongs to all users of the console instead of one.
    std::optional<bool> shared;
    /// The folder of the game on the card, which JKSV names after the game.
    std::string game_folder;
    /// Milliseconds since 1970.
    s64 saved = 0;
    /// False for what the tools also keep but no game calls its save, such as downloaded news.
    bool is_save = true;
};

struct Backup {
    Found from;
    /// Only the game's own files: what the tools, Lichii and desktops add is left out.
    Tree tree;
    /// The SHA-256 of each of `tree.files`.
    std::vector<std::string> hashes;
    /// The folder inside a ZIP that holds the save, with its slash, or empty.
    std::string inner;
    /// The sizes that the console reserved for the save and its journal, or 0 if unknown.
    u64 space = 0;
    u64 journal = 0;
};

/// The title id that a folder is named after, if it is one.
std::optional<u64> ParseTitle(std::string_view hex);

/// The backups at a place the player points at, the newest first: an SD card, the folder of a tool
/// or of one game, or a single backup. Nothing is checked yet.
std::vector<Found> Find(const std::filesystem::path& place);

/// Reads a whole backup and refuses what is damaged or can't be a save. Changes nothing.
Error Read(const Found& found, Backup& out, const std::atomic_bool* cancel = nullptr);

/// Puts a backup in the place of a save. The save gets a checked version first.
Outcome Import(const Folders& folders, const Save& save, const Backup& backup, std::size_t keep);

/// Whether two names are the same after what the tools leave out of a folder name.
bool IsSameName(std::string_view a, std::string_view b);

struct Target {
    /// Where the file goes, or empty if this is a card on which JKSV has no folder for the game.
    std::filesystem::path folder;
    /// Whether JKSV finds the file there.
    bool on_card = false;
};
/// Where a file for this game belongs when the player points at a card or any other folder.
Target FindTarget(const std::filesystem::path& place, u64 title_id, std::string_view game);

struct Exported {
    std::filesystem::path path;
    u64 size = 0;
    u32 files = 0;
    /// The save needs more room than the game asks for on a console.
    bool larger = false;
};
/// Writes a ZIP that JKSV can restore under a new name that starts with `name`, and reads it back.
Error Export(const Folders& folders, const Save& save, const std::filesystem::path& folder,
             std::string_view name, Exported& out);

} // namespace QtCommon::ConsoleSaves
