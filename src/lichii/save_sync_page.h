// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>

#include <QWidget>

#include "qt_common/util/save_sync.h"

class QVBoxLayout;

/// Settings → Saves → Sync
class SaveSyncPage final : public QWidget {
    Q_OBJECT

public:
    explicit SaveSyncPage(QWidget* parent = nullptr);

    /// The words that the search of the settings finds this page by.
    static QString SearchText();
    struct Server {
        /// Ready to use once the question was answered.
        QString address;
        QString user;
        QString password;
    };
    /// Asks for a server and how to sign in. With `known`, only for the name and the password.
    /// Returns false if the player gives up.
    static bool AskServer(QWidget* parent, const QString& title, const QString& text, bool known,
                          Server& server);

    /// Shows the saves of the profile that is in use now.
    void ShowProfile();

protected:
    void showEvent(QShowEvent* event) override;

private:
    void Rebuild();
    void BuildOff();
    void BuildOn();
    QWidget* MakePlace();
    QWidget* MakeRow(const QtCommon::SaveSync::Item& item, bool first);

    void ChooseFolder();
    /// Asks for the server, the name and the password, or for the last two if syncing is on.
    void EnterServer(QtCommon::SaveSync::Settings next);
    /// Finds rclone and the places it has, and asks for one of them.
    void ChooseRclone();
    void ListRclonePlaces(QtCommon::SaveSync::Settings next);
    void PickRclonePlace(QtCommon::SaveSync::Settings next, const std::vector<std::string>& names);
    /// Returns false if the player gives up.
    bool AskRclonePassword(const QtCommon::SaveSync::Settings& place, const QString& text);
    /// Tries the password that is in use now, and goes on syncing with it.
    void SignIn(const QtCommon::SaveSync::Settings& next);
    /// Keeps the password, the way the player wants it if the system can't, and then goes on.
    void KeepPassword(QtCommon::SaveSync::Settings next,
                      std::function<void(QtCommon::SaveSync::Settings)> go_on);
    void Connect(const QtCommon::SaveSync::Settings& next);
    /// Looks at the place and asks whether to start, with what goes up.
    void Prepare(QtCommon::SaveSync::Settings next);
    void Confirm(QtCommon::SaveSync::Settings next, const QtCommon::SaveSync::Preview& preview,
                 std::size_t saves, u64 bytes);
    void TurnOff();
    void StartAgain();
    void Get(const QtCommon::SaveSync::Item& item);
    void ShowProblem(const QString& title, const QtCommon::SaveSync::Error& error);

    /// What runs now, such as "Looking at the folder…".
    QString busy;
    QtCommon::SaveSync::PlaceKind busy_with{};
    qreal scale = 1.0;
    QVBoxLayout* column;
};
