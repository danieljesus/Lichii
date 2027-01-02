// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdio>
#include <thread>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include "qt_common/util/save_archive.h"
#include "qt_common/util/save_rclone.h"
#include "tests/qt_save_backups/sync_world.h"

using namespace SyncWorld;
using Backups::PathText;

namespace {

/// Set in the environment of a stand-in: how it behaves.
constexpr char StandIn[] = "SAVE_RCLONE_STAND_IN";
const QString Password = QStringLiteral("correct \u00e4 horse");

/// What Lichii uses of rclone, for PCs without it. "box:" is a folder next to the configuration.
int ActAsRclone(const QStringList& arguments) {
    const auto fail = [](int code, const char* text) {
        std::fprintf(stderr, "2027/01/01 01:02:03 ERROR : Attempt 1/1 failed\n%s\n", text);
        return code;
    };
    const auto mode = qEnvironmentVariable(StandIn);
    const auto split = arguments.indexOf(QStringLiteral("--"));
    if (split < 2 || !arguments.contains(QStringLiteral("--ask-password=false"))) {
        return fail(1, "Failed to start: unexpected arguments");
    }
    if (mode == QStringLiteral("locked") && qEnvironmentVariable("RCLONE_CONFIG_PASS") != Password) {
        return fail(1, "Failed to load config file \"c\": unable to decrypt configuration and not "
                       "allowed to ask for password - set RCLONE_CONFIG_PASS to your configuration "
                       "password");
    }
    if (mode == QStringLiteral("silent")) {
        std::this_thread::sleep_for(std::chrono::seconds(20));
        return 1;
    }
    const auto command = arguments[1];
    if (command == QStringLiteral("listremotes")) {
        std::fputs("box:\nmy drive:\n", stdout);
        return 0;
    }
    const auto box = QFileInfo(qEnvironmentVariable("RCLONE_CONFIG")).dir().filePath(
        QStringLiteral("box/"));
    std::vector<fs::path> paths;
    for (auto path : arguments.mid(split + 1)) {
        if (path.startsWith(QStringLiteral("box:"))) {
            path = box + path.mid(4);
        } else if (path.startsWith(QStringLiteral("gone:"))) {
            return fail(1, "Failed to create file system for \"gone:\": didn't find section in "
                           "config file");
        }
        paths.emplace_back(path.toStdU16String());
    }
    if (command == QStringLiteral("lsjson")) {
        if (!fs::is_directory(paths[0])) {
            return fail(3, "Failed to lsjson: error in ListJSON: directory not found");
        }
        QJsonArray list;
        for (const auto& entry : fs::directory_iterator(paths[0])) {
            if (entry.is_regular_file() && !arguments.contains(QStringLiteral("--dirs-only"))) {
                list.append(QJsonObject{{QStringLiteral("Name"), PathText(entry.path().filename())},
                                        {QStringLiteral("Size"),
                                         static_cast<qint64>(entry.file_size())}});
            }
        }
        std::puts(QJsonDocument(list).toJson().constData());
        return 0;
    }
    if (command == QStringLiteral("deletefile")) {
        return fs::remove(paths[0]) ? 0 : fail(1, "Failed to deletefile: it doesn't exist");
    }
    if (!fs::exists(paths[0])) {
        return fail(3, "Failed to copyto: directory not found");
    }
    if (mode == QStringLiteral("full") && arguments.last().startsWith(QStringLiteral("box:"))) {
        return fail(1, "Failed to copyto: googleapi: Error 403: The user's Drive storage quota has "
                       "been exceeded., storageQuotaExceeded");
    }
    if (command == QStringLiteral("copyto")) {
        fs::create_directories(paths[1].parent_path());
        fs::copy_file(paths[0], paths[1], fs::copy_options::overwrite_existing);
        return 0;
    }
    if (command == QStringLiteral("copy")) {
        for (const auto& entry : fs::directory_iterator(paths[0])) {
            fs::copy_file(entry.path(), paths[1] / entry.path().filename(),
                          fs::copy_options::overwrite_existing);
        }
        return 0;
    }
    return fail(1, "Failed: unknown command");
}

/// An rclone with one place, "box:", that is a folder on this PC.
struct Box {
    explicit Box(bool real) {
        root = fs::path{directory.path().toStdU16String()};
        fs::create_directories(root / "box");
        WriteFile(root / "rclone.conf",
                  "[box]\ntype = alias\nremote = " + PathText(root / "box").toStdString() + "\n");
        before = ReadFile(root / "rclone.conf");
        chosen = qgetenv("RCLONE_CONFIG");
        qputenv("RCLONE_CONFIG", PathText(root / "rclone.conf").toUtf8());
        if (real) {
            qunsetenv(StandIn);
            program = Sync::FindRclone();
        } else {
            qputenv(StandIn, "works");
            program = fs::path{QCoreApplication::applicationFilePath().toStdU16String()};
        }
    }
    ~Box() {
        qunsetenv(StandIn);
        if (chosen.isNull()) {
            qunsetenv("RCLONE_CONFIG");
        } else {
            qputenv("RCLONE_CONFIG", chosen);
        }
    }

