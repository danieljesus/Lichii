// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <string>

#include <QTemporaryDir>
#include <QTest>
#include <fmt/format.h>
#include <quazip.h>
#include <quazipfile.h>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "common/fs/host_path.h"
#include "common/fs/path_util.h"
#include "qt_common/util/console_saves.h"

namespace fs = std::filesystem;
namespace Backups = QtCommon::SaveBackups;
namespace Console = QtCommon::ConsoleSaves;
namespace Files = FrontendCommon::SaveFiles;
using Backups::ErrorCode;
using Common::FS::NativePath;
using Common::FS::PathUsage;
using Console::Tool;

namespace {

constexpr u64 Title = 0x0100F2C0115B6000;
constexpr u64 Other = 0x01006F8002326000;
constexpr std::size_t Keep = 10;
const std::string Mila = "00112233445566778899AABBCCDDEEFF";
const std::string Noor = "FFEEDDCCBBAA99887766554433221100";
const std::string Everyone(32, '0');
const std::string SizeRecord = ".yuzu_save_size";
const std::string MetaName = ".nx_save_meta.bin";
/// 28 Dec 2026, 22:12:05 UTC
constexpr u64 Saved = 1798495925;

/// What the files of a folder hold. Folders end in a slash.
using Snapshot = std::map<std::string, std::string>;

const Snapshot Progress{
    {"slot_00/", ""},
    {"slot_00/progress.sav", std::string(700'000, 'p') + "end"},
    {"slot_00/caption.jpg", "picture"},
    {"slot_01/", ""},
    {"empty/", ""},
    {"empty/deeper/", ""},
    {"nothing.bin", ""},
    {"M\xC3\xA4rchen \xE5\xBF\x83.dat", "name"},
};
const Snapshot Older{{"slot_00/", ""}, {"slot_00/progress.sav", "older"}, {"old only.bin", "x"}};

fs::path Join(const fs::path& root, const std::string& name) {
    return NativePath(root, PathUsage::Tree) / Files::FromUtf8(name).make_preferred();
}

std::string ReadFile(const fs::path& path) {
    std::ifstream file(NativePath(path), std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

void WriteFile(const fs::path& path, const std::string& data) {
    fs::create_directories(NativePath(path.parent_path(), PathUsage::Tree));
    std::ofstream file(NativePath(path), std::ios::binary);
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
}

void Write(const fs::path& folder, const Snapshot& files) {
    fs::create_directories(NativePath(folder, PathUsage::Tree));
    for (const auto& [name, data] : files) {
        if (name.ends_with('/')) {
            fs::create_directories(Join(folder, name.substr(0, name.size() - 1)));
        } else {
            WriteFile(Join(folder, name), data);
        }
    }
}

Snapshot Read(const fs::path& folder) {
    Snapshot snapshot;
    const auto root = NativePath(folder, PathUsage::Tree);
    if (!fs::exists(root)) {
        return {{"missing", ""}};
    }
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        const auto name = entry.path().lexically_relative(root).generic_u8string();
        const std::string text{name.begin(), name.end()};
        if (entry.is_directory()) {
            snapshot[text + '/'];
        } else {
            snapshot[text] = ReadFile(entry.path());
        }
    }
    return snapshot;
}

Snapshot With(Snapshot files, const Snapshot& more) {
    files.insert(more.begin(), more.end());
    return files;
}

std::string Number(u64 value, std::size_t size) {
    std::string bytes;
    for (std::size_t i = 0; i < size; ++i) {
        bytes += static_cast<char>(value >> (i * 8));
    }
    return bytes;
}

/// The record as JKSV writes it, byte by byte from include/fs/SaveMetaData.hpp at d39fd80.
std::string Meta(u64 title = Title, u8 type = 1, u64 space = 0x3000000, u64 journal = 0x1000000) {
    return "JKSV" + Number(1, 1) + Number(title, 8) + std::string(16, '\x11') + Number(0, 8) +
           Number(type, 1) + Number(0, 1) + Number(0, 2) + Number(title, 8) + Number(Saved, 8) +
           Number(0, 4) + Number(space, 8) + Number(journal, 8) + Number(0x1234, 8) + Number(1, 1);
}

struct Entry {
    QString name;
    QByteArray data;
    /// The type of file that Unix programs store, or 0 as on a console.
    quint32 mode = 0;
};

/// A ZIP as JKSV makes it: no mark for UTF-8 names, no attributes.
void WriteZip(const fs::path& path, const std::vector<Entry>& entries) {
    fs::create_directories(path.parent_path());
    QuaZip zip(QString::fromStdU16String(path.u16string()));
    zip.setFileNameCodec("UTF-8");
    QVERIFY(zip.open(QuaZip::mdCreate));
    for (const auto& entry : entries) {
        QuaZipNewInfo info(entry.name);
        info.dateTime = QDateTime(QDate(2026, 12, 30), QTime(10, 0));
        info.externalAttr = entry.mode << 16;
        QuaZipFile file(&zip);
        QVERIFY(file.open(QIODevice::WriteOnly, info));
        QCOMPARE(file.write(entry.data), entry.data.size());
        file.close();
        QCOMPARE(file.getZipError(), ZIP_OK);
    }
    zip.close();
    QCOMPARE(zip.getZipError(), ZIP_OK);
}

std::vector<Entry> EntriesOf(const Snapshot& files, bool folders = true) {
    std::vector<Entry> entries;
    for (const auto& [name, data] : files) {
        if (folders || !name.ends_with('/')) {
            entries.push_back({QString::fromStdString(name), QByteArray::fromStdString(data)});
        }
    }
    return entries;
}

std::vector<Entry> JksvEntries(const Snapshot& files, const std::string& meta) {
    auto entries = EntriesOf(files);
    entries.insert(entries.begin(),
                   {QString::fromStdString(MetaName), QByteArray::fromStdString(meta)});
    return entries;
}

/// Changes bytes of a ZIP where `find` is, from the end for the list of files.
void Patch(const fs::path& path, const std::string& find, std::ptrdiff_t offset,
           const std::string& bytes, bool last = true) {
    auto data = ReadFile(path);
    const auto at = last ? data.rfind(find) : data.find(find);
    QVERIFY(at != std::string::npos);
    data.replace(at + static_cast<std::size_t>(offset), bytes.size(), bytes);
    WriteFile(path, data);
}

struct World {
    explicit World(const fs::path& root)
        : saves{root / "nand"}, folders{root / "state", root / "backups"}, card{root / "card"} {
        fs::create_directories(folders.backups);
        fs::create_directories(card);
    }

    Files::Save SaveOf(const std::string& owner = Mila, u64 title = Title) const {
        const Files::SaveKey key{title, owner};
        return {key, Files::FindSave(saves, key)};
    }

    fs::path saves;
    Backups::Folders folders;
    fs::path card;
};

} // Anonymous namespace

class ConsoleSavesTest final : public QObject {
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
        world.reset();
        directory.reset();
    }

    void exportAndImportGiveTheSameFiles() {
        const auto size = Number(0x3000000, 8) + Number(0x1000000, 8);
        const auto ours = With(Progress, {{SizeRecord, size}});
        Write(save.path, ours);
        fs::last_write_time(Join(save.path, "slot_00/progress.sav"),
                            Files::FromUnixNanoseconds(static_cast<s64>(Saved) * 1'000'000'000));
        for (const auto* name :
             {"slot_00/caption.jpg", "nothing.bin", "M\xC3\xA4rchen \xE5\xBF\x83.dat"}) {
            fs::last_write_time(Join(save.path, name),
                                Files::FromUnixNanoseconds(1'700'000'000'000'000'000));
        }
        Console::Exported exported;
        QVERIFY(!Console::Export(world->folders, save, world->card, "Lichii", exported));
        QCOMPARE(exported.files, 4U);
        QVERIFY(!exported.larger);
        QVERIFY(Read(save.path) == ours);

        // The first entry is JKSV's record, and nothing in the ZIP is Lichii's own.
        QuaZip zip(QString::fromStdU16String(exported.path.u16string()));
        QVERIFY(zip.open(QuaZip::mdUnzip));
        const auto names = zip.getFileNameList();
        QCOMPARE(names.front(), QString::fromStdString(MetaName));
        QVERIFY(!names.contains(QString::fromStdString(SizeRecord)));
        QCOMPARE(names.size(), static_cast<qsizetype>(Progress.size()) + 1);
        QVERIFY(names.contains(QStringLiteral("empty/deeper/")));
        // JKSV can mix up an empty file with the one after it.
        QCOMPARE(names.back(), QStringLiteral("nothing.bin"));
        QVERIFY(zip.goToFirstFile());
        QuaZipFile file(&zip);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto meta = file.readAll().toStdString();
        QCOMPARE(meta.size(), std::size_t{86});
        auto expected = Meta();
        expected.replace(13, 16, Number(0x8899AABBCCDDEEFF, 8) + Number(0x0011223344556677, 8));
        expected.replace(77, 8, Number(0, 8));
        QCOMPARE(QByteArray::fromStdString(meta).toHex(),
                 QByteArray::fromStdString(expected).toHex());
        file.close();
        zip.close();

        const auto found = Console::Find(exported.path);
        QCOMPARE(found.size(), std::size_t{1});
        QVERIFY(found[0].title_id == Title);
        QVERIFY(found[0].shared == false);
        QCOMPARE(found[0].saved, static_cast<s64>(Saved) * 1000);
        Console::Backup backup;
        QVERIFY(!Console::Read(found[0], backup));
        Write(save.path, {{"new.bin", "made later"}});
        QVERIFY(!Console::Import(world->folders, save, backup, Keep).error);
        QVERIFY(Read(save.path) == ours);
    }

    void readsEveryFormat_data() {
        QTest::addColumn<QString>("format");
        QTest::addColumn<bool>("knows_game");
        QTest::addColumn<bool>("knows_kind");
        QTest::newRow("JKSV ZIP") << "jksv zip" << true << true;
        QTest::newRow("JKSV folder") << "jksv folder" << true << true;
        QTest::newRow("JKSV ZIP inside a folder") << "packed folder" << true << true;
        QTest::newRow("old JKSV ZIP") << "old zip" << false << false;
        QTest::newRow("old JKSV folder") << "old folder" << false << false;
        QTest::newRow("old JKSV folder named after the id") << "old id" << true << false;
        QTest::newRow("Checkpoint folder") << "checkpoint" << true << true;
        QTest::newRow("Checkpoint folder away from its place")
            << "checkpoint copy" << true << false;
    }

    void readsEveryFormat() {
        QFETCH(const QString, format);
        QFETCH(const bool, knows_game);
        QFETCH(const bool, knows_kind);
        const auto game = world->card / "JKSV" / "The Game";
        auto expected = Progress;
        fs::path path;
        // What desktops leave behind is not part of a save.
        const Snapshot litter{{"._nothing.bin", "x"}, {".DS_Store", "x"}, {"desktop.ini", "x"}};
        if (format == "jksv zip") {
            path = game / "Mila - 2026-12-30_10-00-00.zip";
            WriteZip(path, JksvEntries(Progress, Meta()));
        } else if (format == "jksv folder") {
            path = game / "Mila - 2026-12-30_10-00-00";
            Write(path, With(With(Progress, litter), {{MetaName, Meta()}}));
        } else if (format == "packed folder") {
            path = root / "sent by a friend.zip";
            auto entries = JksvEntries(With(Progress, litter), Meta());
            for (auto& entry : entries) {
                entry.name.prepend(QStringLiteral("Mila - 2026-12-30/"));
            }
            entries.insert(entries.begin(), {QStringLiteral("Mila - 2026-12-30/"), {}});
            entries.push_back({QStringLiteral("__MACOSX/._Mila - 2026-12-30"), "x"});
            WriteZip(path, entries);
        } else if (format == "old zip") {
            // It had no entries for folders, so the empty ones are lost.
            path = game / "2024.11.05 @ 10.00.00.zip";
            WriteZip(path, EntriesOf(Progress, false));
            expected.erase("empty/");
            expected.erase("empty/deeper/");
            expected.erase("slot_01/");
        } else if (format == "old folder") {
            path = game / "2024.11.05 @ 10.00.00";
            Write(path, Progress);
        } else if (format == "old id") {
            path = world->card / "JKSV" / "0100F2C0115B6000" / "2024.11.05 @ 10.00.00";
            Write(path, Progress);
        } else {
            path = (format == "checkpoint" ? world->card / "switch" / "Checkpoint" / "saves"
                                           : root / "copy") /
                   "0x0100F2C0115B6000 The Game" / "20261230-100000 Mila";
            Write(path, With(Progress, litter));
        }

        const auto found = Console::Find(path);
        QCOMPARE(found.size(), std::size_t{1});
        QVERIFY(found[0].title_id == (knows_game ? std::optional{Title} : std::nullopt));
        QVERIFY(found[0].shared == (knows_kind ? std::optional{false} : std::nullopt));
        QVERIFY(found[0].path == path);
        Console::Backup backup;
        QVERIFY(!Console::Read(found[0], backup));

        Write(save.path, Older);
        const auto before = Read(save.path);
        const auto outcome = Console::Import(world->folders, save, backup, Keep);
        QVERIFY(!outcome.error);
        if (knows_kind && format != "checkpoint") {
            expected[SizeRecord] = Number(0x3000000, 8) + Number(0x1000000, 8);
            QCOMPARE(backup.from.saved, static_cast<s64>(Saved) * 1000);
        }
        QVERIFY(Read(save.path) == expected);
        // The save from before is a version that leads back.
        QVERIFY(outcome.version.has_value());
        QVERIFY(!Backups::Restore(world->folders, save, outcome.version->id, Keep).error);
        QVERIFY(Read(save.path) == before);
    }

    void keepsTheSizeThatLichiiRecorded() {
        const auto size = Number(0x2000000, 8) + Number(0x800000, 8);
        Write(save.path, With(Older, {{SizeRecord, size}}));
        // One from another emulator brings its own record, which says nothing here.
        Write(root / "old", With(Progress, {{SizeRecord, Number(1, 8) + Number(1, 8)}}));
        Console::Backup backup;
        QVERIFY(!Console::Read(Console::Find(root / "old").front(), backup));
        QVERIFY(!Console::Import(world->folders, save, backup, Keep).error);
        QVERIFY(Read(save.path) == With(Progress, {{SizeRecord, size}}));
    }

    void onlyTheChosenProfileChanges() {
        const auto noor = world->SaveOf(Noor);
        const auto everyone = world->SaveOf(Everyone);
        Write(save.path, Older);
        Write(noor.path, {{"noor.bin", "noor"}});
        Write(everyone.path, {{"island.bin", "everyone"}});
        WriteZip(root / "mila.zip", JksvEntries(Progress, Meta(Title, 1, 0, 0)));
        Console::Backup backup;
        QVERIFY(!Console::Read(Console::Find(root / "mila.zip").front(), backup));

        // A profile without a save gets one.
        const auto third = world->SaveOf("0123456789ABCDEF0123456789ABCDEF");
        QVERIFY(!Console::Import(world->folders, third, backup, Keep).error);
        QVERIFY(Read(third.path) == Progress);
        QVERIFY(!Console::Import(world->folders, save, backup, Keep).error);
        QVERIFY(Read(save.path) == Progress);
        QVERIFY(Read(noor.path) == (Snapshot{{"noor.bin", "noor"}}));
        QVERIFY(Read(everyone.path) == (Snapshot{{"island.bin", "everyone"}}));
    }

    void savesOfTheConsoleStayShared() {
        const auto shared = world->SaveOf(Everyone);
        Write(shared.path, Progress);
        Console::Exported exported;
        QVERIFY(!Console::Export(world->folders, shared, world->card, "Lichii", exported));
        const auto found = Console::Find(exported.path);
        QVERIFY(found[0].shared == true);
        Console::Backup backup;
        QVERIFY(!Console::Read(found[0], backup));
        QVERIFY(!Console::Import(world->folders, shared, backup, Keep).error);
        QVERIFY(Read(shared.path) == Progress);
        QVERIFY(!fs::exists(save.path));

        const auto device =
            world->card / "switch" / "Checkpoint" / "device" / "0x0100F2C0115B6000 The Game";
        Write(device / "20261230-100000", Progress);
        QVERIFY(Console::Find(device / "20261230-100000").front().shared == true);
    }

    void refusesBadBackups_data() {
        using Make = std::function<void(const fs::path&)>;
        QTest::addColumn<Make>("make");
        QTest::addColumn<int>("expected");
        const auto row = [](const char* name, ErrorCode expected, Make make) {
            QTest::newRow(name) << std::move(make) << static_cast<int>(expected);
        };
        const auto entry = [&row](const char* name, const char* path, quint32 mode = 0) {
            row(name, ErrorCode::Unsupported, [path, mode](const fs::path& zip) {
                auto entries = JksvEntries(Progress, Meta());
                entries.push_back({QString::fromUtf8(path), "bad", mode});
                WriteZip(zip, entries);
            });
        };
        entry("outside the save", "../outside.bin");
        entry("outside from a folder", "slot_00/../../outside.bin");
        entry("absolute", "/outside.bin");
        entry("a drive", "C:/outside.bin");
        entry("backslashes", "..\\outside.bin");
        entry("a stream of a file", "nothing.bin:hidden");
        entry("a link", "link", 0120777);
        entry("a device", "device", 0020666);
        entry("empty part", "slot_00//x.bin");
        entry("a name of a Windows device", "slot_00/con.sav");
        entry("a device without an extension", "AUX");
        entry("a dot at the end", "progress.");
        entry("a space at the end", "folder /x.bin");
        entry("a question mark", "what?.bin");
        row("a name that is too long for Linux", ErrorCode::Unsupported, [](const fs::path& zip) {
            auto entries = JksvEntries(Progress, Meta());
            entries.push_back({QString(128, QChar(0xE9)), "a"});
            WriteZip(zip, entries);
        });
        row("two records", ErrorCode::Damaged, [](const fs::path& zip) {
            auto entries = JksvEntries(Progress, Meta());
            entries.push_back({QString::fromStdString(MetaName),
                               QByteArray::fromStdString(Meta(Title + 0x10000))});
            WriteZip(zip, entries);
        });
        row("a record that is too long", ErrorCode::Damaged, [](const fs::path& zip) {
            WriteZip(zip, JksvEntries(Progress, Meta() + std::string(5'000, '\0')));
        });
        entry("a control character", "line\nbreak.bin");
        entry("only the case differs", "SLOT_00/Progress.sav");
        row("only the spelling of an accent differs", ErrorCode::Unsupported,
            [](const fs::path& zip) {
                auto entries = JksvEntries(Progress, Meta());
                entries.push_back({QStringLiteral("caf\u00e9/a.bin"), "a"});
                entries.push_back({QStringLiteral("cafe\u0301/a.bin"), "b"});
                WriteZip(zip, entries);
            });
        entry("the same name twice", "nothing.bin");
        entry("a file that is also a folder", "nothing.bin/x.bin");
        entry("a folder that is also a file", "slot_00");
        row("larger than any save", ErrorCode::TooLarge, [](const fs::path& zip) {
            // The size of an entry is 22 bytes before its name in the list.
            auto entries = JksvEntries({}, Meta());
            for (int i = 0; i < 5; ++i) {
                entries.push_back({QStringLiteral("%1.bin").arg(i), "a"});
            }
            WriteZip(zip, entries);
            for (int i = 0; i < 5; ++i) {
                Patch(zip, fmt::format("{}.bin", i), -22, Number(0xFFFF'FFF0, 4));
            }
        });
        row("more than it says", ErrorCode::Damaged, [](const fs::path& zip) {
            WriteZip(zip, JksvEntries({{"a.bin", std::string(5'000'000, 'a')}}, Meta()));
            Patch(zip, "a.bin", -22, Number(10, 4));
        });
        row("less than it says", ErrorCode::Damaged, [](const fs::path& zip) {
            WriteZip(zip, JksvEntries({{"a.bin", "a"}}, Meta()));
            Patch(zip, "a.bin", -22, Number(1'000'000, 4));
        });
        row("too many files", ErrorCode::TooLarge, [](const fs::path& zip) {
            std::vector<Entry> entries;
            for (int i = 0; i <= 100'000; ++i) {
                entries.push_back({QString::number(i), {}});
            }
            WriteZip(zip, entries);
        });
        row("too many folders in the names of files", ErrorCode::TooLarge, [](const fs::path& zip) {
            std::vector<Entry> entries;
            for (int i = 0; i < 400; ++i) {
                entries.push_back(
                    {QString::number(i) + QStringLiteral("/a").repeated(300), QByteArray{"a"}});
            }
            WriteZip(zip, entries);
        });
        row("a path longer than on a console", ErrorCode::TooLarge, [](const fs::path& zip) {
            WriteZip(zip, {{QStringLiteral("a/").repeated(400) + QStringLiteral("a"), "a"}});
        });
        row("a record that is cut off", ErrorCode::Damaged, [](const fs::path& zip) {
            WriteZip(zip, JksvEntries(Progress, Meta().substr(0, 40)));
        });
        row("something else as the record", ErrorCode::Damaged, [](const fs::path& zip) {
            WriteZip(zip, JksvEntries(Progress, std::string(86, 'x')));
        });
        row("cut off", ErrorCode::Damaged, [](const fs::path& zip) {
            WriteZip(zip, JksvEntries(Progress, Meta()));
            const auto data = ReadFile(zip);
            WriteFile(zip, data.substr(0, data.size() / 2));
        });
        row("a changed byte", ErrorCode::Damaged, [](const fs::path& zip) {
            WriteZip(zip, JksvEntries(Progress, Meta()));
            const std::string name = "progress.sav";
            Patch(zip, name, static_cast<std::ptrdiff_t>(name.size()) + 40, "damaged", false);
        });
        row("a wrong checksum", ErrorCode::Damaged, [](const fs::path& zip) {
            WriteZip(zip, JksvEntries({{"a.bin", "a"}}, Meta()));
            Patch(zip, "a.bin", -30, "xxxx");
        });
        row("a wrong checksum of the record", ErrorCode::Damaged, [](const fs::path& zip) {
            WriteZip(zip, JksvEntries(Progress, Meta()));
            Patch(zip, std::string(MetaName), -30, "xxxx");
        });
        row("a password", ErrorCode::Damaged, [](const fs::path& zip) {
            WriteZip(zip, JksvEntries({{"a.bin", "a"}}, Meta()));
            Patch(zip, "a.bin", -38, Number(1, 1));
        });
        row("not a ZIP", ErrorCode::Damaged,
            [](const fs::path& zip) { WriteFile(zip, "PK but not really"); });
        row("nothing at all", ErrorCode::Damaged, [](const fs::path& zip) { WriteFile(zip, ""); });
        row("no game files", ErrorCode::NotOneSave,
            [](const fs::path& zip) { WriteZip(zip, JksvEntries({{"empty/", ""}}, Meta())); });
        row("news of a game", ErrorCode::NotOneSave,
            [](const fs::path& zip) { WriteZip(zip, JksvEntries(Progress, Meta(Title, 2))); });
        row("several backups", ErrorCode::NotOneSave, [](const fs::path& zip) {
            const auto meta = QByteArray::fromStdString(Meta());
            const auto name = QString::fromStdString(MetaName);
            WriteZip(zip, {{QStringLiteral("one/") + name, meta},
                           {QStringLiteral("one/a.bin"), "a"},
                           {QStringLiteral("two/") + name, meta},
                           {QStringLiteral("two/a.bin"), "a"}});
        });
    }

    void refusesBadBackups() {
        using Make = std::function<void(const fs::path&)>;
        QFETCH(const Make, make);
        QFETCH(const int, expected);
        Write(save.path, Older);
        const auto zip = root / "in" / "bad.zip";
        make(zip);
        const auto before = Read(root);
        Console::Backup backup;
        const auto found = Console::Find(zip);
        QCOMPARE(found.size(), std::size_t{1});
        QCOMPARE(static_cast<int>(Console::Read(found[0], backup).code), expected);
        QVERIFY(Read(root) == before);
    }

    void refusesABadRecordInAFolder() {
        for (const auto& record : {Meta().substr(0, 40), std::string(86, 'x'), std::string{},
                                   Meta() + std::string(5'000, '\0')}) {
            Write(root / "in", With(Progress, {{MetaName, ""}}));
            WriteFile(root / "in" / MetaName, record);
            Console::Backup backup;
            QCOMPARE(Console::Read(Console::Find(root / "in").front(), backup).code,
                     ErrorCode::Damaged);
        }
    }

    void refusesLinksInAFolder() {
        Write(root / "in", Progress);
        std::error_code ec;
        fs::create_symlink(root / "backups", root / "in" / "link", ec);
        if (ec) {
            QSKIP("Links are not allowed here");
        }
        Console::Backup backup;
        QCOMPARE(Console::Read(Console::Find(root / "in").front(), backup).code,
                 ErrorCode::Unsupported);
    }

    void backupThatChangesLeavesTheSave() {
        Write(save.path, Older);
        const auto zip = root / "in.zip";
        WriteZip(zip, JksvEntries(Progress, Meta()));
        Console::Backup backup;
        QVERIFY(!Console::Read(Console::Find(zip).front(), backup));
        auto changed = Progress;
        changed["slot_00/caption.jpg"] = "another";
        WriteZip(zip, JksvEntries(changed, Meta()));
        QCOMPARE(Console::Import(world->folders, save, backup, Keep).error.code,
                 ErrorCode::Damaged);
        QVERIFY(Read(save.path) == Older);
        fs::remove(zip);
        QVERIFY(Console::Import(world->folders, save, backup, Keep).error);
        QVERIFY(Read(save.path) == Older);
        for (const auto& [name, data] : Read(world->saves)) {
            QVERIFY(name.find(".lichii-") == std::string::npos);
        }
    }

    void nothingMovesWhileTheGameRuns() {
        Write(save.path, Older);
        WriteZip(root / "in.zip", JksvEntries(Progress, Meta()));
        Console::Backup backup;
        QVERIFY(!Console::Read(Console::Find(root / "in.zip").front(), backup));
        Files::GameLock game;
        QVERIFY(!Files::HoldForGame(world->folders.state, Title, game));
        QCOMPARE(Console::Import(world->folders, save, backup, Keep).error.code,
                 ErrorCode::GameRunning);
        Console::Exported exported;
        QCOMPARE(Console::Export(world->folders, save, world->card, "Lichii", exported).code,
                 ErrorCode::GameRunning);
        QVERIFY(Read(save.path) == Older);
        QVERIFY(Read(world->card).empty());
    }

    void findsTheBackupsOnACard() {
        const auto jksv = world->card / "JKSV";
        const auto checkpoint = world->card / "switch" / "Checkpoint";
        WriteZip(jksv / "The Game" / "new.zip", JksvEntries(Progress, Meta()));
        Write(jksv / "The Game" / "old", Older);
        WriteZip(jksv / "The Game" / "news.zip", JksvEntries(Progress, Meta(Title, 2)));
        WriteZip(jksv / "_TRASH_" / "gone.zip", JksvEntries(Progress, Meta()));
        WriteFile(jksv / "The Game" / "notes.txt", "x");
        Write(checkpoint / "saves" / "0x0100F2C0115B6000 The Game" / "one", Progress);
        Write(checkpoint / "device" / "0x01006F8002326000 Island" / "two", Progress);
        Write(checkpoint / "bcat" / "0x0100F2C0115B6000 The Game" / "news", Progress);
        const auto names = [](const std::vector<Console::Found>& found) {
            QStringList list;
            for (const auto& backup : found) {
                list << QStringLiteral("%1 %2 %3")
                            .arg(QString::fromStdString(
                                     Common::FS::PathToUTF8String(backup.path.filename())),
                                 backup.tool == Tool::Jksv ? QStringLiteral("JKSV")
                                                           : QStringLiteral("Checkpoint"),
                                 QString::number(backup.title_id.value_or(0), 16));
            }
            list.sort();
            return list;
        };
        const QStringList all{QStringLiteral("new.zip JKSV 100f2c0115b6000"),
                              QStringLiteral("old JKSV 0"),
                              QStringLiteral("one Checkpoint 100f2c0115b6000"),
                              QStringLiteral("two Checkpoint 1006f8002326000")};
        QCOMPARE(names(Console::Find(world->card)), all);
        QCOMPARE(names(Console::Find(jksv)), all.first(2));
        QCOMPARE(names(Console::Find(jksv / "The Game")), all.first(2));
        QCOMPARE(names(Console::Find(checkpoint)), all.last(2));
        QCOMPARE(names(Console::Find(checkpoint / "saves")), all.mid(2, 1));
        QCOMPARE(names(Console::Find(checkpoint / "saves" / "0x0100F2C0115B6000 The Game")),
                 all.mid(2, 1));
        // The name of the folder helps the player to pick the game.
        const auto old = Console::Find(jksv / "The Game" / "old");
        QCOMPARE(old.size(), std::size_t{1});
        QCOMPARE(old[0].game_folder, std::string{"The Game"});
        fs::create_directories(root / "empty card" / "JKSV");
        QVERIFY(Console::Find(root / "empty card").empty());
    }

    void comparesNames() {
        QVERIFY(Console::IsSameName("The Legend of Zelda\xE2\x84\xA2: Breath of the Wild",
                                    "The Legend of Zelda Breath of the Wild"));
        QVERIFY(Console::IsSameName("Pok\xC3\xA9mon Sword", "Pokemon Sword"));
        QVERIFY(!Console::IsSameName("Splatoon 2", "Splatoon 3"));
        QVERIFY(!Console::IsSameName("?", "!"));
    }

    void exportGoesToTheFolderThatJksvMade() {
        const auto jksv = world->card / "JKSV";
        const auto target = [&](const fs::path& place) {
            return Console::FindTarget(place, Title, "The Game: Deluxe");
        };
        // Without JKSV it is any folder.
        QVERIFY(target(world->card).folder == world->card);
        QVERIFY(!target(world->card).on_card);

        fs::create_directories(jksv / "Another Game");
        QVERIFY(target(world->card).folder.empty());
        QVERIFY(target(world->card).on_card);

        // A folder with the right name that holds another game is not the right one.
        WriteZip(jksv / "The Game Deluxe" / "a.zip", JksvEntries(Progress, Meta(Other)));
        QVERIFY(target(world->card).folder.empty());
        fs::remove(jksv / "The Game Deluxe" / "a.zip");
        QVERIFY(target(world->card).folder == jksv / "The Game Deluxe");

        // What a backup says is surer than a name.
        Write(jksv / "Das Spiel" / "a", With(Progress, {{MetaName, Meta()}}));
        QVERIFY(target(world->card).folder == jksv / "Das Spiel");
        QVERIFY(target(jksv / "The Game Deluxe").folder == jksv / "Das Spiel");

        fs::remove_all(jksv);
        fs::create_directories(jksv / "0100F2C0115B6000");
        QVERIFY(target(jksv).folder == jksv / "0100F2C0115B6000");
        fs::create_directories(jksv / "chosen by the player");
        fs::remove(jksv / "0100F2C0115B6000");
        QVERIFY(target(jksv / "chosen by the player").folder == jksv / "chosen by the player");
    }

    void exportNeverReplacesABackup() {
        Write(save.path, Progress);
        WriteFile(world->card / "Lichii.zip", "a backup that is there already");
        fs::create_directories(world->card / "Lichii (2).zip");
        Console::Exported first;
        Console::Exported second;
        QVERIFY(!Console::Export(world->folders, save, world->card, "Lichii", first));
        QVERIFY(!Console::Export(world->folders, save, world->card, "Lichii", second));
        QVERIFY(first.path.filename() == "Lichii (3).zip");
        QVERIFY(second.path.filename() == "Lichii (4).zip");
        QCOMPARE(ReadFile(world->card / "Lichii.zip"),
                 std::string{"a backup that is there already"});
        QCOMPARE(Read(world->card).size(), std::size_t{4});
    }

    void exportStaysOutOfTheSave() {
        Write(save.path, Progress);
        const auto before = Read(save.path);
        std::vector<fs::path> places{save.path, save.path / "slot_00", save.path / "." / "empty"};
        std::error_code ec;
        fs::create_directory_symlink(save.path / "slot_00", root / "link", ec);
        if (!ec) {
            places.push_back(root / "link");
        }
        Console::Exported made;
        for (const auto& place : places) {
            QCOMPARE(Console::Export(world->folders, save, place, "Lichii", made).code,
                     ErrorCode::WriteFailed);
        }
        QVERIFY(Read(save.path) == before);
    }

    void exportLeavesOutASizeThatLichiiMadeUp() {
        const auto space = [this](u64 normal, u64 journal) {
            Write(save.path,
                  With(Progress, {{SizeRecord, Number(normal, 8) + Number(journal, 8)}}));
            Console::Exported exported;
            Console::Backup backup;
            if (Console::Export(world->folders, save, world->card, "Lichii", exported) ||
                Console::Read(Console::Find(exported.path).front(), backup)) {
                return std::tuple{u64{1}, u64{1}, false};
            }
            return std::tuple{backup.space, backup.journal, exported.larger};
        };
        // JKSV would enlarge the save on the console to this.
        QVERIFY(space(0xF0000000, 0xF0000000) == std::tuple(u64{0}, u64{0}, false));
        QVERIFY(space(0, 0) == std::tuple(u64{0}, u64{0}, false));
        QVERIFY(space(0x4000000, 0x1000000) == std::tuple(u64{0x4000000}, u64{0x1000000}, false));
        QVERIFY(space(0x80000, 0x80000) == std::tuple(u64{0x80000}, u64{0x80000}, true));
    }

    void exportLeavesOutAnOldRecordOnly() {
        Write(save.path, Progress);
        WriteFile(save.path / MetaName, Meta());
        Console::Exported made;
        QVERIFY(!Console::Export(world->folders, save, world->card, "old record", made));
        WriteFile(save.path / MetaName, "progress");
        QCOMPARE(Console::Export(world->folders, save, world->card, "game file", made).code,
                 ErrorCode::Unsupported);
    }

    void failedExportLeavesNothing() {
        const auto attempt = [this] {
            Console::Exported exported;
            return Console::Export(world->folders, save, world->card, "Lichii", exported).code;
        };
        QCOMPARE(attempt(), ErrorCode::SaveFolderMissing);
        Write(save.path, {{SizeRecord, Number(1, 8) + Number(1, 8)}});
        QCOMPARE(attempt(), ErrorCode::NotOneSave);
        QVERIFY(Read(world->card).empty());
#ifndef _WIN32
        Write(save.path, With(Progress, {{"what?.bin", "x"}}));
        QCOMPARE(attempt(), ErrorCode::Unsupported);
        fs::remove(save.path / "what?.bin");
        if (geteuid() != 0) {
            fs::permissions(world->card, fs::perms::owner_read | fs::perms::owner_exec);
            QCOMPARE(attempt(), ErrorCode::WriteFailed);
            fs::permissions(world->card, fs::perms::owner_all);
        }
        QVERIFY(Read(world->card).empty());
#endif
        Write(save.path, Progress);
        QCOMPARE(attempt(), ErrorCode::None);
    }

private:
    std::optional<QTemporaryDir> directory;
    fs::path root;
    std::optional<World> world;
    Files::Save save;
};

QTEST_GUILESS_MAIN(ConsoleSavesTest)
#include "console_saves.moc"
