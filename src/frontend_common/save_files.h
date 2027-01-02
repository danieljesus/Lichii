// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"

/// Finds the saves on disk, keeps games and save changes out of each other's way, and swaps a save
/// for another one so that a stop halfway never leaves a mix of the two.
namespace FrontendCommon::SaveFiles {

enum class ErrorCode {
    None,
    /// The game runs, here or in another Lichii window.
    GameRunning,
    /// Another window or task works on this save.
    Busy,
    SaveFolderMissing,
    BackupFolderMissing,
    NoRoom,
    ReadFailed,
    WriteFailed,
    /// Something else wrote to the save during the copy.
    SaveChanged,
    /// A program has the save open, so it can't be replaced.
    SaveInUse,
    /// The save holds a link or a file name that can't be stored.
    Unsupported,
    Damaged,
    NoSuchVersion,
    LastCopy,
    /// Larger than any save.
    TooLarge,
    /// A backup from a console that doesn't hold exactly one save of a game.
    NotOneSave,
    /// A replacement stopped halfway and could not be put right yet.
    Unfinished,
    Cancelled,
};

struct Error {
    ErrorCode code = ErrorCode::None;
    std::filesystem::path path{};
    /// NoRoom: bytes needed and available. Damaged: damaged and total files.
    u64 first = 0;
    u64 second = 0;

    explicit operator bool() const {
        return code != ErrorCode::None;
    }
};

/// Whose save it is. The owner is the profile as its folder name in the save directory, 32 upper
/// case hex digits, or all zeros for a save that every profile shares.
struct SaveKey {
    u64 title_id = 0;
    std::string owner;

    bool IsShared() const;
    bool operator==(const SaveKey&) const = default;
};

struct Save {
    SaveKey key;
    std::filesystem::path path;
};

struct FileEntry {
    /// UTF-8, separated by slashes, relative to the save.
    std::string path;
    u64 size = 0;
    /// Nanoseconds since 1970.
    s64 modified = 0;

    bool operator==(const FileEntry&) const = default;
};

struct Tree {
    std::vector<FileEntry> files;
    std::vector<std::string> folders;
    u64 size = 0;
    /// The latest write to one of the game's files, or 0.
    s64 modified = 0;

    /// Lichii makes an empty folder, or one with only its size record, before a game saves.
    bool IsEmpty() const;
    bool operator==(const Tree&) const = default;
};

/// Where Lichii keeps its locks and the records of unfinished changes.
std::filesystem::path StateFolder();

std::string OwnerOf(u128 user_id);
/// The id a game's own programs share.
u64 BaseTitle(u64 title_id);
/// Whether players know the title as a game or an app, unlike the console's own parts.
bool IsGame(u64 title_id);

/// Every save of every profile in this save directory, empty ones included.
std::vector<Save> FindSaves(const std::filesystem::path& save_root);
/// Where the save of this key is, or where Lichii would make it.
std::filesystem::path FindSave(const std::filesystem::path& save_root, const SaveKey& key);

Error Scan(const std::filesystem::path& root, Tree& out);

s64 ToUnixNanoseconds(std::filesystem::file_time_type time);
std::filesystem::file_time_type FromUnixNanoseconds(s64 time);
std::filesystem::path FromUtf8(std::string_view path);
/// Whether an entry of a backup stays inside the save.
bool IsSafeRelative(std::string_view path);
/// Waits until the disk has a file or the entries of a folder. True as well where the file system
/// can't do that for folders: there a power cut right after a change can still undo it.
bool Sync(const std::filesystem::path& path, bool folder);
/// The same for a folder and that many folders above it. A new folder only lasts with the one it
/// is in.
bool SyncFolders(std::filesystem::path folder, int above);
bool WriteDurably(const std::filesystem::path& path, std::string_view text);

/// Held by this process until it is destroyed or the process ends, however it ends.
class FileLock final {
public:
    enum class Outcome { Locked, Held, Failed };

    FileLock() = default;
    ~FileLock();
    FileLock(FileLock&& other) noexcept;
    FileLock& operator=(FileLock&& other) noexcept;

    Outcome Try(const std::filesystem::path& path, bool exclusive);
    /// Stops waiting when `cancel` becomes true.
    Outcome TryFor(const std::filesystem::path& path, bool exclusive,
                   std::chrono::milliseconds wait, const std::atomic_bool* cancel = nullptr);
    void Unlock();

private:
#ifdef _WIN32
    void* handle = nullptr;
#else
    int handle = -1;
#endif
};

/// Held while a game runs. Several windows may run the same game.
struct GameLock {
    FileLock running;
    /// Held from Take until the caller has copied the saves, so nobody starts or changes the
    /// game's saves in between.
    FileLock working;
    /// Whether no other window runs the game.
    bool alone = false;
};
Error TakeGameLock(const std::filesystem::path& state, u64 title_id, GameLock& out,
                   std::chrono::milliseconds wait, const std::atomic_bool* cancel = nullptr);

/// Finishes a stopped change and holds the saves of a game that runs without backups. A lock that
/// can't be made does not stop the game.
Error HoldForGame(const std::filesystem::path& state, u64 title_id, GameLock& out);

/// Held to copy, replace or delete a save. Fails while the game runs.
struct ChangeLock {
    FileLock working;
    FileLock running;
};
Error TakeChangeLock(const std::filesystem::path& state, u64 title_id, ChangeLock& out);

/// Held to add, change or remove versions of one save, or to rely on one.
Error LockVersions(const std::filesystem::path& state, const SaveKey& key, FileLock& out,
                   std::chrono::milliseconds wait, const std::atomic_bool* cancel = nullptr);

/// Puts a new folder in the place of a save, or removes the save. The caller holds the lock.
class Replacement final {
public:
    Replacement() = default;
    ~Replacement();
    Replacement(const Replacement&) = delete;
    Replacement& operator=(const Replacement&) = delete;

    /// `backup` is the finished backup of the current save, or empty if there is no save, and
    /// `current` is what it holds: a save that changed since then stays.
    /// Without `remove`, Staging() is an empty folder afterwards for the new save.
    Error Begin(const std::filesystem::path& state, const Save& save,
                const std::filesystem::path& backup, const Tree& current, bool remove);
    const std::filesystem::path& Staging() const {
        return staging;
    }
    Error Commit();

private:
    bool WriteRecord(bool checked) const;
    Error PutBack(const Error& error);

    std::filesystem::path journal;
    std::filesystem::path live;
    std::filesystem::path staging;
    std::filesystem::path old;
    std::filesystem::path backup;
    SaveKey key;
    Tree current;
    bool remove = false;
    bool active = false;
};

/// Finishes or undoes what a crash or a power cut left halfway. Skips saves that are in use.
/// Returns the titles whose save is still not in its place.
std::vector<u64> Repair(const std::filesystem::path& state);
/// The same for one title. The caller holds a lock of that title.
Error RepairTitle(const std::filesystem::path& state, u64 title_id);

/// Tests stop a replacement at each of its steps.
void SetStepHookForTest(std::function<void(std::string_view step)> hook);
void ReachedStep(std::string_view step);
/// Tests let a sync fail: the hook returns the errno, or 0 to sync as usual.
void SetSyncHookForTest(std::function<int(const std::filesystem::path& path, bool folder)> hook);

} // namespace FrontendCommon::SaveFiles
