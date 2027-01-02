// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <list>
#include <map>
#include <memory>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include <QObject>
#include <QString>

#include "qt_common/util/password_store.h"
#include "qt_common/util/save_sync.h"

class QWidget;

/// Syncs the saves in the background: after Lichii starts, after each game and when the player asks.
class SaveSyncManager final : public QObject {
    Q_OBJECT

public:
    explicit SaveSyncManager(QObject* parent);
    ~SaveSyncManager() override;

    using Error = QtCommon::SaveSync::Error;
    using Item = QtCommon::SaveSync::Item;
    using Settings = QtCommon::SaveSync::Settings;

    static SaveSyncManager* Instance();
    static QString Explain(const Error& error);
    /// The folder or the server.
    static QString PlaceName(const Settings& place);

    /// Call this once, after the settings are read. Sends what could not go up the last time.
    void Start();

    const Settings& Current() const {
        return settings;
    }
    bool ChangeSettings(const Settings& next);

    /// Without a connection this does nothing but remember why.
    void Sync(QtCommon::SaveSync::Direction direction);
    /// Compares without changing anything.
    void Refresh();
    /// Gives up the sync that runs. It goes on the next time.
    void Stop();
    bool IsSyncing() const {
        return syncing;
    }
    /// Also while a save that the player picked comes down.
    bool IsBusy() const {
        return syncing || !choosing.empty();
    }

    /// Looks for a newer save, for a few seconds at most. Returns false if the player doesn't want
    /// to play after all.
    bool BeforePlay(QWidget* parent, u64 title_id);
    /// Shows the versions and carries out the choice. `done` gets how that went, or nothing if the
    /// player decides later. Before a game, the caller shows what went wrong.
    void AskWhichSave(QWidget* parent, const Item& item, bool before_play,
                      std::function<void(std::optional<QtCommon::SaveSync::Error>)> done);

    /// For the server of this place, until Lichii closes.
    void UsePassword(const Settings& place, const QString& password);
    /// Keeps the password in use for the next time, with the system or in a file of its own.
    void KeepPassword(const Settings& place,
                      std::function<void(QtCommon::PasswordStore::Result)> done);
    void ForgetPassword(const Settings& place);

    /// These run on another thread and call `done` on this one.
    std::stop_source Do(std::function<void(std::stop_token)> work, std::function<void()> done);
    void ListRclonePlaces(const Settings& place,
                          std::function<void(Error, std::vector<std::string>)> done);
    void Look(const Settings& place,
              std::function<void(Error, QtCommon::SaveSync::Preview)> done);
    void Connect(const Settings& next, std::function<void(Error)> done);
    void StartAgain(std::function<void(Error)> done);
    std::stop_source Choose(const Item& item, const std::string& contents,
                            std::function<void(Error)> done);

    /// What the last look found.
    const std::vector<Item>& Items() const {
        return items;
    }
    /// Why the last sync stopped.
    const Error& LastError() const {
        return last_error;
    }
    /// Milliseconds since 1970, or 0 if none has finished since Lichii started.
    s64 LastTime() const {
        return last_time;
    }
    /// What goes up or comes down now, or nothing.
    const QString& Progress() const {
        return progress;
    }

signals:
    void Changed();
    /// After a game. `waiting` are the games with two versions.
    void Finished(const Error& error, const QStringList& waiting);
    void Idle();

private:
    struct Job {
        std::thread thread;
        std::stop_source stop;
        std::shared_ptr<std::atomic_bool> finished;
    };
    /// Lets a thread that is stuck on a dead network drive outlive this object.
    struct Link;
    struct Secret;

    std::function<std::optional<QString>()> PasswordOf(const Settings& place) const;
    bool AskPassword(QWidget* parent, const Error& error);
    QtCommon::SaveSync::Context MakeContext(const Settings& place, std::stop_token stop) const;
    void Post(std::function<void()> call);

    Settings settings;
    std::vector<Item> items;
    Error last_error;
    s64 last_time = 0;
    QString progress;
    bool syncing = false;
    /// How often the settings changed.
    u64 changes = 0;
    /// Stops the saves that the player picked, by item.
    std::multimap<std::string, std::stop_source> choosing;
    /// The player chose not to sign in until Lichii starts again.
    bool playing_signed_out = false;
    /// Stops the setup, if syncing is turned off meanwhile.
    std::stop_source connect_stop;
    QtCommon::SaveSync::Direction sync_direction{};
    std::stop_source sync_stop;
    std::optional<QtCommon::SaveSync::Direction> next;
    std::list<Job> jobs;
    std::shared_ptr<Link> link;
    std::shared_ptr<Secret> secret;
};