    std::unique_ptr<Sync::Remote> Open(const std::string& folder = "box:",
                                       std::optional<QString> password = {}) const {
        return Sync::OpenRclone(program, folder, [password] { return password; });
    }

    fs::path Place() const {
        return root / "box" / Sync::RemoteFolderName;
    }

    QTemporaryDir directory;
    fs::path root;
    fs::path program;
    std::string before;
    /// What RCLONE_CONFIG was.
    QByteArray chosen;
};

Problem ListOf(Sync::Remote& remote) {
    std::vector<Sync::RemoteFile> files;
    return remote.List("saves", files, {}).problem;
}

} // namespace

class SaveRcloneTest final : public QObject {
    Q_OBJECT

    void AddPrograms() {
        QTest::addColumn<bool>("real");
        QTest::addRow("stand-in") << false;
        if (!Sync::FindRclone().empty()) {
            QTest::addRow("rclone") << true;
        }
    }

private slots:
    void carriesASaveFromOnePcToAnother_data() {
        AddPrograms();
    }

    void carriesASaveFromOnePcToAnother() {
        QFETCH(const bool, real);
        const Box box{real};
        Pc a{box.root, "Desktop", box.Open()};
        Pc b{box.root, "Laptop", box.Open(), "FFEEDDCCBBAA99887766554433221100"};
        a.Play(std::string(300'000, 'x'));
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        Sync::Preview preview;
        QVERIFY(!Sync::Look(b.context, preview));
        QCOMPARE(preview.players.size(), std::size_t{1});
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string(300'000, 'x'));
        b.Play("two");
        QVERIFY(!b.Run());
        QVERIFY(!a.Run());
        QCOMPARE(a.Live(), std::string{"two"});
        // Older versions go away.
        for (int i = 0; i < 8; ++i) {
            a.Play("more " + std::to_string(i));
            QVERIFY(!a.Run());
        }
        std::vector<Sync::RemoteFile> files;
        QVERIFY(!a.context.remote->List("saves", files, {}));
        QCOMPARE(files.size(), Sync::VersionsThere + 1);
        QVERIFY(std::ranges::all_of(files, [](const auto& file) { return file.size > 100; }));
        QCOMPARE(ReadFile(box.root / "rclone.conf"), box.before);
    }

    void replacesFilesWhateverTheEnvironmentSays() {
        if (Sync::FindRclone().empty()) {
            QSKIP("rclone isn't installed");
        }
        const Box box{true};
        const auto remote = box.Open();
        qputenv("RCLONE_IGNORE_EXISTING", "true");
        for (const std::string text : {"one", "two"}) {
            WriteFile(box.root / "up", text);
            QVERIFY(!remote->Put(box.root / "up", "pcs/a.json", {}));
        }
        qunsetenv("RCLONE_IGNORE_EXISTING");
        QCOMPARE(ReadFile(box.Place() / "pcs" / "a.json"), std::string{"two"});
    }

    void removedFolderTouchesNoSave_data() {
        AddPrograms();
    }

    void removedFolderTouchesNoSave() {
        QFETCH(const bool, real);
        const Box box{real};
        fs::create_directories(box.root / "box" / "my games");
        Pc a{box.root, "Desktop", box.Open("box:my games")};
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(fs::exists(box.root / "box" / "my games" / Sync::RemoteFolderName / "saves"));
        fs::remove_all(box.root / "box" / "my games" / Sync::RemoteFolderName);
        QCOMPARE(a.Run().problem, Problem::Emptied);
        QVERIFY(!Sync::StartAgain(a.context));
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::UpToDate));
        fs::remove_all(box.root / "box" / "my games");
        QCOMPARE(a.Run().problem, Problem::NoFolder);
        QCOMPARE(a.Live(), std::string{"one"});
    }

    void halfAFileIsNeverTaken_data() {
        AddPrograms();
    }

    void halfAFileIsNeverTaken() {
        QFETCH(const bool, real);
        const Box box{real};
        Pc a{box.root, "Desktop", box.Open()};
        Pc b{box.root, "Laptop", box.Open()};
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        a.Play("two");
        QVERIFY(!a.Run());
        fs::path newest;
        for (const auto& entry : fs::directory_iterator(box.Place() / "saves")) {
            newest = std::max(newest, entry.path());
        }
        fs::resize_file(newest, 200);
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"one"});
        // The PC that sent it sees that it is too small, and sends it again.
        QVERIFY(!a.Run());
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"two"});
        QVERIFY(!a.context.remote->Remove("saves/not there.zip", {}));
        QCOMPARE(a.context.remote->Get("saves/not there.zip", box.root / "down", {}).problem,
                 Problem::Missing);
    }

    void places_data() {
        AddPrograms();
    }

    void places() {
        QFETCH(const bool, real);
        const Box box{real};
        std::vector<std::string> names;
        QVERIFY(!Sync::ListRclonePlaces(box.program, {}, names, {}));
        QCOMPARE(names, real ? (std::vector<std::string>{"box"})
                             : (std::vector<std::string>{"box", "my drive"}));
        QCOMPARE(ListOf(*box.Open("box:")), Problem::None);
        QCOMPARE(ListOf(*box.Open("box:nowhere")), Problem::NoFolder);
        std::vector<Sync::RemoteFile> files;
        const auto gone = box.Open("gone:")->List("saves", files, {});
        QCOMPARE(gone.problem, Problem::Rclone);
        QVERIFY2(gone.detail.ends_with("didn't find section in config file"), gone.detail.c_str());
        QCOMPARE(Sync::ListRclonePlaces(box.root / "no rclone", {}, names, {}).problem,
                 Problem::NoRclone);
    }

    void lockedConfiguration() {
        const Box box{false};
        qputenv(StandIn, "locked");
        std::vector<std::string> names;
        const auto without = Sync::ListRclonePlaces(box.program, {}, names, {});
        QCOMPARE(without.problem, Problem::SignIn);
        QCOMPARE(without.detail, std::string{Sync::NoPassword});
        const auto with = [](const QString& password) {
            return [password] { return std::optional{password}; };
        };
        const auto wrong = Sync::ListRclonePlaces(box.program, with(QStringLiteral("no")), names, {});
        QCOMPARE(wrong.problem, Problem::SignIn);
        QVERIFY(wrong.detail != Sync::NoPassword);
        QVERIFY(!Sync::ListRclonePlaces(box.program, with(Password), names, {}));
        QCOMPARE(names.size(), std::size_t{2});
        QCOMPARE(ListOf(*box.Open("box:", Password)), Problem::None);
    }

    void fullPlace() {
        const Box box{false};
        Pc a{box.root, "Desktop", box.Open()};
        QVERIFY(!a.Connect());
        a.Play("one");
        qputenv(StandIn, "full");
        QCOMPARE(a.Run().problem, Problem::NoRoom);
        QCOMPARE(a.Live(), std::string{"one"});
        qputenv(StandIn, "works");
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::UpToDate));
    }

    void stopsAtOnce() {
        const Box box{false};
        qputenv(StandIn, "silent");
        std::stop_source stop;
        std::jthread stopping{[&stop] {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            stop.request_stop();
        }};
        QElapsedTimer time;
        time.start();
        std::vector<Sync::RemoteFile> files;
        QCOMPARE(box.Open()->List("saves", files, stop.get_token()).problem, Problem::Cancelled);
        QVERIFY(time.elapsed() < 5000);
    }

    void randomPlayNeverLosesAVersion_data() {
        QTest::addColumn<bool>("real");
        QTest::addColumn<u32>("seed");
        const int wanted = qEnvironmentVariableIntValue("SAVE_SYNC_SEEDS");
        for (const bool real : {false, true}) {
            if (real && Sync::FindRclone().empty()) {
                continue;
            }
            for (u32 seed = 1; seed <= static_cast<u32>(wanted > 0 ? wanted : 1); ++seed) {
                QTest::addRow("%s %u", real ? "rclone" : "stand-in", seed) << real << seed;
            }
        }
    }

    void randomPlayNeverLosesAVersion() {
        QFETCH(const bool, real);
        QFETCH(const u32, seed);
        const Box box{real};
        Pc a{box.root, "Desktop", box.Open()};
        Pc b{box.root, "Laptop", box.Open(), "FFEEDDCCBBAA99887766554433221100"};
        QVERIFY(!a.Connect());
        QVERIFY(!b.Connect());
        PlayAtRandom(a, b, seed, 20, 20);
    }

    /// Set SAVE_SYNC_RCLONE to a place such as "drive:folder" to try a real one, with the rclone
    /// and the configuration of this PC. Lichii's folder there is removed.
    void realPlace() {
        const auto place = qEnvironmentVariable("SAVE_SYNC_RCLONE").toStdString();
        if (place.empty()) {
            QSKIP("SAVE_SYNC_RCLONE isn't set");
        }
        const auto program = Sync::FindRclone();
        const auto open = [&](const std::string& folder) {
            return Sync::OpenRclone(program, folder, [] { return std::optional<QString>{}; });
        };
        for (const std::string folder : {"saves", "pcs"}) {
            const auto remote = open(place);
            std::vector<Sync::RemoteFile> files;
            const auto error = remote->List(folder, files, {});
            QVERIFY2(!error, error.detail.c_str());
            for (const auto& file : files) {
                QVERIFY(!remote->Remove(folder + "/" + file.name, {}));
            }
        }
        const QTemporaryDir directory;
        const fs::path root{directory.path().toStdU16String()};
        Pc a{root, "Desktop", open(place)};
        Pc b{root, "Laptop", open(place)};
        QVERIFY(!a.Connect());
        QVERIFY(!b.Connect());
        std::string large(20'000'000, '\0');
        std::mt19937 random{5};
        std::ranges::generate(large, [&random] { return static_cast<char>(random()); });
        a.Play(large);
        const auto error = a.Run();
        QVERIFY2(!error, error.detail.c_str());
        QVERIFY(!b.Run());
        QVERIFY(b.Live() == large);
        QCOMPARE(a.context.remote->Get("saves/not there.zip", root / "down", {}).problem,
                 Problem::Missing);
        QVERIFY(!a.context.remote->Remove("saves/not there.zip", {}));
        PlayAtRandom(a, b, 3, 20, 20);
    }
};

int main(int argc, char* argv[]) {
    QCoreApplication app{argc, argv};
    if (qEnvironmentVariableIsSet(StandIn)) {
        return ActAsRclone(app.arguments());
    }
    SaveRcloneTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "save_rclone.moc"
