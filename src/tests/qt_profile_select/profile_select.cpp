// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QTest>
#include <QTimer>
#include <QTreeView>
#include "core/core.h"
#include "core/hle/service/acc/profile_manager.h"
#include "lichii/applets/qt_profile_select.h"

class ProfileSelectTests final : public QObject {
    Q_OBJECT

private slots:
    void stopAndReopen() {
        Core::System system{Service::Account::ProfileStorage::Scratch};
        auto& profiles = system.GetProfileManager();
        const auto second = Common::UUID::MakeRandom();
        QVERIFY(profiles.CreateNewUser(second, std::string{"Second"}).IsSuccess());
        QWidget host;
        host.show();
        std::vector<std::optional<Common::UUID>> replies;
        const auto reply = [&](std::optional<Common::UUID> user) { replies.push_back(user); };
        const auto selector = [&] { return host.findChild<QtProfileSelectionDialog*>(); };

        QtProfileSelector first(host, system);
        first.SelectProfile(reply, {});
        bool was_visible = false;
        QTimer::singleShot(0, &first, [&] {
            was_visible = selector() && selector()->isVisible();
            first.Stop();
        });
        QCoreApplication::sendPostedEvents(&first, QEvent::MetaCall);
        QVERIFY(was_visible);
        QVERIFY(!selector());
        QVERIFY(replies.empty());

        QtProfileSelector pending(host, system);
        pending.SelectProfile(reply, {});
        pending.Stop();
        QCoreApplication::sendPostedEvents(&pending, QEvent::MetaCall);
        QVERIFY(!selector());
        QVERIFY(replies.empty());

        QtProfileSelector exiting(host, system);
        exiting.SelectProfile(reply, {});
        system.SetShuttingDown(true);
        bool opened_during_shutdown = false;
        QTimer::singleShot(0, &exiting, [&] {
            opened_during_shutdown = selector() != nullptr;
            exiting.Stop();
        });
        QCoreApplication::sendPostedEvents(&exiting, QEvent::MetaCall);
        QVERIFY(!opened_during_shutdown);
        QVERIFY(!selector());
        QVERIFY(replies.empty());
        system.SetShuttingDown(false);

        QtProfileSelector next(host, system);
        next.SelectProfile(reply, {});
        next.Close();
        QCoreApplication::sendPostedEvents(&next, QEvent::MetaCall);
        QVERIFY(!selector());
        QVERIFY(replies.empty());

        next.SelectProfile(reply, {});
        QTimer::singleShot(0, &next, [&] {
            auto* dialog = selector();
            QVERIFY(dialog && dialog->isVisible());
            auto* tree = dialog->findChild<QTreeView*>();
            QVERIFY(tree);
            tree->setCurrentIndex(tree->model()->index(1, 0));
            QTest::keyClick(tree, Qt::Key_Return);
        });
        QCoreApplication::sendPostedEvents(&next, QEvent::MetaCall);
        QVERIFY(!selector());
        QCOMPARE(replies.size(), 1U);
        QVERIFY(replies.front() == second);

        next.SelectProfile(reply, {});
        QTimer::singleShot(0, &next, [&] {
            QVERIFY(selector());
            selector()->reject();
        });
        QCoreApplication::sendPostedEvents(&next, QEvent::MetaCall);
        QVERIFY(!selector());
        QCOMPARE(replies.size(), 2U);
        QVERIFY(!replies.back());
    }
};

QTEST_MAIN(ProfileSelectTests)
#include "profile_select.moc"

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif
