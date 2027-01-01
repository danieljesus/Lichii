// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <vector>

#include <QStringList>
#include <QWidget>

#include "lichii/save_manager.h"
#include "lichii/save_sync_page.h"
#include "qt_common/util/save_backups.h"

namespace Spotlight {
class PillButton;
class SettingsPage;
} // namespace Spotlight

class GameListSearchField;
class QAbstractButton;
class QGridLayout;
class QLabel;
class QTemporaryDir;
class QVBoxLayout;

namespace QtCommon::ConsoleSaves {
struct Backup;
struct Found;
} // namespace QtCommon::ConsoleSaves

namespace SaveText {

/// "Today, 13:42", "Yesterday, 22:10" or "29 Dec, 20:15"
QString When(s64 milliseconds);
/// The same in the middle of a sentence: "today, 13:42"
QString Within(s64 milliseconds);
QString Size(u64 bytes);

} // namespace SaveText

/// The profile that plays now, as SaveKey names it.
std::string CurrentSaveOwner();

/// Settings → Saves → Games
class SavesList final : public QWidget {
    Q_OBJECT

public:
    explicit SavesList(QWidget* parent = nullptr);
    ~SavesList() override;

    /// The words that the search of the settings finds this list by.
    QString SearchText() const;

signals:
    void OpenRequested(const QtCommon::SaveBackups::SaveKey& key, const QString& name,
                       bool keyboard);
    void FoldersRequested();
    void Loaded();

protected:
    void resizeEvent(QResizeEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    struct Profile {
        std::string owner;
        QString name;
    };

    void ReadProfiles();
    void Load();
    void PlaceTools();
    void Rebuild();
    void BackUpAll();
    QWidget* MakeEmpty();

    using Incoming = std::shared_ptr<QtCommon::ConsoleSaves::Backup>;
    /// Takes in a backup from a modified console. Each step asks what the backup doesn't say, and
    /// starts the next one.
    void BringIn();
    /// The same from a server to which JKSV uploads its backups.
    void AskServer();
    void ChooseGameThere();
    void ChooseBackupThere(const std::string& folder, const QString& game);
    void GetBackup(const std::string& path, s64 saved);
    void ShowNothingThere();
    void ShowServerProblem(const QtCommon::SaveSync::RemoteError& error);
    void ReadIncoming(const QtCommon::ConsoleSaves::Found& found);
    void ChooseGame(const Incoming& backup);
    void ChooseProfile(const Incoming& backup, u64 title_id, bool shared);
    void Confirm(const Incoming& backup, const SaveState& now);
    void Replace(const Incoming& backup, const SaveState& now);
    /// Runs one step in the background, with `text` on the button.
    void Work(const QString& text, std::function<void()> work, std::function<void()> done);
    /// The same for a step that waits for a server. It holds up no backup, and can be stopped.
    void WorkOnline(const QString& text, std::function<void(std::stop_token)> work,
                    std::function<void()> done);
    /// Shows the button as busy. Returns what ends that and goes on with `done`.
    std::function<void()> Begin(const QString& text, std::function<void()> done);

    std::vector<Profile> profiles;
    std::vector<SaveState> saves;
    /// The owner that `saves` are of.
    std::string saves_of;
    std::size_t profile = 0;
    int order = 0;
    int request = 0;
    bool loaded = false;
    bool narrow = false;
    qreal scale = 0;
    bool folder_missing = false;
    bool working = false;
    QString result;
    bool result_good = true;
    /// Until Lichii's settings close.
    SaveSyncPage::Server server;
    /// Holds the backup that came from the server while it is brought in.
    std::shared_ptr<QTemporaryDir> received;
    /// Stops what waits for the server.
    std::stop_source online{std::nostopstate};
    /// The save that was opened with the keyboard, to go back to.
    QString next_focus;

    GameListSearchField* search;
    QWidget* tools;
    QGridLayout* tools_layout;
    QAbstractButton* profile_choice;
    QAbstractButton* order_choice;
    Spotlight::PillButton* back_up_all;
    Spotlight::PillButton* bring_in;
    QVBoxLayout* body;
};

/// One save: what is there now, its earlier versions, and what can be done with them.
class SaveDetails final : public QWidget {
    Q_OBJECT

public:
    SaveDetails(QtCommon::SaveBackups::SaveKey key, QString name, QWidget* parent = nullptr);

