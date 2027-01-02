// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>
#include <fmt/format.h>
#include <quazip.h>
#include <quazipfile.h>

#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "common/fs/host_path.h"
#include "common/fs/path_util.h"
#include "common/fs/symlink.h"
#include "qt_common/util/save_backups.h"

namespace fs = std::filesystem;
namespace Files = FrontendCommon::SaveFiles;
namespace Backups = QtCommon::SaveBackups;
using Backups::ErrorCode;
using Backups::Kind;
using Common::FS::NativePath;
using Common::FS::PathUsage;

namespace {

constexpr u64 Title = 0x0400F2C0115B6001;
constexpr std::size_t Keep = 10;
const std::string Mila = "00112233445566778899AABBCCDDEEFF";
const std::string Everyone(32, '0');

/// Every file and folder below a path, with what the files hold.
using Snapshot = std::map<std::string, std::string>;

std::string ReadFile(const fs::path& path) {
    std::ifstream file(NativePath(path), std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

void WriteFile(const fs::path& path, std::string_view data) {
    fs::create_directories(NativePath(path.parent_path(), PathUsage::Tree));
    std::ofstream file(NativePath(path), std::ios::binary);
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
}

Snapshot Read(const fs::path& folder) {
    const auto root = NativePath(folder, PathUsage::Tree);
    Snapshot snapshot;
    if (!fs::exists(root)) {
        return {{"missing", ""}};
    }
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        const auto name = Common::FS::PathToUTF8String(entry.path().lexically_relative(root));
        snapshot[name] = entry.is_directory() ? "folder" : "file " + ReadFile(entry.path());
    }
    return snapshot;
}

struct World {
    explicit World(const fs::path& root)
        : saves{root / "nand"}, folders{root / "state", root / "backups"} {
        fs::create_directories(folders.backups);
    }

    Files::Save SaveOf(const std::string& owner = Mila, u64 title = Title) const {
        const Files::SaveKey key{title, owner};
        return {key, Files::FindSave(saves, key)};
    }

    fs::path saves;
    Backups::Folders folders;
};

void WriteOldSave(const fs::path& save) {
    WriteFile(save / "slot_00" / "progress.sav", std::string(300'000, 'a') + "old");
    WriteFile(save / "slot_00" / "caption.jpg", "old picture");
    WriteFile(save / "only in old.bin", "gone later");
    fs::create_directories(save / "empty folder");
}

void WriteNewSave(const fs::path& save) {
    fs::remove_all(save);
    WriteFile(save / "slot_00" / "progress.sav", std::string(400'000, 'b') + "new");
    WriteFile(save / "slot_00" / "caption.jpg", "new picture");
    WriteFile(save / "slot_01" / "progress.sav", "second slot");
}

std::string Noise(std::size_t size, u32 seed) {
    std::mt19937 random{seed};
    std::string noise(size, '\0');
    for (auto& byte : noise) {
        byte = static_cast<char>(random());
    }
    return noise;
}

/// Damages the files of a version and leaves its list readable.
void DamageFiles(const fs::path& archive) {
    std::fstream file(NativePath(archive), std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(static_cast<std::streamoff>(fs::file_size(NativePath(archive)) / 2));
    file.write("damaged", 7);
}

/// The save under the name it has while it is swapped.
fs::path OldName(const fs::path& save) {
    auto name = fs::path{"."};
    name += save.filename();
    name += ".lichii-old";
    return save.parent_path() / name;
}

/// Runs in a process of its own, which ends at `step` without any cleanup.
int StopAt(const QStringList& arguments) {
    const World world{fs::path{arguments[3].toStdU16String()}};
    const auto step = arguments[4].toStdString();
    Files::SetStepHookForTest([&step](std::string_view reached) {
        if (reached == step) {
            std::_Exit(9);
        }
    });
    if (arguments[2] == QStringLiteral("repair")) {
        return Files::Repair(world.folders.state).empty() ? 0 : 2;
    }
    const auto save = world.SaveOf();
    const auto versions = Backups::List(world.folders, save.key);
    const auto outcome = arguments[2] == QStringLiteral("restore")
                             ? Backups::Restore(world.folders, save, versions.back().id, Keep)
                             : Backups::Delete(world.folders, save, Keep);
    return outcome.error ? 2 : 0;
}

int RunUntil(const QString& action, const fs::path& root, const QString& step) {
    return QProcess::execute(
        QCoreApplication::applicationFilePath(),
        {QStringLiteral("--stop-at"), action, QString::fromStdU16String(root.u16string()), step});
}

QStringList Leftovers(const World& world) {
    QStringList left;
    for (const auto& root : {world.saves, world.folders.backups, world.folders.state}) {
        if (!fs::exists(root)) {
            continue;
        }
        for (const auto& entry : fs::recursive_directory_iterator(root)) {
            const auto name =
                QString::fromStdString(Common::FS::PathToUTF8String(entry.path().filename()));
            if (name.contains(QStringLiteral(".lichii-")) ||
                name.startsWith(QStringLiteral(".work-")) ||
                entry.path().parent_path().filename() == "unfinished") {
                left.append(name);
            }
        }
    }
    return left;
}

} // Anonymous namespace

class SaveBackupsTest final : public QObject {
    Q_OBJECT

private slots:
    void init() {
        directory.emplace();
        QVERIFY(directory->isValid());
        root = fs::path{directory->path().toStdU16String()};
        world.emplace(root);
        save = world->SaveOf();
    }

    void cleanup() {
        Files::SetStepHookForTest({});
        Files::SetSyncHookForTest({});
        world.reset();
        directory.reset();
    }

    void restoreBringsBackEveryByte() {
        WriteOldSave(save.path);
        const auto old = Read(save.path);
        const auto written = fs::last_write_time(save.path / "slot_00" / "progress.sav");
        const auto made = Backups::BackUp(world->folders, save, "Before the last boss");
        QVERIFY(!made.error);
        QCOMPARE(made.version->name, std::string{"Before the last boss"});
        QVERIFY(made.version->pinned);
        QCOMPARE(made.version->files, 3U);

        WriteNewSave(save.path);
        const auto current = Read(save.path);
        const auto restored = Backups::Restore(world->folders, save, made.version->id, Keep);
        QVERIFY(!restored.error);
        QVERIFY(Read(save.path) == old);
        QCOMPARE(
            Files::ToUnixNanoseconds(fs::last_write_time(save.path / "slot_00" / "progress.sav")) /
                1'000'000,
            Files::ToUnixNanoseconds(written) / 1'000'000);

        // The save from before the restore is a version, and leads back.
        QVERIFY(restored.version.has_value());
        QVERIFY(restored.version->kind == Kind::BeforeRestore);
        QVERIFY(!Backups::Restore(world->folders, save, restored.version->id, Keep).error);
        QVERIFY(Read(save.path) == current);
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void deleteLeavesABackup() {
        WriteOldSave(save.path);
        const auto old = Read(save.path);
        const auto deleted = Backups::Delete(world->folders, save, Keep);
        QVERIFY(!deleted.error);
        QVERIFY(!fs::exists(save.path));
        QVERIFY(deleted.version->kind == Kind::BeforeDelete);
        // It is the only copy now, so it can't go.
        QVERIFY(Backups::Remove(world->folders, save, deleted.version->id).code ==
                ErrorCode::LastCopy);
        QVERIFY(!Backups::Restore(world->folders, save, deleted.version->id, Keep).error);
        QVERIFY(Read(save.path) == old);
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void deletedSaveComesBackInItsLayout() {
        // A game with several programs asks for its own id and opens the newer layout first.
        const auto user = NativePath(world->saves, PathUsage::Tree) / "user" / "save";
        const std::vector<std::pair<Files::SaveKey, fs::path>> newer{
            {{0x0400F2C0115B6000, Mila},
             user / "account" / "ffeeddccbbaa99887766554433221100" / "0400F2C0115B6000" / "0"},
            {{0x0400F2C0115B6000, Everyone}, user / "device" / "0400F2C0115B6000" / "0"},
        };
        for (const auto& [key, path] : newer) {
            WriteFile(path / "a", "x");
            const Backups::Save there{key, Files::FindSave(world->saves, key)};
            QVERIFY(there.path == path);
            const auto deleted = Backups::Delete(world->folders, there, Keep);
            QVERIFY(!deleted.error);
            QVERIFY(!fs::exists(path));
            const Backups::Save gone{key, Files::FindSave(world->saves, key)};
            QVERIFY(gone.path == path);
            QVERIFY(!Backups::Restore(world->folders, gone, deleted.version->id, Keep).error);
            QVERIFY(fs::exists(path / "a"));
        }
        QVERIFY(world->SaveOf(Mila, 0x0100000000010000).path ==
                user / "0000000000000000" / Mila / "0100000000010000");
    }

    void failedBackupChangesNothing_data() {
        QTest::addColumn<int>("way");
        QTest::newRow("backup folder missing") << 0;
        QTest::newRow("backup folder read-only") << 1;
        QTest::newRow("save can't be read") << 2;
        QTest::newRow("link in the save") << 3;
        QTest::newRow("save changes during the copy") << 4;
    }

    void failedBackupChangesNothing() {
        QFETCH(const int, way);
        WriteOldSave(save.path);
        const auto version = Backups::BackUp(world->folders, save, {}).version;
        WriteNewSave(save.path);
        const auto locked = save.path / "slot_01" / "progress.sav";
        auto current = Read(save.path);
        ErrorCode expected{};
        std::string id = version->id;
        if (way == 0) {
            fs::rename(world->folders.backups, root / "unplugged");
            expected = ErrorCode::BackupFolderMissing;
        } else if (way == 1) {
#ifdef _WIN32
            QSKIP("Folders have no read-only mode on Windows");
#else
            if (geteuid() == 0) {
                QSKIP("root may write everywhere");
            }
            fs::permissions(world->folders.backups, fs::perms::owner_read | fs::perms::owner_exec);
            expected = ErrorCode::WriteFailed;
#endif
        } else if (way == 2) {
#ifdef _WIN32
            QSKIP("Needs a file without read access");
#else
            if (geteuid() == 0) {
                QSKIP("root may read everything");
            }
            fs::permissions(locked, fs::perms::none);
            expected = ErrorCode::ReadFailed;
#endif
        } else if (way == 3) {
            std::error_code ec;
            fs::create_symlink(root / "elsewhere", save.path / "link", ec);
            if (ec) {
                QSKIP("Links are not allowed here");
            }
            expected = ErrorCode::Unsupported;
        } else {
            Files::SetStepHookForTest([&](std::string_view step) {
                if (step == "copied") {
                    WriteFile(locked, ReadFile(locked) + " and more");
                }
            });
            expected = ErrorCode::SaveChanged;
        }

        const auto deleted = Backups::Delete(world->folders, save, Keep);
        QVERIFY(deleted.error.code == expected);
        if (way != 0) {
            QVERIFY(Backups::Restore(world->folders, save, id, Keep).error.code == expected);
        } else {
            QVERIFY(Backups::Restore(world->folders, save, id, Keep).error);
        }

        std::error_code ec;
        fs::permissions(world->folders.backups, fs::perms::owner_all, ec);
        fs::permissions(locked, fs::perms::owner_read | fs::perms::owner_write, ec);
        if (way == 3) {
            QVERIFY(fs::is_symlink(save.path / "link"));
            fs::remove(save.path / "link");
        }
        if (way == 4) {
            current[Common::FS::PathToUTF8String(fs::path{"slot_01"} / "progress.sav")] =
                "file second slot and more and more";
        }
        QVERIFY(Read(save.path) == current);
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void stoppedChangeLeavesOneWholeSave_data() {
        QTest::addColumn<QString>("action");
        QTest::addColumn<QString>("step");
        for (const auto& step : {"copied", "wrote the backup", "published the backup", "recorded",
                                 "unpacked the version", "moved the old save",
                                 "checked the old save", "swapped", "removed the old save"}) {
            QTest::addRow("restore: %s", step)
                << QStringLiteral("restore") << QString::fromLatin1(step);
            if (std::string_view{step} != "unpacked the version") {
                QTest::addRow("delete: %s", step)
                    << QStringLiteral("delete") << QString::fromLatin1(step);
            }
        }
    }

    void stoppedChangeLeavesOneWholeSave() {
        QFETCH(const QString, action);
        QFETCH(const QString, step);
        WriteOldSave(save.path);
        const auto old = Read(save.path);
        QVERIFY(!Backups::BackUp(world->folders, save, {}).error);
        WriteNewSave(save.path);
        const auto current = Read(save.path);
        const auto after = action == QStringLiteral("restore") ? old : Snapshot{{"missing", ""}};

        QCOMPARE(RunUntil(action, root, step), 9);
        // Even before the repair there is never a mix.
        const auto stopped = Read(save.path);
        QVERIFY(stopped == current || stopped == after || stopped == (Snapshot{{"missing", ""}}));

        QVERIFY(Files::Repair(world->folders.state).empty());
        Backups::CleanUp(world->folders);
        const auto repaired = Read(save.path);
        QVERIFY(repaired == current || repaired == after);
        if (step == QStringLiteral("swapped") || step == QStringLiteral("removed the old save")) {
            QVERIFY(repaired == after);
        }
        if (repaired == after) {
            const auto versions = Backups::List(world->folders, save.key);
            QVERIFY(!Backups::Restore(world->folders, save, versions.front().id, Keep).error);
            QVERIFY(Read(save.path) == current);
        }
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void oldLichiiRanBeforeTheRepair() {
        WriteOldSave(save.path);
        QVERIFY(!Backups::BackUp(world->folders, save, {}).error);
        WriteNewSave(save.path);
        const auto current = Read(save.path);
        QCOMPARE(RunUntil(QStringLiteral("restore"), root, QStringLiteral("moved the old save")),
                 9);
        // A Lichii without this feature makes an empty save when it finds none.
        WriteFile(save.path / ".yuzu_save_size", std::string(16, '\0'));
        QVERIFY(Files::Repair(world->folders.state).empty());
        QVERIFY(Read(save.path) == current);
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void stoppedChangeKeepsWhatNoBackupHas_data() {
        QTest::addColumn<QString>("action");
        QTest::newRow("restore") << QStringLiteral("restore");
        QTest::newRow("delete") << QStringLiteral("delete");
    }

    /// Another program wrote to the save between the safety backup and the stop.
    void stoppedChangeKeepsWhatNoBackupHas() {
        QFETCH(const QString, action);
        WriteOldSave(save.path);
        QVERIFY(!Backups::BackUp(world->folders, save, {}).error);
        WriteNewSave(save.path);
        QCOMPARE(RunUntil(action, root, QStringLiteral("moved the old save")), 9);
        WriteFile(OldName(save.path) / "slot_01" / "progress.sav", "written after the backup");
        const auto changed = Read(OldName(save.path));
        // An older Lichii made a fresh folder, which holds nothing.
        WriteFile(save.path / ".yuzu_save_size", std::string(16, '\0'));
        QVERIFY(Files::Repair(world->folders.state).empty());
        QVERIFY(Read(save.path) == changed);
        QCOMPARE(Leftovers(*world), QStringList{});

        // With progress in the fresh folder neither of the two may go.
        QCOMPARE(RunUntil(action, root, QStringLiteral("moved the old save")), 9);
        WriteFile(OldName(save.path) / "slot_01" / "progress.sav", "written after that backup");
        const auto again = Read(OldName(save.path));
        WriteFile(save.path / "played.sav", "since then");
        const auto played = Read(save.path);
        QVERIFY(Files::Repair(world->folders.state).empty());
        QVERIFY(Read(save.path) == played);
        QVERIFY(Read(OldName(save.path)) == again);
    }

    void playedOnAfterAStoppedChange() {
        WriteOldSave(save.path);
        QVERIFY(!Backups::BackUp(world->folders, save, {}).error);
        WriteNewSave(save.path);
        QCOMPARE(RunUntil(QStringLiteral("restore"), root, QStringLiteral("moved the old save")),
                 9);
        WriteFile(save.path / "played.sav", "since then");
        const auto played = Read(save.path);
        // The repair stops as well, when it has removed a part of the old save.
        QCOMPARE(
            RunUntil(QStringLiteral("repair"), root, QStringLiteral("repair removes the old save")),
            9);
        fs::remove_all(OldName(save.path) / "slot_00");
        // The backup has exactly what the old save held, so nothing is lost with it.
        QVERIFY(Files::Repair(world->folders.state).empty());
        QVERIFY(Read(save.path) == played);
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void repairHoldsTheBackupItReliesOn() {
        WriteOldSave(save.path);
        QVERIFY(!Backups::BackUp(world->folders, save, {}).error);
        WriteNewSave(save.path);
        QCOMPARE(RunUntil(QStringLiteral("restore"), root, QStringLiteral("moved the old save")),
                 9);
        const auto safety = Backups::Latest(world->folders, save.key)->id;
        WriteFile(save.path / "played.sav", "since then");
        std::thread other;
        std::atomic_bool ended{false};
        bool there = false;
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step != "repair removes the old save") {
                return;
            }
            other = std::thread([&] {
                void(Backups::Remove(world->folders, save, safety));
                ended = true;
            });
            for (int i = 0; i < 50 && !ended; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            there = fs::exists(Archive(safety));
        });
        QVERIFY(Files::Repair(world->folders.state).empty());
        QVERIFY(other.joinable());
        other.join();
        QVERIFY(there);
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void stoppedRepairNeverPutsBackAPart() {
        WriteOldSave(save.path);
        QVERIFY(!Backups::BackUp(world->folders, save, {}).error);
        const auto old = Read(save.path);
        for (const auto* const step : {"moved the old save", "checked the old save"}) {
            QCOMPARE(RunUntil(QStringLiteral("delete"), root, QString::fromLatin1(step)), 9);
            if (RunUntil(QStringLiteral("repair"), root,
                         QStringLiteral("repair removes the old save")) == 9) {
                fs::remove_all(OldName(save.path) / "slot_00");
                QVERIFY(Files::Repair(world->folders.state).empty());
            }
            const auto repaired = Read(save.path);
            QVERIFY(repaired == old || repaired == (Snapshot{{"missing", ""}}));
            QCOMPARE(Leftovers(*world), QStringList{});
        }
    }

    void recordStaysWhenTheSaveCantBePutBack() {
        WriteOldSave(save.path);
        const auto id = Backups::BackUp(world->folders, save, {}).version->id;
        WriteNewSave(save.path);
        const auto current = Read(save.path);
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step == "checked the old save") {
                WriteFile(save.path / "in the way", "another program");
            }
        });
        QVERIFY(Backups::Restore(world->folders, save, id, Keep).error.code ==
                ErrorCode::Unfinished);
        QVERIFY(Read(OldName(save.path)) == current);
        QVERIFY(!fs::is_empty(world->folders.state / "unfinished"));
        Files::SetStepHookForTest({});

        fs::remove_all(save.path);
        QVERIFY(Files::Repair(world->folders.state).empty());
        QVERIFY(Read(save.path) == current);
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void repairReadsTheRecordAgain() {
        WriteOldSave(save.path);
        QVERIFY(!Backups::BackUp(world->folders, save, {}).error);
        WriteNewSave(save.path);
        const auto current = Read(save.path);
        QCOMPARE(RunUntil(QStringLiteral("delete"), root, QStringLiteral("checked the old save")),
                 9);
        // Before the repair has the lock, another window undoes that delete, and its restore stops.
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step != "found a record") {
                return;
            }
            fs::rename(OldName(save.path), save.path);
            fs::remove_all(world->folders.state / "unfinished");
            QCOMPARE(
                RunUntil(QStringLiteral("restore"), root, QStringLiteral("checked the old save")),
                9);
        });
        QVERIFY(Files::Repair(world->folders.state).empty());
        QVERIFY(Read(save.path) == current);
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void failedSyncChangesNothing_data() {
        QTest::addColumn<bool>("restore");
        QTest::addColumn<bool>("once");
        QTest::newRow("restore, one fails") << true << true;
        QTest::newRow("restore, the rest fails") << true << false;
        QTest::newRow("delete, one fails") << false << true;
        QTest::newRow("delete, the rest fails") << false << false;
    }

    /// Lets each sync of a change fail in turn.
    void failedSyncChangesNothing() {
        QFETCH(const bool, restore);
        QFETCH(const bool, once);
        int failures = 0;
        for (int failing = 0;; ++failing) {
            const auto here = root / std::to_string(failing);
            const World small{here};
            const auto target = small.SaveOf();
            WriteOldSave(target.path);
            const auto old = Read(target.path);
            const auto id = Backups::BackUp(small.folders, target, {}).version->id;
            WriteNewSave(target.path);
            const auto current = Read(target.path);
            const auto after = restore ? old : Snapshot{{"missing", ""}};

            int syncs = 0;
            bool failed = false;
            bool swapped = false;
            bool swapped_anyway = false;
            Files::SetSyncHookForTest([&](const fs::path&, bool) {
                const int number = syncs++;
                if (number != failing && (once || number < failing)) {
                    return 0;
                }
                failed = true;
                return EIO;
            });
            Files::SetStepHookForTest([&](std::string_view step) {
                if (step == "swapped") {
                    swapped = true;
                    swapped_anyway = failed;
                }
            });
            const auto outcome = restore ? Backups::Restore(small.folders, target, id, Keep)
                                         : Backups::Delete(small.folders, target, Keep);
            Files::SetSyncHookForTest({});
            Files::SetStepHookForTest({});
            // Nothing counts as done before the disk has it.
            QVERIFY(!swapped_anyway);
            QCOMPARE(static_cast<bool>(outcome.error), !swapped);
            QVERIFY(Read(target.path) == (swapped ? after : current));
            QVERIFY(Files::Repair(small.folders.state).empty());
            QVERIFY(Read(target.path) == (swapped ? after : current));
            QCOMPARE(Leftovers(small), QStringList{});
            if (!failed) {
                break;
            }
            failures += outcome.error ? 1 : 0;
        }
        // The ZIP, its three folders, the record twice with its folder, and the swap itself.
        QVERIFY(failures >= 6);
    }

    /// A new folder is gone after a power cut if the one it is in wasn't synced.
    void newFoldersLast() {
        const Backups::Folders folders{root / "user" / "state", root / "drive" / "backups"};
        fs::create_directories(folders.backups);
        WriteOldSave(save.path);
        const auto id = Backups::BackUp(folders, save, {}).version->id;
        std::set<fs::path> synced;
        Files::SetSyncHookForTest([&](const fs::path& path, bool folder) {
            if (folder) {
                synced.insert(path);
            }
            return 0;
        });
        std::set<fs::path> before_change;
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step == "moved the old save" || step == "unpacked the version") {
                before_change = synced;
            }
        });
        const auto versions = Archive(id, folders).parent_path();
        QVERIFY(!Backups::Delete(folders, save, Keep).error);
        for (const auto& folder :
             {versions, versions.parent_path(), folders.backups, root / "drive",
              folders.state / "unfinished", folders.state, root / "user"}) {
            QVERIFY2(before_change.contains(folder), folder.string().c_str());
        }

        fs::remove_all(world->saves / "user");
        synced.clear();
        QVERIFY(!Backups::Restore(folders, save, id, Keep).error);
        const auto last = NativePath(root, PathUsage::Tree);
        for (auto folder = NativePath(save.path, PathUsage::Tree).parent_path(); folder != last;
             folder = folder.parent_path()) {
            QVERIFY2(before_change.contains(folder), folder.string().c_str());
        }
    }

    void restoreToAMissingDriveFails() {
        WriteOldSave(save.path);
        const auto id = Backups::BackUp(world->folders, save, {}).version->id;
#ifdef _WIN32
        fs::path drive;
        for (char letter = 'Z'; letter > 'C' && drive.empty(); --letter) {
            const fs::path candidate{std::string{letter} + ":/"};
            if (std::error_code ec; !fs::exists(candidate, ec)) {
                drive = candidate;
            }
        }
        QVERIFY(!drive.empty());
#else
        const fs::path drive{"/proc/no such drive"};
#endif
        const auto gone = Files::Save{save.key, Files::FindSave(drive / "nand", save.key)};
        QVERIFY(Backups::Restore(world->folders, gone, id, Keep).error.code ==
                ErrorCode::WriteFailed);
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void relativeBackupFolderWorks() {
        const auto before = fs::current_path();
        fs::current_path(root);
        const Backups::Folders folders{world->folders.state, "backups"};
        WriteOldSave(save.path);
        const auto error = Backups::BackUp(folders, save, {}).error;
        fs::current_path(before);
        QVERIFY(!error);
    }

    void foldersThatCantBeSynced() {
        // As on some network drives. Backups work there all the same.
        Files::SetSyncHookForTest([](const fs::path&, bool folder) { return folder ? EINVAL : 0; });
        WriteOldSave(save.path);
        const auto old = Read(save.path);
        const auto made = Backups::BackUp(world->folders, save, {});
        QVERIFY(!made.error);
        WriteNewSave(save.path);
        QVERIFY(!Backups::Restore(world->folders, save, made.version->id, Keep).error);
        QVERIFY(Read(save.path) == old);
        QVERIFY(!Backups::Delete(world->folders, save, Keep).error);
        QVERIFY(!fs::exists(save.path));
        fs::create_directories(root / "new place");
        QVERIFY(
            !Backups::Move(world->folders, root / "new place", [] { return Backups::Error{}; }));
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void safetyBackupStaysDuringTheChange_data() {
        QTest::addColumn<bool>("restore");
        QTest::addColumn<bool>("free_up");
        QTest::newRow("restore, remove") << true << false;
        QTest::newRow("restore, free up") << true << true;
        QTest::newRow("delete, remove") << false << false;
        QTest::newRow("delete, free up") << false << true;
    }

    void safetyBackupStaysDuringTheChange() {
        QFETCH(const bool, restore);
        QFETCH(const bool, free_up);
        WriteNewSave(save.path);
        const auto safety = Backups::BackUpChanged(world->folders, save, Keep).version->id;
        const auto current = Read(save.path);
        WriteOldSave(save.path);
        const auto newest = Backups::BackUpChanged(world->folders, save, Keep).version->id;
        // The same as the older of the two versions, which Free up space may remove.
        QVERIFY(!Backups::Restore(world->folders, save, safety, Keep).error);
        QVERIFY(Read(save.path) == current);

        std::thread other;
        std::atomic_bool ended{false};
        bool there = false;
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step == "recorded") {
                other = std::thread([&] {
                    void(free_up ? Backups::FreeUp(world->folders)
                                 : Backups::Remove(world->folders, save, safety));
                    ended = true;
                });
                for (int i = 0; i < 50 && !ended; ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            } else if (step == "swapped") {
                there = fs::exists(Archive(safety));
            }
        });
        const auto outcome = restore ? Backups::Restore(world->folders, save, newest, Keep)
                                     : Backups::Delete(world->folders, save, Keep);
        other.join();
        QVERIFY(!outcome.error);
        QCOMPARE(outcome.version->id, safety);
        QVERIFY(there);
    }

    void gameDoesNotStartWithAnUnfinishedSave() {
#ifdef _WIN32
        QSKIP("Needs a folder without write access");
#else
        if (geteuid() == 0) {
            QSKIP("root may write everywhere");
        }
        WriteOldSave(save.path);
        QVERIFY(!Backups::BackUp(world->folders, save, {}).error);
        WriteNewSave(save.path);
        QCOMPARE(RunUntil(QStringLiteral("restore"), root, QStringLiteral("moved the old save")),
                 9);
        fs::permissions(save.path.parent_path(), fs::perms::owner_read | fs::perms::owner_exec);
        std::unique_ptr<Backups::PlaySession> session;
        const auto error = Backups::PlaySession::Begin(SessionOptions(), {}, session);
        QVERIFY(error.code == ErrorCode::Unfinished);
        QVERIFY(session == nullptr);
        fs::permissions(save.path.parent_path(), fs::perms::owner_all);
        QVERIFY(!Backups::PlaySession::Begin(SessionOptions(), {}, session));
        QVERIFY(fs::exists(save.path / "slot_01"));
#endif
    }

    void writeFailsHalfway() {
#ifdef _WIN32
        QSKIP("Needs a file size limit");
#else
        WriteOldSave(save.path);
        const auto id = Backups::BackUp(world->folders, save, {}).version->id;
        WriteNewSave(save.path);
        const auto current = Read(save.path);
        rlimit before{};
        getrlimit(RLIMIT_FSIZE, &before);
        std::signal(SIGXFSZ, SIG_IGN);
        for (const rlim_t limit : {rlim_t{100}, rlim_t{100'000}, rlim_t{350'000}}) {
            const rlimit small{limit, before.rlim_max};
            setrlimit(RLIMIT_FSIZE, &small);
            const auto restored = Backups::Restore(world->folders, save, id, Keep);
            const auto deleted = Backups::Delete(world->folders, save, Keep);
            setrlimit(RLIMIT_FSIZE, &before);
            QVERIFY(restored.error);
            QVERIFY(deleted.error);
            QVERIFY(Read(save.path) == current);
            QCOMPARE(Backups::List(world->folders, save.key).size(), std::size_t{1});
            QCOMPARE(Leftovers(*world), QStringList{});
        }
#endif
    }

    /// Set LICHII_SMALL_DISK to an empty disk of 8 MB.
    void fullDisk() {
        const auto disk = qEnvironmentVariable("LICHII_SMALL_DISK");
        if (disk.isEmpty()) {
            QSKIP("Set LICHII_SMALL_DISK to run this");
        }
        const fs::path small{disk.toStdU16String()};
        const World full{small};
        const auto on_disk = full.SaveOf();
        std::string noise(1'500'000, '\0');
        for (auto& c : noise) {
            c = static_cast<char>(std::rand());
        }
        WriteFile(on_disk.path / "first.sav", noise);
        const auto made = Backups::BackUp(full.folders, on_disk, {});
        QVERIFY(!made.error);
        std::ranges::reverse(noise);
        WriteFile(on_disk.path / "first.sav", noise);
        const auto current = Read(on_disk.path);
        const auto free = fs::space(small).available;
        WriteFile(small / "ballast", std::string(free - 2'000'000, 'x'));

        const auto deleted = Backups::Delete(full.folders, on_disk, Keep);
        QVERIFY(deleted.error.code == ErrorCode::NoRoom);
        QVERIFY(deleted.error.first > deleted.error.second);
        QVERIFY(Backups::Restore(full.folders, on_disk, made.version->id, Keep).error.code ==
                ErrorCode::NoRoom);
        QVERIFY(Read(on_disk.path) == current);
        QCOMPARE(Leftovers(full), QStringList{});
        fs::remove(small / "ballast");
    }

    void saveInUseStays() {
        WriteOldSave(save.path);
        const auto id = Backups::BackUp(world->folders, save, {}).version->id;
        WriteNewSave(save.path);
        const auto current = Read(save.path);
#ifdef _WIN32
        // A program that reads the file keeps its folder from being renamed.
        std::ifstream open(save.path / "slot_01" / "progress.sav", std::ios::binary);
#else
        if (geteuid() == 0) {
            QSKIP("root may write everywhere");
        }
        const auto parent = save.path.parent_path();
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step == "recorded" || step == "unpacked the version") {
                fs::permissions(parent, fs::perms::owner_read | fs::perms::owner_exec);
            }
        });
#endif
        const auto deleted = Backups::Delete(world->folders, save, Keep);
        QVERIFY(deleted.error.code == ErrorCode::SaveInUse);
#ifndef _WIN32
        fs::permissions(parent, fs::perms::owner_all);
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step == "unpacked the version") {
                fs::permissions(parent, fs::perms::owner_read | fs::perms::owner_exec);
            }
        });
