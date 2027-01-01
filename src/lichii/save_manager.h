// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <set>

#include <QObject>
#include <QPixmap>
#include <QString>
#include <QThreadPool>

#include "qt_common/util/save_backups.h"

/// A save and its last backup, as the pages show them.
struct SaveState {
    QtCommon::SaveBackups::Save save;
    /// False for an empty save, and for one that is gone but still has backups.
    bool exists = false;
    QtCommon::SaveBackups::Error error;
    u64 size = 0;
    u32 files = 0;
    /// Milliseconds since 1970.
    s64 saved = 0;
    /// The last backup that can be read.
    std::optional<QtCommon::SaveBackups::Version> latest;
    /// Whether there are backups, damaged ones included.
    bool has_versions = false;
    /// Whether that backup has the save as it is now.
    bool backed_up = false;
};

/// `on_disk` is false for a save that is gone.
SaveState ReadState(const QtCommon::SaveBackups::Folders& folders, QtCommon::SaveBackups::Save save,
                    bool on_disk);
/// The saves of a profile and those that all profiles share, with or without a game.
std::vector<SaveState> ReadSaves(const QtCommon::SaveBackups::Folders& folders,
                                 const std::filesystem::path& save_root, const std::string& owner,
                                 std::optional<u64> title_id = {});
/// Whose place a save from elsewhere takes: the one the game has now, or else the one it would
/// make. Lichii can have it under another id of the game that isn't a game in the library itself,
/// as the games of a collection are.
QtCommon::SaveBackups::SaveKey FindSaveOf(const std::filesystem::path& save_root, u64 title_id,
                                          const std::string& owner, const std::set<u64>& library);

/// Backs up saves around each game, and runs the work of the Saves page in the background.
class SaveManager final : public QObject {
    Q_OBJECT

public:
    explicit SaveManager(QObject* parent);
    ~SaveManager() override;

    struct Game {
        QString name;
        /// "Switch 1" or "Switch 2"
        QString console;
        QPixmap icon;
        bool in_library = false;
    };

    static SaveManager* Instance();
    static QtCommon::SaveBackups::Folders Folders();
    static std::filesystem::path DefaultBackupFolder();
    static std::size_t VersionsToKeep();
    /// What went wrong, that the save is safe where that is so, and what to do.
    static QString Explain(const QtCommon::SaveBackups::Error& error);

    /// Finishes what a crash left halfway. Call this once, after the settings are read.
    void Start();

    /// Call this before the game loads. Returns why the game can't start, or an empty text.
    QString BeginPlay(u64 title_id);
    /// Null if no game runs.
    std::shared_ptr<QtCommon::SaveBackups::PlaySession> Session() const {
        return session;
    }
    /// Call this once the game has closed its files.
    void EndPlay();
    /// The game did not start.
    void AbortPlay();

    /// Runs on another thread. Lichii doesn't close before it is done.
    void Run(std::function<void()> work, std::function<void()> done);
    bool IsBusy() const {
        return tasks != 0;
    }
    /// Gives up automatic backups that still run.
    void Cancel();

    /// Whether a game runs whose save this is, or any game without a title.
    bool IsPlaying(std::optional<u64> title_id = {}) const;
    /// Also knows games that are no longer in the library.
    Game FindGame(u64 title_id) const;
    /// Uses another folder from now on, and remembers it at once. After an error it still uses the
    /// folder it had.
    QtCommon::SaveBackups::Error SetBackupFolder(const std::filesystem::path& folder);

    std::function<std::optional<Game>(u64 title_id)> find_in_library;
    std::function<std::map<u64, Game>()> list_library;
    /// Returns whether the disk has the settings.
    std::function<bool()> store_settings;

signals:
    void PlayBackupFinished(const QtCommon::SaveBackups::PlayReport& report, bool before);
    /// A save, its versions or the game that holds it changed.
    void Changed();
    void Idle();

private:
    void Report(QtCommon::SaveBackups::PlayReport report, bool before);

    std::shared_ptr<QtCommon::SaveBackups::PlaySession> session;
    /// Their backups may still run.
    struct EndedSession {
        std::weak_ptr<QtCommon::SaveBackups::PlaySession> session;
        /// Ready once its games can start again.
        std::shared_future<void> copied;
    };
    std::vector<EndedSession> ended_sessions;
    QThreadPool pool;
    int tasks = 0;
    /// The games that are not in the library.
    mutable std::map<u64, Game> others;
};