    /// Opens the place for a save that the game has not made yet.
    std::function<void()> open_new_folder;
    void FocusWhenLoaded();

signals:
    void FoldersRequested();
    void PlayRequested(quint64 title_id);

protected:
    void resizeEvent(QResizeEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    using Outcome = QtCommon::SaveBackups::Outcome;
    using Version = QtCommon::SaveBackups::Version;

    void Load();
    void Rebuild();
    QWidget* MakeCurrent();
    QWidget* MakeVersion(const Version& version, bool first);
    QWidget* MakeCopy();
    QWidget* MakeDelete();
    bool CanChange() const;

    void OpenFolder();
    void BackUp();
    void Restore(const Version& version);
    void RestoreNow(const Version& version, bool undo);
    void DeleteSave();
    void CopyToSwitch();
    void ChooseCopyFolder();
    void Rename(const Version& version);
    void SetPinned(const Version& version, bool pinned);
    void DeleteVersion(const Version& version);
    void ShowMenu(Version version, QWidget* button);

    /// Runs the change in the background and shows what is wrong.
    void Change(const QString& text, std::function<Outcome()> work,
                std::function<void(const Outcome&)> done);
    void ShowProblem(const QtCommon::SaveBackups::Error& error, std::function<void()> again);

    const QtCommon::SaveBackups::SaveKey key;
    const QString name;
    SaveState state;
    std::vector<Version> versions;
    /// Versions that turned out to be damaged when they were read.
    std::set<std::string> damaged;
    std::string contents;
    /// What runs now, such as "Restoring…".
    QString progress;
    QString next_focus;
    int request = 0;
    bool loaded = false;
    bool expanded = false;
    bool narrow = false;
    qreal scale = 1.0;
    QVBoxLayout* column;
};

/// All saves of one game: the profile's own and the one that every profile shares.
class GameSaves final : public QWidget {
    Q_OBJECT

public:
    GameSaves(u64 title_id, QString name, std::function<void()> open_new_folder,
              QWidget* parent = nullptr);

signals:
    void FoldersRequested();
    void PlayRequested(quint64 title_id);

private:
    void Add(const QtCommon::SaveBackups::SaveKey& key);

    const QString name;
    const std::function<void()> open_new_folder;
    QVBoxLayout* column;
};

/// Settings → Saves → Backups and folder
class SaveFolders final : public QWidget {
    Q_OBJECT

public:
    /// `move_saves` changes the save folder.
    explicit SaveFolders(QAbstractButton* move_saves, QWidget* parent = nullptr);

    static QString SearchText();
    /// Shows the save folder after it changed.
    void Refresh();

protected:
    void showEvent(QShowEvent* event) override;

private:
    void MoveBackups();

    int request = 0;
    qreal scale = 1.0;
    QLabel* used;
    QLabel* saves_detail;
    QLabel* backups_detail;
    QVBoxLayout* drives;
    QWidget* orphans;
    QLabel* orphans_detail;
    Spotlight::PillButton* free_up;
    QAbstractButton* move_saves;
    Spotlight::PillButton* move_backups;
};

/// What the player wants when the save folder is missing.
enum class MissingSaves { LookAgain, ChooseFolder, PlayAnyway, Cancel };
MissingSaves AskAboutMissingSaves(QWidget* parent, const QString& folder);
/// For a save folder that works, but couldn't be stored in the settings.
void TellFolderNotStored(QWidget* parent);
