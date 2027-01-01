// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "frontend_common/save_files.h"

/// Earlier versions of saves. Each version is a ZIP of its own that a player can open without
/// Lichii: the save in "save/" and a list of its files with their SHA-256 in "backup.json".
namespace QtCommon::SaveBackups {

using FrontendCommon::SaveFiles::Error;
using FrontendCommon::SaveFiles::ErrorCode;
using FrontendCommon::SaveFiles::Save;
using FrontendCommon::SaveFiles::SaveKey;
using FrontendCommon::SaveFiles::Tree;

struct Folders {
    /// Locks and records of unfinished changes.
    std::filesystem::path state;
    /// Has to exist: a drive that is not plugged in must not get a new, empty folder.
    std::filesystem::path backups;
};

enum class Kind { BeforePlay, AfterPlay, Manual, BeforeRestore, BeforeDelete, Synced };

struct Version {
    /// The file name without its extension. A later version has a higher number in front.
    std::string id;
    Kind kind = Kind::Manual;
    /// Milliseconds since 1970.
    s64 created = 0;
    /// When the game last wrote to this save.
    s64 saved = 0;
    std::string name;
    /// Kept until the player deletes it.
    bool pinned = false;
    /// The list in the ZIP can't be read.
    bool damaged = false;
    u64 size = 0;
    u32 files = 0;
    u64 archive_size = 0;
    /// The same for two versions with the same folders and files.
    std::string contents;
};

struct Usage {
    u64 bytes = 0;
    u32 versions = 0;
    u32 saves = 0;
    /// What FreeUp would remove.
    u64 removable_bytes = 0;
    u32 removable_versions = 0;
};

struct Outcome {
    Error error;
    /// The version that was made, or that has the save as it was before a restore or a delete.
    std::optional<Version> version;
};

/// The saves that have backups.
std::vector<SaveKey> Keys(const Folders& folders);
/// The newest version first.
std::vector<Version> List(const Folders& folders, const SaveKey& key);
std::optional<Version> Latest(const Folders& folders, const SaveKey& key);
/// Tells which versions are the same as the save on disk: the `contents` of that save.
Error ReadContents(const Folders& folders, const Save& save, std::string& contents);
/// Whether the last readable version has the save as it is on disk now. `tree` is what is there.
bool IsBackedUp(const Folders& folders, const Save& save, const Tree& tree);

/// A version that the player makes. It stays until the player deletes it.
Outcome BackUp(const Folders& folders, const Save& save, const std::string& name);
/// A version for "Back up all". Makes none if the last one is the same.
Outcome BackUpChanged(const Folders& folders, const Save& save, std::size_t keep,
                      Kind kind = Kind::Manual);
/// A version of the save as it is now that was read in full: one that is there, or else a new one.
Outcome BackUpWhole(const Folders& folders, const Save& save, std::size_t keep, Kind kind);
/// Backs up the current save, checks that backup and the version, and only then replaces the save.
/// With `replaces`, only if the save still has these contents. They are empty for no save.
Outcome Restore(const Folders& folders, const Save& save, const std::string& id, std::size_t keep,
                const std::optional<std::string>& replaces = {});
/// The same with files from elsewhere. `fill` writes them to an empty folder, and the save only
/// changes if that works. `size` is how much it writes.
Outcome Replace(const Folders& folders, const Save& save, u64 size,
                const std::function<Error(const std::filesystem::path& to)>& fill,
                std::size_t keep);
/// Adds the version that another PC made of its save of this game, once all of it is read and has
/// these contents. Returns the one that is here already, if there is one.
Outcome Receive(const Folders& folders, const Save& save, const std::filesystem::path& archive,
                const std::string& contents, const std::string& name);
/// Copies a version to a file outside the backup folder and reads the copy back.
Error CopyOut(const Folders& folders, const SaveKey& key, const std::string& id,
              const std::filesystem::path& to);
/// Backs up the save, checks that backup, and only then deletes the save.
Outcome Delete(const Folders& folders, const Save& save, std::size_t keep);

Error Change(const Folders& folders, const SaveKey& key, const std::string& id,
             const std::string& name, bool pinned);
/// Refuses to delete the only whole version of a save that is gone.
Error Remove(const Folders& folders, const Save& save, const std::string& id);

Usage Measure(const Folders& folders);
/// Keeps the newest whole version of each save and the pinned ones.
Error FreeUp(const Folders& folders);
/// Copies all versions, checks the copies, calls `moved` to remember the new folder, and then
/// removes the old ones. If `moved` returns an error, the old ones stay and the copies go.
Error Move(const Folders& folders, const std::filesystem::path& to,
           const std::function<Error()>& moved);
/// Removes what a crash left in the backup folder.
void CleanUp(const Folders& folders);

struct PlayReport {
    std::vector<std::pair<Save, Version>> made;
    std::vector<std::pair<Save, Error>> failed;
};

/// Holds a game's saves from before it starts until it has stopped, and backs them up at both ends.
class PlaySession final {
public:
    struct Options {
        Folders folders;
        std::filesystem::path save_root;
        u64 title_id = 0;
        bool back_up = true;
        std::size_t keep = 10;
        /// Called on another thread when the backup before the start is ready.
        std::function<void(PlayReport)> before;
    };

    /// Waits for a restore or a backup in another window. The game must not start on an error.
    static Error Begin(Options options, std::chrono::milliseconds wait,
                       std::unique_ptr<PlaySession>& out);
    ~PlaySession();
    PlaySession(const PlaySession&) = delete;
    PlaySession& operator=(const PlaySession&) = delete;

    /// Call this before the first instruction of the game. Gives the copy this much time, then
    /// gives it up, so that the game can start.
    bool WaitForCopy(std::chrono::milliseconds limit, std::stop_token stop = {});
    /// A program that is about to start inside the session, such as a game from the HOME Menu.
    /// Copies its save first. All waiting ends after `limit` or with `stop`.
    void AddTitle(u64 title_id, std::stop_token stop = {},
                  std::chrono::milliseconds limit = std::chrono::seconds(10));
    /// Whether this game ran in the session.
    bool Includes(u64 title_id);
    /// Call this after the game has closed all its files. Takes as long as the backup, but the game
    /// can start again as soon as `copied_after` is called.
    PlayReport Finish(const std::function<void()>& copied_after = {});
    /// Gives up every backup of this session that is not finished yet.
    void Cancel();

private:
    /// One start of a game, with its backup before it.
    struct Launch {
        u64 title_id = 0;
        FrontendCommon::SaveFiles::GameLock lock;
        bool copied = false;
        /// Of this backup only: one that took too long says nothing about the one after playing.
        std::atomic_bool cancelled{false};
        std::thread worker;
    };

    explicit PlaySession(Options options);
    /// Lets the player know that this game gets no backups.
    void TellUnprotected(u64 title_id, const Error& error);
    Launch& Start(u64 title_id, FrontendCommon::SaveFiles::GameLock lock);
    void BackUpBefore(Launch& launch);
    bool WaitFor(Launch& launch, std::chrono::milliseconds limit, std::stop_token stop);

    Options options;
    std::vector<std::unique_ptr<Launch>> launches;
    std::atomic_bool given_up{false};
    std::mutex mutex;
    std::condition_variable_any copied_cv;
};

} // namespace QtCommon::SaveBackups
