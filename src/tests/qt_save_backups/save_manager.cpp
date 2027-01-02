// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <fstream>
#include <thread>

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "lichii/save_manager.h"
#include "qt_common/config/uisettings.h"

namespace fs = std::filesystem;
namespace Files = FrontendCommon::SaveFiles;
namespace Backups = QtCommon::SaveBackups;

class SaveManagerTest final : public QObject {
    Q_OBJECT

private slots:
    void cancelReachesEveryEndedSession() {
        QTemporaryDir directory;
        const fs::path root{directory.path().toStdU16String()};
        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, root);
        fs::create_directories(root / "nand");
        Common::FS::SetEdenPath(Common::FS::EdenPath::SaveDir, root / "nand");
        std::atomic_int waiting{0};
        std::atomic_bool release{false};
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step == "wrote the backup") {
                ++waiting;
                while (!release) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        });

        // Runs once the manager has waited for its workers.
        SCOPE_EXIT {
            Files::SetStepHookForTest({});
        };
        SaveManager manager{nullptr};
        SCOPE_EXIT {
            release = true;
        };
        int cancelled = 0;
        connect(&manager, &SaveManager::PlayBackupFinished, this,
                [&cancelled](const Backups::PlayReport& report, bool) {
                    for (const auto& [save, error] : report.failed) {
                        cancelled += error.code == Backups::ErrorCode::Cancelled;
                    }
                });
        QSignalSpy idle(&manager, &SaveManager::Idle);
        constexpr std::array<u64, 2> titles{0x0400F2C0115B6000, 0x0100000000010000};
        for (std::size_t i = 0; i < titles.size(); ++i) {
            QCOMPARE(manager.BeginPlay(titles[i]), QString{});
            QVERIFY(manager.Session()->WaitForCopy(std::chrono::seconds(30)));
            const auto save =
                Files::FindSave(root / "nand", {titles[i], "00112233445566778899AABBCCDDEEFF"});
            fs::create_directories(save);
            std::ofstream(save / "a.sav") << "progress";
            manager.EndPlay();
            QTRY_COMPARE(waiting.load(), static_cast<int>(i) + 1);
        }
        manager.Cancel();
        release = true;
        QVERIFY(idle.wait(30'000));
        QCOMPARE(cancelled, 2);
    }

    void otherGameDoesNotStopABackup() {
        QTemporaryDir directory;
        const fs::path root{directory.path().toStdU16String()};
        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, root);
        fs::create_directories(root / "nand");
        Common::FS::SetEdenPath(Common::FS::EdenPath::SaveDir, root / "nand");
        std::atomic_bool copying{false};
        std::atomic_bool release{false};
        // Runs once the manager has waited for its workers.
        SCOPE_EXIT {
            Files::SetStepHookForTest({});
        };
        SaveManager manager{nullptr};
        SCOPE_EXIT {
            release = true;
        };
        std::size_t made = 0;
        connect(&manager, &SaveManager::PlayBackupFinished, this,
                [&made](const Backups::PlayReport& report, bool) { made += report.made.size(); });
        QSignalSpy idle(&manager, &SaveManager::Idle);

        constexpr u64 first = 0x0400F2C0115B6000;
        QCOMPARE(manager.BeginPlay(first), QString{});
        QVERIFY(manager.Session()->WaitForCopy(std::chrono::seconds(30)));
        const auto save =
            Files::FindSave(root / "nand", {first, "00112233445566778899AABBCCDDEEFF"});
        fs::create_directories(save);
        std::ofstream(save / "a.sav") << "progress";
        Files::SetStepHookForTest([&](std::string_view step) {
            while (step == "copied" && !release) {
                copying = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        manager.EndPlay();
        QTRY_VERIFY(copying.load());

        const auto start = std::chrono::steady_clock::now();
        QCOMPARE(manager.BeginPlay(0x0100000000010000), QString{});
        QVERIFY(std::chrono::steady_clock::now() - start < std::chrono::seconds(5));
        release = true;
        QVERIFY(idle.wait(30'000));
        QCOMPARE(made, std::size_t{1});
        manager.AbortPlay();
    }

    void backupFolderThatCantBeStored() {
        QTemporaryDir directory;
        const fs::path root{directory.path().toStdU16String()};
        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, root);
        fs::create_directories(root / "config");
        Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, root / "config");
        auto& setting = UISettings::values.save_backup_folder;
        const auto original = setting.GetValue();
        SCOPE_EXIT {
            setting = original;
        };
        const auto before = Common::FS::PathToUTF8String(root / "before");
        const auto after = Common::FS::PathToUTF8String(root / "after");
        setting = before;
        SaveManager manager{nullptr};
        bool works = false;
        std::vector<std::string> stored;
        manager.store_settings = [&] {
            stored.push_back(setting.GetValue());
            return works;
        };
        const auto error = manager.SetBackupFolder(root / "after");
        QVERIFY(error.code == Backups::ErrorCode::WriteFailed);
        QVERIFY(!SaveManager::Explain(error).isEmpty());
        QCOMPARE(setting.GetValue(), before);
        QVERIFY(stored == (std::vector{after, before}));

        works = true;
        QVERIFY(!manager.SetBackupFolder(root / "after"));
        QCOMPARE(setting.GetValue(), after);
        QCOMPARE(stored.back(), after);
    }

    void readsSavesAndTheirBackups() {
        QTemporaryDir directory;
        const fs::path root{directory.path().toStdU16String()};
        const std::string owner{"00112233445566778899AABBCCDDEEFF"};
        const Backups::Folders folders{root / "state", root / "backups"};
        fs::create_directories(folders.backups);
        const Files::SaveKey key{0x0400F2C0115B6000, owner};
        const Files::Save save{key, Files::FindSave(root / "nand", key)};
        const auto read = [&] { return ReadSaves(folders, root / "nand", owner); };
        QVERIFY(read().empty());
        fs::create_directories(save.path);
        std::ofstream(save.path / "a.sav") << "progress";
        QCOMPARE(read().size(), std::size_t{1});
        QVERIFY(!read()[0].has_versions);
        QVERIFY(!Backups::BackUp(folders, save, "named").error);
        QVERIFY(read()[0].backed_up);

        fs::rename(save.path / "a.sav", save.path / "b.sav");
        QVERIFY(!read()[0].backed_up);

        // A save that is gone stays in the list, even if its backups are damaged.
        fs::remove_all(save.path);
        QCOMPARE(read().size(), std::size_t{1});
        QVERIFY(read()[0].latest.has_value());
        for (const auto& entry : fs::recursive_directory_iterator(folders.backups)) {
            if (entry.path().extension() == ".zip") {
                fs::resize_file(entry.path(), 10);
            }
        }
        const auto states = read();
        QCOMPARE(states.size(), std::size_t{1});
        QVERIFY(!states[0].exists);
        QVERIFY(!states[0].latest);
        QVERIFY(states[0].has_versions);
        QVERIFY(!states[0].backed_up);
    }

    void findsTheBackupsOfASaveThatMoved() {
        QTemporaryDir directory;
        const fs::path root{directory.path().toStdU16String()};
        const std::string owner{"00112233445566778899AABBCCDDEEFF"};
        const Backups::Folders folders{root / "state", root / "backups"};
        fs::create_directories(folders.backups);
        const auto user = root / "nand" / "user" / "save";
        const auto older = user / "0000000000000000" / owner / "0400F2C0115B6001";
        const auto newer =
            user / "account" / "ffeeddccbbaa99887766554433221100" / "0400F2C0115B6000" / "0";
        fs::create_directories(older);
        std::ofstream(older / "a.sav") << "progress";
        const Files::Save before{{0x0400F2C0115B6001, owner}, older};
        QVERIFY(!Backups::BackUp(folders, before, "older").error);
        fs::create_directories(newer.parent_path());
        fs::rename(older, newer);

        // One save, with the backups it has.
        auto states = ReadSaves(folders, root / "nand", owner);
        QCOMPARE(states.size(), std::size_t{1});
        QVERIFY(states[0].exists);
        QVERIFY(states[0].backed_up);

        // Backups under both ids stay within reach, and neither says that the save is gone.
        const Files::SaveKey key{0x0400F2C0115B6000, owner};
        QVERIFY(!Backups::BackUp(folders, {key, newer}, "newer").error);
        states = ReadSaves(folders, root / "nand", owner);
        QCOMPARE(states.size(), std::size_t{2});
        QVERIFY(states[0].exists && states[1].exists);
    }

    void findsTheSaveThatABackupBelongsTo() {
        QTemporaryDir directory;
        const fs::path root{directory.path().toStdU16String()};
        const std::string owner{"00112233445566778899AABBCCDDEEFF"};
        const std::string other{"FFEEDDCCBBAA99887766554433221100"};
        constexpr u64 Base = 0x0400F2C0115B6000;
        const auto find = [&](bool in_library = true) {
            return FindSaveOf(root, Base, owner,
                              in_library ? std::set<u64>{Base | 1} : std::set<u64>{});
        };
        const auto make = [&root](u64 title, const std::string& whose, bool used) {
            const auto save =
                root / "user" / "save" / "0000000000000000" / whose / fmt::format("{:016X}", title);
            fs::create_directories(save);
            if (used) {
                std::ofstream(save / "a.sav") << "progress";
            }
        };
        // Without a save, it goes where the game looks for it.
        QCOMPARE(find().title_id, Base | 1);
        QCOMPARE(find(false).title_id, Base);

        make(Base, other, true);
        make(Base + 0x1000, owner, true);
        QCOMPARE(find().title_id, Base | 1);
        QCOMPARE(find().owner, owner);
        // An empty one under the other id isn't where the game looks.
        make(Base, owner, false);
        QCOMPARE(find().title_id, Base | 1);

        // The one with progress counts, whatever its id.
        make(Base | 1, owner, false);
        make(Base, owner, true);
        QCOMPARE(find().title_id, Base);
        QCOMPARE(FindSaveOf(root, Base | 1, owner, {Base | 1}).title_id, Base);
        make(Base | 1, owner, true);
        QCOMPARE(find().title_id, Base | 1);

        // The games of a collection have such ids too, and each has its own save.
        const std::set<u64> collection{Base, Base | 1, Base | 2};
        QCOMPARE(FindSaveOf(root, Base | 2, owner, collection).title_id, Base | 2);
        QCOMPARE(FindSaveOf(root, Base, owner, collection).title_id, Base);
    }
};

QTEST_GUILESS_MAIN(SaveManagerTest)

#include "save_manager.moc"

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif
