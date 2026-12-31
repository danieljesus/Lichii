// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QDeadlineTimer>
#include <QSemaphore>
#include <QSortFilterProxyModel>
#include <QStandardItemModel>
#include <QTest>
#include <QTreeView>

#include "lichii/multiplayer/lobby_p.h"
#include "lichii/multiplayer/room_join.h"

namespace {

// A stand-in for the lobby's proxy: top-level rows pass when their text matches, child rows
// (the description and the expanded member list) always pass, like the lobby's own filter.
class RoomProxy : public QSortFilterProxyModel {
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;

    bool filterAcceptsRow(int row, const QModelIndex& parent) const override {
        if (parent.isValid()) {
            return true;
        }
        return sourceModel()
            ->index(row, 0, parent)
            .data()
            .toString()
            .contains(filterRegularExpression());
    }
};

QStandardItem* Room(const QString& name, int children) {
    auto* room = new QStandardItem(name);
    for (int i = 0; i < children; ++i) {
        room->appendRow(new QStandardItem(QStringLiteral("child")));
    }
    return room;
}

} // namespace

class LobbySpanTest : public QObject {
    Q_OBJECT

private slots:
    void PendingJoinRejectsAnotherAttemptUntilTimeout() {
        Multiplayer::RoomJoin join;
        QFutureWatcher<void> watcher;
        QSemaphore timeout;
        int attempts = 0;
        QVERIFY(join.Start([&] {
            timeout.acquire();
            ++attempts;
        }, &watcher));
        const bool busy = join.Busy();
        const bool duplicate = join.Start([] {});
        timeout.release();
        watcher.waitForFinished();
        QVERIFY(busy);
        QVERIFY(!duplicate);
        QVERIFY(!join.Busy());
        QVERIFY(join.Start([&] { ++attempts; }, &watcher));
        watcher.waitForFinished();
        QCOMPARE(attempts, 2);
    }

    void ShutdownDrainsJoinAndRejectsLateAttempts() {
        Multiplayer::RoomJoin join;
        QSemaphore started;
        QFutureWatcher<void> watcher;
        bool canceled = false;
        QVERIFY(join.Start([&](QPromise<void>& promise) {
            started.release();
            QDeadlineTimer deadline{2000};
            while (!promise.isCanceled() && !deadline.hasExpired()) {
                QThread::msleep(1);
            }
            canceled = promise.isCanceled();
        }, &watcher));
        started.acquire();
        join.Close();
        const bool drained = watcher.isFinished();
        watcher.waitForFinished();
        QVERIFY(drained);
        QVERIFY(canceled);
        QVERIFY(!join.Start([] {}));
    }

    // Hosts put spaces before a game's name to sort first. The name shows without them, so every
    // row starts at the same place, and the order stays the host's.
    void PaddedGameNamesLineUp() {
        const LobbyItemGame padded{0, QStringLiteral("      Mario Kart 8 Deluxe"), QIcon{}};
        const LobbyItemGame plain{0, QStringLiteral("Animal Crossing"), QIcon{}};
        QCOMPARE(padded.data(Qt::DisplayRole).toString(), QStringLiteral("Mario Kart 8 Deluxe"));
        QCOMPARE(plain.data(Qt::DisplayRole).toString(), QStringLiteral("Animal Crossing"));
        QCOMPARE(padded < plain,
                 padded.data(LobbyItemGame::GameNameRole)
                         .toString()
                         .localeAwareCompare(QStringLiteral("Animal Crossing")) < 0);
    }

    // The old loop walked the source model by row number but spanned children under the proxy's
    // indexes: with a filter (or a sort order) applied, visible rooms got no span or another
    // room's span. The spans belong to the rooms the proxy shows.
    void SpansFollowTheVisibleRows() {
        QStandardItemModel model;
        model.appendRow(Room(QStringLiteral("room-a"), 2));
        model.appendRow(Room(QStringLiteral("room-b"), 1));
        model.appendRow(Room(QStringLiteral("room-c"), 0));

        RoomProxy proxy;
        proxy.setSourceModel(&model);
        proxy.setFilterFixedString(QStringLiteral("room-b"));

        QTreeView view;
        view.setModel(&proxy);
        SpanLobbyRows(view, proxy, model);

        const QModelIndex shown = proxy.index(0, 0);
        QCOMPARE(shown.data().toString(), QStringLiteral("room-b"));
        // room-b has one child, and exactly that child is spanned.
        QVERIFY(view.isFirstColumnSpanned(0, shown));
        QVERIFY(!view.isFirstColumnSpanned(1, shown));
    }

    void NothingShownSpansNothing() {
        QStandardItemModel model;
        model.appendRow(Room(QStringLiteral("room-a"), 2));

        RoomProxy proxy;
        proxy.setSourceModel(&model);
        proxy.setFilterFixedString(QStringLiteral("no-such-room"));

        QTreeView view;
        view.setModel(&proxy);
        SpanLobbyRows(view, proxy, model);

        QCOMPARE(proxy.rowCount(), 0);
        QVERIFY(!view.isFirstColumnSpanned(0, QModelIndex()));
    }
};

QTEST_MAIN(LobbySpanTest)
#include "lobby_span.moc"