#endif
        const auto restored = Backups::Restore(world->folders, save, id, Keep);
        QVERIFY(restored.error.code == ErrorCode::SaveInUse);
#ifndef _WIN32
        fs::permissions(parent, fs::perms::owner_all);
#endif
        QVERIFY(Read(save.path) == current);
        QVERIFY(Files::Repair(world->folders.state).empty());
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void changeDuringTheSwapIsKept() {
        WriteOldSave(save.path);
        const auto id = Backups::BackUp(world->folders, save, {}).version->id;
        WriteNewSave(save.path);
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step == "unpacked the version") {
                WriteFile(save.path / "slot_02" / "progress.sav", "from another program");
            }
        });
        const auto restored = Backups::Restore(world->folders, save, id, Keep);
        QVERIFY(restored.error.code == ErrorCode::SaveChanged);
        QCOMPARE(ReadFile(save.path / "slot_02" / "progress.sav"),
                 std::string{"from another program"});
        QCOMPARE(ReadFile(save.path / "slot_00" / "caption.jpg"), std::string{"new picture"});
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void damagedVersionIsRefused() {
        WriteOldSave(save.path);
        std::string noise(100'000, '\0');
        for (auto& c : noise) {
            c = static_cast<char>(std::rand());
        }
        WriteFile(save.path / "slot_00" / "progress.sav", noise);
        const auto id = Backups::BackUp(world->folders, save, {}).version->id;
        WriteNewSave(save.path);
        const auto current = Read(save.path);
        const auto archive = Archive(id);
        const auto whole = ReadFile(archive);

        auto flipped = whole;
        flipped[whole.size() / 2] ^= 0x40;
        WriteFile(archive, flipped);
        const auto one = Backups::Restore(world->folders, save, id, Keep);
        QVERIFY(one.error.code == ErrorCode::Damaged);
        QCOMPARE(one.error.first, u64{1});
        QCOMPARE(one.error.second, u64{3});

        WriteFile(archive, whole.substr(0, whole.size() / 2));
        QVERIFY(Backups::List(world->folders, save.key).front().damaged);
        QVERIFY(Backups::Restore(world->folders, save, id, Keep).error.code == ErrorCode::Damaged);
        QVERIFY(Read(save.path) == current);
        // Only the failed version is there: a refused restore makes no extra backups.
        QCOMPARE(Backups::List(world->folders, save.key).size(), std::size_t{1});
    }

    void nothingChangesWhileTheGameRuns() {
        WriteOldSave(save.path);
        const auto id = Backups::BackUp(world->folders, save, {}).version->id;
        std::unique_ptr<Backups::PlaySession> session;
        QVERIFY(!Backups::PlaySession::Begin(SessionOptions(), {}, session));
        QVERIFY(session->WaitForCopy(std::chrono::seconds(30)));
        for (const auto& owner : {Mila, Everyone}) {
            const auto any = world->SaveOf(owner);
            QVERIFY(Backups::BackUp(world->folders, any, {}).error.code == ErrorCode::GameRunning);
            QVERIFY(Backups::BackUpChanged(world->folders, any, Keep).error.code ==
                    ErrorCode::GameRunning);
            QVERIFY(Backups::Restore(world->folders, any, id, Keep).error.code ==
                    ErrorCode::GameRunning);
            QVERIFY(Backups::Delete(world->folders, any, Keep).error.code ==
                    ErrorCode::GameRunning);
        }
        // The same in another window, and until that window is gone, however it goes.
        std::unique_ptr<Backups::PlaySession> second;
        QVERIFY(!Backups::PlaySession::Begin(SessionOptions(), {}, second));
        session->Finish();
        session.reset();
        QVERIFY(Backups::BackUp(world->folders, save, {}).error.code == ErrorCode::GameRunning);
        second.reset();
        QVERIFY(!Backups::BackUp(world->folders, save, {}).error);

        // A game that another game's session started.
        const auto other = world->SaveOf(Mila, 0x0100000000010000);
        WriteOldSave(other.path);
        QVERIFY(!Backups::PlaySession::Begin(SessionOptions(), {}, session));
        QVERIFY(!Backups::BackUp(world->folders, other, {}).error);
        session->AddTitle(other.key.title_id);
        QVERIFY(Backups::BackUp(world->folders, other, {}).error.code == ErrorCode::GameRunning);
        session.reset();
    }

    /// The command line version makes no backups.
    void holdsTheSaveOfAGameWithoutBackups() {
        WriteOldSave(save.path);
        {
            Files::GameLock lock;
            QVERIFY(!Files::HoldForGame(world->folders.state, save.key.title_id, lock));
            QVERIFY(Backups::BackUp(world->folders, save, {}).error.code == ErrorCode::GameRunning);
        }
        QVERIFY(!Backups::BackUp(world->folders, save, {}).error);

        WriteFile(world->folders.state.parent_path() / "file", "not a folder");
        Files::GameLock lock;
        QVERIFY(!Files::HoldForGame(world->folders.state.parent_path() / "file" / "state",
                                    save.key.title_id, lock));
    }

    void gameWaitsForARestore() {
        WriteOldSave(save.path);
        const auto id = Backups::BackUp(world->folders, save, {}).version->id;
        WriteNewSave(save.path);
        ErrorCode during{};
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step == "unpacked the version") {
                std::unique_ptr<Backups::PlaySession> session;
                during = Backups::PlaySession::Begin(SessionOptions(), {}, session).code;
            }
        });
        QVERIFY(!Backups::Restore(world->folders, save, id, Keep).error);
        QVERIFY(during == ErrorCode::Busy);
    }

    void backsUpBeforeAndAfterOnlyChanges() {
        WriteOldSave(save.path);
        auto shared = world->SaveOf(Everyone);
        WriteFile(shared.path / "island.dat", "shared");
        const auto other = world->SaveOf(Mila, 0x0100000000010000);
        WriteFile(other.path / "odyssey.dat", "another game");

        const auto play = [&](const std::function<void()>& game) {
            std::unique_ptr<Backups::PlaySession> session;
            Backups::PlayReport before;
            auto options = SessionOptions();
            options.before = [&before](Backups::PlayReport report) { before = std::move(report); };
            const auto error = Backups::PlaySession::Begin(std::move(options), {}, session);
            if (error || !session->WaitForCopy(std::chrono::seconds(30))) {
                return std::pair<std::size_t, std::size_t>{99, 99};
            }
            game();
            const auto after = session->Finish();
            return std::pair{before.made.size(), after.made.size()};
        };
        using Counts = std::pair<std::size_t, std::size_t>;
        // The profile's save and the shared one, before the first start.
        QVERIFY((play([] {}) == Counts{2, 0}));
        QVERIFY((play([] {}) == Counts{0, 0}));
        QVERIFY((play([&] { WriteNewSave(save.path); }) == Counts{0, 1}));
        QVERIFY((play([] {}) == Counts{0, 0}));
        // Written again with the same contents.
        QVERIFY((play([&] {
                     fs::last_write_time(save.path / "slot_00" / "progress.sav",
                                         fs::file_time_type::clock::now() + std::chrono::hours(1));
                 }) == Counts{0, 0}));
        // Changed while Lichii was closed, such as after a crash.
        WriteFile(shared.path / "island.dat", "changed");
        QVERIFY((play([] {}) == Counts{1, 0}));

        const auto versions = Backups::List(world->folders, save.key);
        QCOMPARE(versions.size(), std::size_t{2});
        QVERIFY(versions[0].kind == Kind::AfterPlay);
        QVERIFY(versions[1].kind == Kind::BeforePlay);
        QVERIFY(versions[0].contents != versions[1].contents);
        QVERIFY(Backups::List(world->folders, other.key).empty());

        std::string contents;
        QVERIFY(!Backups::ReadContents(world->folders, save, contents));
        QCOMPARE(contents, versions[0].contents);
    }

    void quickChangeIsNotMissed() {
        // The same size and the same date, as with two writes within one tick of the disk's clock.
        // The date is not before the copy, however long that takes to begin.
        const auto file = save.path / "a.sav";
        WriteFile(file, "1");
        const auto written = fs::last_write_time(file) + std::chrono::minutes(1);
        fs::last_write_time(file, written);
        QVERIFY(!Backups::BackUpChanged(world->folders, save, Keep).error);
        WriteFile(file, "2");
        fs::last_write_time(file, written);
        QVERIFY(Backups::BackUpChanged(world->folders, save, Keep).version.has_value());
    }

    void failedBackupDoesNotStopTheGame() {
        WriteOldSave(save.path);
        fs::remove_all(world->folders.backups);
        Backups::PlayReport before;
        auto options = SessionOptions();
        options.before = [&before](Backups::PlayReport report) { before = std::move(report); };
        std::unique_ptr<Backups::PlaySession> session;
        QVERIFY(!Backups::PlaySession::Begin(std::move(options), {}, session));
        QVERIFY(session->WaitForCopy(std::chrono::seconds(30)));
        const auto after = session->Finish();
        QCOMPARE(before.failed.size(), std::size_t{1});
        QVERIFY(before.failed.front().second.code == ErrorCode::BackupFolderMissing);
        QCOMPARE(after.failed.size(), std::size_t{1});
        QVERIFY(!fs::exists(world->folders.backups));
    }

    void gameWithoutLocksWarnsThePlayer() {
        WriteOldSave(save.path);
        fs::remove_all(world->folders.state);
        WriteFile(world->folders.state, "not a folder");
        std::vector<Backups::Error> told;
        for (const bool from_home_menu : {false, true}) {
            for (const bool back_up : {true, false}) {
                auto options = SessionOptions();
                options.title_id = from_home_menu ? 0x0100000000001000 : save.key.title_id;
                options.back_up = back_up;
                options.before = [&told](const Backups::PlayReport& report) {
                    for (const auto& [which, error] : report.failed) {
                        told.push_back(error);
                    }
                };
                std::unique_ptr<Backups::PlaySession> session;
                QVERIFY(!Backups::PlaySession::Begin(std::move(options), {}, session));
                if (from_home_menu) {
                    session->AddTitle(save.key.title_id);
                }
                QVERIFY(session->WaitForCopy({}));
                QCOMPARE(told.size(), std::size_t{back_up ? 1U : 0U});
                QVERIFY(told.empty() || told.front().code == ErrorCode::WriteFailed);
                told.clear();
            }
        }
    }

    void slowCopyIsGivenUp() {
        WriteOldSave(save.path);
        std::atomic_bool release{false};
        Files::SetStepHookForTest([&](std::string_view step) {
            while (step == "copied" && !release) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        Backups::PlayReport before;
        auto options = SessionOptions();
        options.before = [&before](Backups::PlayReport report) { before = std::move(report); };
        std::unique_ptr<Backups::PlaySession> session;
        QVERIFY(!Backups::PlaySession::Begin(std::move(options), {}, session));
        QVERIFY(!session->WaitForCopy(std::chrono::milliseconds(50)));
        // The game runs now, and a copy that ends later may hold half of its writes.
        release = true;
        session.reset();
        QVERIFY(before.made.empty());
        QVERIFY(before.failed.front().second.code == ErrorCode::Cancelled);
        QVERIFY(Backups::List(world->folders, save.key).empty());
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void keepsTheLimitAndThePinnedOnes() {
        WriteOldSave(save.path);
        const auto pinned = Backups::BackUp(world->folders, save, "mine").version->id;
        std::vector<std::string> made;
        for (int i = 0; i < 6; ++i) {
            WriteFile(save.path / "slot_00" / "progress.sav", std::to_string(i));
            const auto outcome = Backups::BackUpChanged(world->folders, save, 3);
            QVERIFY(!outcome.error);
            made.push_back(outcome.version->id);
        }
        const auto versions = Backups::List(world->folders, save.key);
        QCOMPARE(versions.size(), std::size_t{4});
        QCOMPARE(versions[0].id, made[5]);
        QCOMPARE(versions[2].id, made[3]);
        QCOMPARE(versions[3].id, pinned);

        // The oldest one counts as the player's choice while it is restored.
        QVERIFY(!Backups::Restore(world->folders, save, made[3], 1).error);
        QCOMPARE(ReadFile(save.path / "slot_00" / "progress.sav"), std::string{"3"});
        const auto left = Backups::List(world->folders, save.key);
        QVERIFY(std::ranges::count(left, made[3], &Backups::Version::id) == 1);
        QVERIFY(std::ranges::count(left, made[5], &Backups::Version::id) == 1);
        QVERIFY(std::ranges::count(left, pinned, &Backups::Version::id) == 1);

        // Unpinned it counts again, and a limit of nothing still keeps the newest.
        QVERIFY(!Backups::Change(world->folders, save.key, pinned, "renamed", false));
        QCOMPARE(Backups::List(world->folders, save.key).back().name, std::string{"renamed"});
        WriteFile(save.path / "slot_00" / "progress.sav", "last");
        QVERIFY(!Backups::BackUpChanged(world->folders, save, 0).error);
        QCOMPARE(Backups::List(world->folders, save.key).size(), std::size_t{1});
    }

    void restoreKeepsTheVersionItReusesAsBackup() {
        WriteFile(save.path / "a.sav", "older");
        const auto older = Backups::BackUpChanged(world->folders, save, Keep).version->id;
        WriteFile(save.path / "a.sav", "newer");
        const auto newer = Backups::BackUpChanged(world->folders, save, Keep).version->id;
        WriteFile(save.path / "a.sav", "older");
        const auto restored = Backups::Restore(world->folders, save, newer, 1);
        QVERIFY(!restored.error);
        QCOMPARE(restored.version->id, older);
        QCOMPARE(ReadFile(save.path / "a.sav"), std::string{"newer"});
        QVERIFY(!Backups::Restore(world->folders, save, older, 1).error);
        QCOMPARE(ReadFile(save.path / "a.sav"), std::string{"older"});
    }

    void lateBackupStaysBehindANewerOne() {
        std::unique_ptr<Backups::PlaySession> session;
        auto options = SessionOptions();
        options.keep = 1;
        QVERIFY(!Backups::PlaySession::Begin(options, {}, session));
        QVERIFY(session->WaitForCopy(std::chrono::seconds(30)));
        WriteFile(save.path / "a.sav", "first session");
        std::promise<void> wrote;
        std::promise<void> release;
        std::atomic_bool first{true};
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step == "wrote the backup" && first.exchange(false)) {
                wrote.set_value();
                release.get_future().wait();
            }
        });
        std::thread late([&] { session->Finish(); });
        wrote.get_future().wait();
        WriteFile(save.path / "a.sav", "second session");
        const auto newer = Backups::BackUpChanged(world->folders, save, 1);
        release.set_value();
        late.join();
        QVERIFY(!newer.error);
        const auto versions = Backups::List(world->folders, save.key);
        QCOMPARE(versions.size(), std::size_t{1});
        QCOMPARE(versions.front().id, newer.version->id);
        QCOMPARE(Leftovers(*world), QStringList{});
    }

    void failedBackupRemovesNoOldOnes() {
#ifdef _WIN32
        QSKIP("Needs a file size limit");
#else
        WriteOldSave(save.path);
        QVERIFY(!Backups::BackUpChanged(world->folders, save, 1).error);
        WriteNewSave(save.path);
        rlimit before{};
        getrlimit(RLIMIT_FSIZE, &before);
        std::signal(SIGXFSZ, SIG_IGN);
        const rlimit small{100'000, before.rlim_max};
        setrlimit(RLIMIT_FSIZE, &small);
        const auto outcome = Backups::BackUpChanged(world->folders, save, 1);
        setrlimit(RLIMIT_FSIZE, &before);
        QVERIFY(outcome.error);
        QCOMPARE(Backups::List(world->folders, save.key).size(), std::size_t{1});
#endif
    }

    void unusualNames() {
        const std::vector<std::string> names{
            "\xC3\xA9\xC3\xA0\xE3\x82\xBB\xE3\x83\xBC\xE3\x83\x96.sav",
            "\xF0\x9F\x8D\x92 save.bin",
            " leading space",
            ".hidden",
            "a.b.c",
            "percent %20 & quote '.sav",
            std::string(200, 'n'),
#ifndef _WIN32
            "back\\slash",
            "colon:star*?.sav",
            "new\nline",
            "trailing dot.",
#endif
        };
        for (const auto& name : names) {
            WriteFile(save.path / Files::FromUtf8(name) / "inner" / Files::FromUtf8(name), name);
        }
        WriteFile(save.path / "backup.json", "a file of the game");
        const auto old = Read(save.path);
        const auto made = Backups::BackUp(world->folders, save, "\xE2\x9C\x93 \"name\"");
        QVERIFY(!made.error);
        const auto id = made.version->id;
        QVERIFY(!Backups::Delete(world->folders, save, Keep).error);
        const auto restored = Backups::Restore(world->folders, save, id, Keep);
        QVERIFY(!restored.error);
        QVERIFY(Read(save.path) == old);
    }

    void findsEveryLayoutAndProfile() {
        const auto user = world->saves / "user" / "save";
        const auto legacy = user / "0000000000000000";
        const std::string leon = "FFEEDDCCBBAA99887766554433221100";
        WriteFile(legacy / Mila / "0100000000010000" / "a", "x");
        WriteFile(legacy / leon / "0100000000010000" / "a", "x");
        WriteFile(legacy / Everyone / "01006f8002326000" / "a", "x");
        WriteFile(legacy / Mila / "not a title" / "a", "x");
        // The newer layout, with the profile's bytes the other way round, wins.
        const std::string reversed = "ffeeddccbbaa99887766554433221100";
        WriteFile(user / "account" / reversed / "0400F2C0115B6000" / "0" / "a", "x");
        WriteFile(legacy / Mila / "0400F2C0115B6000" / "a", "stale");
        WriteFile(user / "device" / "0100000000020000" / "0" / "a", "x");
        WriteFile(user / "cache" / "0100000000010000" / "a", "x");

        std::vector<std::string> found;
        for (const auto& entry : Files::FindSaves(world->saves)) {
            QVERIFY(fs::exists(entry.path / "a"));
            found.push_back(entry.key.owner.substr(0, 4) + " " +
                            std::to_string(entry.key.title_id & 0xFFFFFFFF) +
                            (entry.key.IsShared() ? " shared" : ""));
        }
        std::ranges::sort(found);
        const std::vector<std::string> expected{
            "0000 131072 shared", "0000 36855808 shared", "0011 291201024",
            "0011 65536",         "FFEE 65536",
        };
        QVERIFY(found == expected);
        QVERIFY(Files::FindSave(world->saves, {0x0400F2C0115B6001, Mila}).parent_path() ==
                Files::FindSave(world->saves, {0x0400F2C0115B6000, Mila}).parent_path());
        QCOMPARE(Files::OwnerOf({0x8899AABBCCDDEEFF, 0x0011223344556677}), Mila);
    }

    // A game's two ids can each have a save, and folders come in any order.
    void findsTheSavesOfBothIdsOfAGame() {
        const auto legacy = world->saves / "user" / "save" / "0000000000000000" / Mila;
        constexpr u64 Games = 16;
        for (u64 game = 1; game <= Games; ++game) {
            const u64 title = 0x0400000000000000 + game * 0x2000;
            WriteFile(legacy / fmt::format("{:016X}", title) / "a", "x");
            WriteFile(legacy / fmt::format("{:016X}", title | 1) / "a", "x");
        }
        QCOMPARE(Files::FindSaves(world->saves).size(), std::size_t{Games * 2});
    }

    void findsBackupsOfSavesThatAreGone() {
        const auto shared = world->SaveOf(Everyone, 0x0100000000020000);
        WriteOldSave(save.path);
        WriteOldSave(shared.path);
        QVERIFY(!Backups::BackUpChanged(world->folders, shared, Keep).error);
        QVERIFY(!Backups::Delete(world->folders, save, Keep).error);
        fs::create_directories(world->folders.backups / "not a title" / Mila);
        auto keys = Backups::Keys(world->folders);
        std::ranges::sort(keys, {}, &Files::SaveKey::title_id);
        QCOMPARE(keys.size(), std::size_t{2});
        QVERIFY(keys[0] == shared.key);
        QVERIFY(keys[1] == save.key);
    }

    void emptySavesAreNoProgress() {
        WriteFile(save.path / ".yuzu_save_size", std::string(16, '\0'));
        Files::Tree tree;
        QVERIFY(!Files::Scan(save.path, tree));
        QVERIFY(tree.IsEmpty());
        QVERIFY(!Backups::BackUpChanged(world->folders, save, Keep).version.has_value());
    }

    void linkedSaveStaysLinked() {
        const auto ryujinx = root / "Ryujinx" / "bis" / "user" / "save" / "000000000000000a" / "0";
        WriteOldSave(ryujinx);
        const auto old = Read(ryujinx);
        fs::create_directories(save.path.parent_path());
        if (!Common::FS::CreateSymlink(ryujinx, save.path)) {
            QSKIP("Links are not allowed here");
        }
        const auto id = Backups::BackUp(world->folders, save, {}).version->id;
        WriteNewSave(ryujinx);
        const auto current = Read(ryujinx);
        const auto restored = Backups::Restore(world->folders, save, id, Keep);
        QVERIFY(!restored.error);
        QVERIFY(Common::FS::IsSymlink(save.path));
        QVERIFY(Read(ryujinx) == old);

        QVERIFY(!Backups::Delete(world->folders, save, Keep).error);
        QVERIFY(Common::FS::IsSymlink(save.path));
        QVERIFY(Read(ryujinx).empty());
        QVERIFY(!Backups::Restore(world->folders, save, restored.version->id, Keep).error);
        QVERIFY(Read(ryujinx) == current);
        QCOMPARE(Leftovers(*world), QStringList{});

        // Ryujinx's drive is not there.
        fs::rename(root / "Ryujinx", root / "unplugged");
        QVERIFY(Backups::Restore(world->folders, save, id, Keep).error);
        QVERIFY(Backups::Delete(world->folders, save, Keep).error);
        QVERIFY(Common::FS::IsSymlink(save.path));
    }

    void movedSaveFolderKeepsItsVersions() {
        WriteOldSave(save.path);
        const auto old = Read(save.path);
        const auto id = Backups::BackUp(world->folders, save, {}).version->id;
        fs::rename(world->saves, root / "other drive");
        world->saves = root / "other drive";
        save = world->SaveOf();
        WriteNewSave(save.path);
        QVERIFY(!Backups::Restore(world->folders, save, id, Keep).error);
        QVERIFY(Read(save.path) == old);
    }

    void movesTheBackupFolder() {
        WriteOldSave(save.path);
        const auto old = Read(save.path);
        const auto first = Backups::BackUp(world->folders, save, "first").version->id;
        QVERIFY(!Backups::Change(world->folders, save.key, first, "renamed", true));
        WriteNewSave(save.path);
        QVERIFY(!Backups::BackUpChanged(world->folders, save, Keep).error);

        // The new place already has a version of this save.
        const Backups::Folders target{world->folders.state, root / "Sicherungen \u00fc"};
        fs::create_directories(target.backups);
        QVERIFY(!Backups::BackUp(target, save, "was there").error);
        bool moved = false;
        std::size_t before = 0;
        QVERIFY(!Backups::Move(world->folders, target.backups, [&] {
            moved = true;
            before = Backups::List(world->folders, save.key).size();
            return Backups::Error{};
        }));
        QCOMPARE(before, std::size_t{2});
        QVERIFY(moved);
        const auto versions = Backups::List(target, save.key);
        QCOMPARE(versions.size(), std::size_t{3});
        QCOMPARE(versions[1].name, std::string{"renamed"});
        QCOMPARE(versions[2].name, std::string{"was there"});
        QVERIFY(Backups::List(world->folders, save.key).empty());
        QVERIFY(!Backups::Restore(target, save, versions[1].id, Keep).error);
        QVERIFY(Read(save.path) == old);

        // A move that fails leaves everything where it was.
        const Backups::Folders gone{world->folders.state, root / "gone"};
        moved = false;
        QVERIFY(Backups::Move(target, gone.backups, [&moved] {
            moved = true;
            return Backups::Error{};
        }));
        QVERIFY(!moved);
        QCOMPARE(Backups::List(target, save.key).size(), versions.size() + 0);
    }

    void moveKeepsTheOldFolderIfTheNewOneCantBeRemembered() {
        WriteOldSave(save.path);
        QVERIFY(!Backups::BackUp(world->folders, save, "named").error);
        const Backups::Folders target{world->folders.state, root / "new place"};
        fs::create_directories(target.backups);
        const auto before = Read(world->folders.backups);
        const auto error = Backups::Move(world->folders, target.backups, [&] {
            return Backups::Error{ErrorCode::WriteFailed, root / "qt-config.ini"};
        });
        QVERIFY(error.code == ErrorCode::WriteFailed);
        QVERIFY(error.path == root / "qt-config.ini");
        QVERIFY(Read(world->folders.backups) == before);
        QVERIFY(Backups::List(target, save.key).empty());
    }

    void knowsWhetherASaveIsBackedUp() {
        const auto backed_up = [this] {
            Backups::Tree tree;
            return !Files::Scan(save.path, tree) && Backups::IsBackedUp(world->folders, save, tree);
        };
        const auto file = save.path / "slot_00" / "caption.jpg";
        WriteOldSave(save.path);
        QVERIFY(!backed_up());
        const auto first = Backups::BackUp(world->folders, save, "first").version->id;
        QVERIFY(backed_up());

        // The same number of files, the same size and the same last date.
        fs::rename(file, save.path / "slot_00" / "other.jpg");
        QVERIFY(!backed_up());
        fs::rename(save.path / "slot_00" / "other.jpg", file);
        QVERIFY(backed_up());

        fs::remove(save.path / "empty folder");
        QVERIFY(!backed_up());
        fs::create_directories(save.path / "empty folder");
        QVERIFY(backed_up());

        // Other dates alone make no other save.
        const auto date = fs::last_write_time(file);
        fs::last_write_time(file, date + std::chrono::hours(1));
        QVERIFY(backed_up());
        WriteFile(file, "OLD picture");
        fs::last_write_time(file, date + std::chrono::hours(1));
        QVERIFY(!backed_up());

        // A version that can't be read doesn't count.
        const auto second = Backups::BackUp(world->folders, save, "second").version->id;
        QVERIFY(backed_up());
        fs::resize_file(Archive(second), 10);
        QVERIFY(!backed_up());
        WriteFile(file, "old picture");
        QVERIFY(backed_up());
        fs::resize_file(Archive(first), 10);
        QVERIFY(!backed_up());
    }

    void versionsStayAsTheyAreDuringAMove() {
        WriteOldSave(save.path);
        const auto id = Backups::BackUpChanged(world->folders, save, Keep).version->id;
        const Backups::Folders target{world->folders.state, root / "new place"};
        fs::create_directories(target.backups);
        ErrorCode change{};
        ErrorCode remove{};
        ErrorCode free_up{};
        QVERIFY(!Backups::Move(world->folders, target.backups, [&] {
            change = Backups::Change(world->folders, save.key, id, "pinned", true).code;
            remove = Backups::Remove(world->folders, save, id).code;
            free_up = Backups::FreeUp(world->folders).code;
            return Backups::Error{};
        }));
        QVERIFY(change == ErrorCode::Busy);
        QVERIFY(remove == ErrorCode::Busy);
        QVERIFY(free_up == ErrorCode::Busy);
        QCOMPARE(Backups::List(target, save.key).size(), std::size_t{1});
    }

    void freesUpSpace() {
        for (int i = 0; i < 4; ++i) {
            WriteFile(save.path / "a.sav", std::to_string(i));
            QVERIFY(!Backups::BackUpChanged(world->folders, save, Keep).error);
        }
        const auto oldest = Backups::List(world->folders, save.key).back().id;
        QVERIFY(!Backups::Change(world->folders, save.key, oldest, {}, true));
        const auto usage = Backups::Measure(world->folders);
        QCOMPARE(usage.versions, 4U);
        QCOMPARE(usage.saves, 1U);
        QCOMPARE(usage.removable_versions, 2U);
        QVERIFY(usage.removable_bytes < usage.bytes);
        QVERIFY(!Backups::FreeUp(world->folders));
        const auto left = Backups::List(world->folders, save.key);
        QCOMPARE(left.size(), std::size_t{2});
        QCOMPARE(left.back().id, oldest);
    }

    void lastWholeVersionStays() {
        WriteFile(save.path / "a.sav", Noise(200'000, 1));
        const auto whole = Backups::BackUpChanged(world->folders, save, Keep).version->id;
        const auto old = Read(save.path);
        WriteFile(save.path / "a.sav", Noise(200'000, 2));
        const auto damaged = Backups::BackUpChanged(world->folders, save, Keep).version->id;
        DamageFiles(Archive(damaged));
        QVERIFY(!Backups::Latest(world->folders, save.key)->damaged);
        fs::remove_all(save.path);

        QVERIFY(!Backups::FreeUp(world->folders));
        QVERIFY(fs::exists(Archive(whole)));
        QVERIFY(Backups::Remove(world->folders, save, whole).code == ErrorCode::LastCopy);
        QVERIFY(!Backups::Remove(world->folders, save, damaged));
        QVERIFY(!Backups::Restore(world->folders, save, whole, Keep).error);
        QVERIFY(Read(save.path) == old);
    }

    /// Lets each sync of a move fail in turn.
    void moveKeepsTheOldFolderUntilTheNewOneLasts() {
        WriteOldSave(save.path);
        const auto id = Backups::BackUp(world->folders, save, "named").version->id;
        for (int failing = 0;; ++failing) {
            const Backups::Folders target{world->folders.state, root / std::to_string(failing)};
            fs::create_directories(target.backups);
            int syncs = 0;
            bool moved = false;
            Files::SetSyncHookForTest(
                [&](const fs::path&, bool) { return syncs++ == failing ? EIO : 0; });
            const auto error = Backups::Move(world->folders, target.backups, [&] {
                moved = true;
                return Backups::Error{};
            });
            Files::SetSyncHookForTest({});
            QCOMPARE(moved, !error);
            QCOMPARE(fs::exists(Archive(id)), !moved);
            QCOMPARE(Backups::List(target, save.key).size(), std::size_t{moved ? 1U : 0U});
            if (moved) {
                // The ZIP, its folders, and the one that holds the new folder.
                QCOMPARE(failing, 5);
                break;
            }
        }
    }

    void cancelledBackupStopsWaitingForItsTurn() {
        WriteOldSave(save.path);
        std::unique_ptr<Backups::PlaySession> session;
        QVERIFY(!Backups::PlaySession::Begin(SessionOptions(), {}, session));
        QVERIFY(session->WaitForCopy(std::chrono::seconds(30)));
        Files::FileLock busy;
        const auto versions = fmt::format("{:016X}-{}.versions", save.key.title_id, save.key.owner);
        QVERIFY(busy.TryFor(world->folders.state / "locks" / versions, true,
                            std::chrono::seconds(30)) == Files::FileLock::Outcome::Locked);
        WriteNewSave(save.path);
        std::thread closing([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            session->Cancel();
        });
        const auto start = std::chrono::steady_clock::now();
        const auto report = session->Finish();
        closing.join();
        QVERIFY(std::chrono::steady_clock::now() - start < std::chrono::seconds(10));
        QCOMPARE(report.failed.size(), std::size_t{1});
        QVERIFY(report.failed.front().second.code == ErrorCode::Cancelled);
    }

    void gameFromTheHomeMenuIsBackedUpFirst() {
        WriteOldSave(save.path);
        std::atomic_size_t made{0};
        auto options = SessionOptions();
        options.title_id = 0x0100000000001000;
        options.before = [&made](Backups::PlayReport report) { made += report.made.size(); };
        std::unique_ptr<Backups::PlaySession> session;
        QVERIFY(!Backups::PlaySession::Begin(std::move(options), {}, session));

        std::string old;
        QVERIFY(!Backups::ReadContents(world->folders, save, old));
        session->AddTitle(save.key.title_id);
        // The game writes as soon as it runs.
        WriteNewSave(save.path);
        QTRY_COMPARE(made.load(), std::size_t{1});
        auto versions = Backups::List(world->folders, save.key);
        QCOMPARE(versions.size(), std::size_t{1});
        QVERIFY(versions[0].kind == Kind::BeforePlay);
        QCOMPARE(versions[0].contents, old);

        // The player goes back to the HOME Menu and starts it once more.
        std::string first;
        QVERIFY(!Backups::ReadContents(world->folders, save, first));
        session->AddTitle(0x0100000000001000);
        session->AddTitle(save.key.title_id);
        QVERIFY(Backups::BackUp(world->folders, save, {}).error.code == ErrorCode::GameRunning);
        WriteFile(save.path / "slot_01" / "progress.sav", "third time");
        QTRY_COMPARE(made.load(), std::size_t{2});
        QCOMPARE(Backups::List(world->folders, save.key).front().contents, first);

        const auto after = session->Finish();
        QCOMPARE(after.made.size(), std::size_t{1});
        QCOMPARE(Backups::List(world->folders, save.key).size(), std::size_t{3});
    }

    void gameFromTheHomeMenuWaitsForOneLimit() {
        WriteOldSave(save.path);
        std::atomic_bool release{false};
        Files::SetStepHookForTest([&](std::string_view step) {
            while (step == "copied" && !release) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        auto options = SessionOptions();
        options.title_id = 0x0100000000001000;
        std::unique_ptr<Backups::PlaySession> session;
        QVERIFY(!Backups::PlaySession::Begin(std::move(options), {}, session));
        // Another window has the save for most of the time, and then the copy takes too long.
        Files::ChangeLock busy;
        QVERIFY(!Files::TakeChangeLock(world->folders.state, save.key.title_id, busy));
        std::thread window([&busy] {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            busy = {};
        });
        const auto start = std::chrono::steady_clock::now();
        session->AddTitle(save.key.title_id, {}, std::chrono::seconds(3));
        const auto waited = std::chrono::steady_clock::now() - start;
        window.join();
        release = true;
        QVERIFY(waited >= std::chrono::seconds(2));
        QVERIFY(waited < std::chrono::milliseconds(4500));
    }

    void stoppingEndsTheWaitOfAGameFromTheHomeMenu() {
        WriteOldSave(save.path);
        bool told = false;
        auto options = SessionOptions();
        options.title_id = 0x0100000000001000;
        options.before = [&told](Backups::PlayReport) { told = true; };
        std::unique_ptr<Backups::PlaySession> session;
        QVERIFY(!Backups::PlaySession::Begin(std::move(options), {}, session));
        Files::ChangeLock busy;
        QVERIFY(!Files::TakeChangeLock(world->folders.state, save.key.title_id, busy));
        std::stop_source stop;
        std::thread player([&stop] {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            stop.request_stop();
        });
        const auto start = std::chrono::steady_clock::now();
        session->AddTitle(save.key.title_id, stop.get_token(), std::chrono::seconds(60));
        const auto waited = std::chrono::steady_clock::now() - start;
        player.join();
        QVERIFY(waited < std::chrono::seconds(30));
        QVERIFY(!told);
    }

    void playersCanOpenAVersion() {
        WriteOldSave(save.path);
        const auto id = Backups::BackUp(world->folders, save, {}).version->id;
        QuaZip zip(QString::fromStdU16String(Archive(id).u16string()));
        QVERIFY(zip.open(QuaZip::mdUnzip));
        const auto names = zip.getFileNameList();
        QVERIFY(names.contains(QStringLiteral("save/slot_00/progress.sav")));
        QVERIFY(names.contains(QStringLiteral("save/empty folder/")));
        QCOMPARE(names.first(), QStringLiteral("backup.json"));
    }

    void refusesPathsOutsideTheSave() {
        for (const auto* path :
             {"", "..", "../a", "a/../../b", "/etc/passwd", "a//b", "a/", "./a"}) {
            QVERIFY(!Files::IsSafeRelative(path));
        }
        QVERIFY(Files::IsSafeRelative("a/..b/c"));
    }

    /// Prints how long a game waits. LICHII_SAVE_MB sets the size of the save.
    void timeBeforeTheStart() {
        const int megabytes = qEnvironmentVariableIntValue("LICHII_SAVE_MB");
        if (megabytes == 0) {
            QSKIP("Set LICHII_SAVE_MB to run this");
        }
        std::string noise(1'000'000, '\0');
        for (int i = 0; i < megabytes; ++i) {
            for (std::size_t at = 0; at < noise.size(); at += 3) {
                noise[at] = static_cast<char>(std::rand());
            }
            WriteFile(save.path / ("file" + std::to_string(i)), noise);
        }
        // A file as new as the copy counts as changed.
        QTest::qSleep(200);
        for (const char* round : {"first start", "nothing changed", "one file changed"}) {
            if (std::string_view{round} == "one file changed") {
                WriteFile(save.path / "file0", "changed");
            }
            QElapsedTimer timer;
            timer.start();
            std::unique_ptr<Backups::PlaySession> session;
            QVERIFY(!Backups::PlaySession::Begin(SessionOptions(), {}, session));
            const auto begin = timer.nsecsElapsed();
            QVERIFY(session->WaitForCopy(std::chrono::minutes(5)));
            const auto copied = timer.nsecsElapsed();
            session->Finish();
            qInfo("%d MB, %s: window %.1f ms, copy ready %.1f ms, all done %.1f ms", megabytes,
                  round, double(begin) / 1e6, double(copied) / 1e6,
                  double(timer.nsecsElapsed()) / 1e6);
        }
    }

private:
    Backups::PlaySession::Options SessionOptions() const {
        return {.folders = world->folders,
                .save_root = world->saves,
                .title_id = Title,
                .back_up = true,
                .keep = Keep,
                .before = {}};
    }

    fs::path Archive(const std::string& id) const {
        return Archive(id, world->folders);
    }

    static fs::path Archive(const std::string& id, const Backups::Folders& folders) {
        for (const auto& entry : fs::recursive_directory_iterator(folders.backups)) {
            if (entry.path().filename() == id + ".zip") {
                return entry.path();
            }
        }
        return {};
    }

    std::optional<QTemporaryDir> directory;
    std::optional<World> world;
    fs::path root;
    Files::Save save;
};

int main(int argc, char** argv) {
    // A test that ends the process still shows what came before it.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    QCoreApplication app(argc, argv);
    const auto arguments = QCoreApplication::arguments();
    if (arguments.size() == 5 && arguments[1] == QStringLiteral("--stop-at")) {
        return StopAt(arguments);
    }
    SaveBackupsTest test;
    return QTest::qExec(&test, arguments);
}

#include "save_backups.moc"
