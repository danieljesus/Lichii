// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <fmt/format.h>

#include <QTemporaryDir>

#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "sync_world.h"

using namespace SyncWorld;

namespace {

struct Folder {
    Folder() : root{directory.path().toStdU16String()}, place{root / "place"} {
        fs::create_directories(place);
    }

    Pc Make(const std::string& name, const std::string& owner = Mila) const {
        return {root, name, Sync::OpenFolder(place), owner};
    }

    std::vector<fs::path> Zips() const {
        std::vector<fs::path> zips;
        std::error_code ec;
        for (const auto& entry : fs::directory_iterator(place / "Lichii saves" / "saves", ec)) {
            zips.push_back(entry.path());
        }
        std::ranges::sort(zips);
        return zips;
    }

    fs::path FileOfPc(const std::string& name) const {
        for (const auto& entry : fs::directory_iterator(place / "Lichii saves" / "pcs")) {
            if (ReadFile(entry.path()).find("\"name\": \"" + name + "\"") != std::string::npos) {
                return entry.path();
            }
        }
        return {};
    }

    QTemporaryDir directory;
    fs::path root;
    fs::path place;
};

std::string Noise(std::size_t size) {
    std::string noise(size, '\0');
    std::mt19937 random{7};
    std::ranges::generate(noise, [&random] { return static_cast<char>(random()); });
    return noise;
}

/// A backup of the save as it is now, with a list that can be read and files that can't.
void MakeDamagedBackup(const Pc& pc) {
    const auto save = pc.SaveOf();
    const auto made = Backups::BackUpChanged(pc.context.folders, save, 10);
    QVERIFY(!made.error && made.version);
    const auto archive = pc.context.folders.backups / fmt::format("{:016X}", save.key.title_id) /
                         save.key.owner / (made.version->id + ".zip");
    std::fstream file(archive, std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(static_cast<std::streamoff>(fs::file_size(archive) / 2));
    file.write("damaged", 7);
}

} // namespace

class SaveSyncTest final : public QObject {
    Q_OBJECT

private slots:
    void cleanup() {
        Files::SetStepHookForTest({});
    }

    void offUntilThePlayerSetsItUp() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        a.Play("one");
        QVERIFY(!Sync::ReadSettings(a.context.folders.state).on);
        Sync::Preview preview;
        QVERIFY(!Sync::Look(a.context, preview));
        QVERIFY(preview.pcs.empty());
        QVERIFY2(fs::is_empty(folder.place), "looking at a place writes something");
        QVERIFY(!a.Connect());
        QVERIFY(Sync::ReadSettings(a.context.folders.state).on);
        QVERIFY2(folder.Zips().empty(), "connecting sends a save");
    }

    void carriesASaveFromOnePcToAnother() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        // Every PC has its own id for the same profile.
        auto b = folder.Make("Laptop", "FFEEDDCCBBAA99887766554433221100");
        a.Play("one");
        a.Play("another game", Other);
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::UpToDate));

        Sync::Preview preview;
        QVERIFY(!Sync::Look(b.context, preview));
        QCOMPARE(preview.pcs, std::vector<std::string>{"Desktop"});
        QCOMPARE(preview.players.size(), std::size_t{1});
        QCOMPARE(preview.players[0].player.id, Mila);
        QVERIFY(!b.Connect(preview.players[0].player.id));
        QVERIFY(!b.Check());
        QVERIFY(b.Is(State::Newer));
        QCOMPARE(b.Find()->there[0].pc, std::string{"Desktop"});
        QVERIFY(b.Live().empty());
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"one"});
        QCOMPARE(b.Live(Other), std::string{"another game"});

        b.Play("two");
        QVERIFY(!b.Run(Direction::Up));
        QVERIFY(!a.Run(Direction::Up));
        QCOMPARE(a.Live(), std::string{"one"});
        QVERIFY(a.Is(State::Newer));
        QVERIFY(!a.Run());
        QCOMPARE(a.Live(), std::string{"two"});
        QVERIFY(a.HasBackup("one"));
        QVERIFY(!b.Check());
        QVERIFY(b.Is(State::UpToDate));
    }

    void otherPlayersStayApart() {
        const Folder folder;
        const std::string leo = "11111111111111111111111111111111";
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop", leo);
        a.Play("Mila's");
        b.Play("Leo's");
        QVERIFY(!a.Connect(Mila));
        QVERIFY(!b.Connect(leo));
        QVERIFY(!a.Run());
        QVERIFY(!b.Run());
        QVERIFY(!a.Run());
        QCOMPARE(a.Live(), std::string{"Mila's"});
        QCOMPARE(b.Live(), std::string{"Leo's"});
        QVERIFY(a.Is(State::UpToDate));
        QVERIFY(b.Is(State::UpToDate));
    }

    void twoChangedVersionsAlwaysAsk() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        a.Play("desktop");
        b.Play("laptop");
        // The date of a file says nothing: this one is from next year.
        fs::last_write_time(a.SaveOf().path / "slot" / "progress.sav",
                            fs::file_time_type::clock::now() + std::chrono::hours(24 * 365));
        QVERIFY(!a.Run());
        const auto sent = folder.Zips();
        for (int i = 0; i < 3; ++i) {
            QVERIFY(!b.Run());
            QVERIFY(b.Is(State::TwoVersions));
            QCOMPARE(b.Live(), std::string{"laptop"});
        }
        QVERIFY2(folder.Zips() == sent, "something went up before the player chose");

        QVERIFY(!b.ChooseHere());
        QCOMPARE(b.Live(), std::string{"laptop"});
        QVERIFY(b.HasBackup("desktop", true));
        QVERIFY(!a.Run());
        QCOMPARE(a.Live(), std::string{"laptop"});
        QVERIFY(a.HasBackup("desktop"));
        QVERIFY(!b.Check());
        QVERIFY(b.Is(State::UpToDate));
    }

    void chosenFromTheOtherPc() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        // They never were the same.
        a.Play("desktop");
        b.Play("laptop");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        QVERIFY(b.Is(State::TwoVersions));
        QVERIFY(!b.ChooseThere());
        QCOMPARE(b.Live(), std::string{"desktop"});
        QVERIFY(b.HasBackup("laptop", true));
        QVERIFY(!a.Run());
        QCOMPARE(a.Live(), std::string{"desktop"});
        QVERIFY(a.Is(State::UpToDate));
        QVERIFY(!b.Check());
        QVERIFY(b.Is(State::UpToDate));
    }

    void bothChooseAtTheSameTime() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("desktop");
        b.Play("laptop");
        QVERIFY(!a.Connect());
        QVERIFY(!b.Connect());
        // Neither sees the other's yet, so both go up.
        b.flaky->fail_put = "pcs/";
        QVERIFY(b.Run());
        QVERIFY(!a.Run());
        b.flaky->fail_put.reset();
        QVERIFY(!b.Run());
        QVERIFY(!a.Check());
        QVERIFY(!b.Check());
        QVERIFY(a.Is(State::TwoVersions));
        QVERIFY(b.Is(State::TwoVersions));
        // Each takes the other's, and only then hears of it.
        a.flaky->fail_put = "pcs/";
        QVERIFY(a.ChooseThere());
        QVERIFY(!b.ChooseThere());
        a.flaky->fail_put.reset();
        QCOMPARE(a.Live(), std::string{"laptop"});
        QCOMPARE(b.Live(), std::string{"desktop"});
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::TwoVersions));
        QVERIFY(!a.ChooseHere());
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"laptop"});
    }

    void theQuestionIsAboutWhatIsThereNow() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("desktop");
        b.Play("laptop");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Check());
        QVERIFY(b.Is(State::TwoVersions));
        // While the player thinks, both go on.
        a.Play("desktop 2");
        QVERIFY(!a.Run());
        QCOMPARE(b.ChooseThere().problem, Problem::Outdated);
        QCOMPARE(b.Live(), std::string{"laptop"});
        QVERIFY(!b.Check());
        b.Play("laptop 2");
        QCOMPARE(b.ChooseThere().problem, Problem::Outdated);
        QCOMPARE(b.Live(), std::string{"laptop 2"});
    }

    void anotherPcAnswersTheQuestionFirst() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("desktop");
        b.Play("laptop");
        QVERIFY(!a.Connect());
        QVERIFY(!b.Connect());
        // Neither sees the other's yet, so both go up.
        b.flaky->fail_put = "pcs/";
        QVERIFY(b.Run());
        QVERIFY(!a.Run());
        b.flaky->fail_put.reset();
        QVERIFY(!b.Run());
        QVERIFY(!a.Check());
        QVERIFY(!b.Check());
        QVERIFY(a.Is(State::TwoVersions));
        QVERIFY(b.Is(State::TwoVersions));
        QVERIFY(!a.ChooseHere());
        // The same two saves, but the other PC's is the newer one by now.
        QCOMPARE(b.ChooseHere().problem, Problem::Outdated);
        QCOMPARE(b.Live(), std::string{"laptop"});
        QVERIFY(!b.Check());
        QVERIFY(b.Is(State::Newer));
    }

    void threePcs() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        auto c = folder.Make("TV");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        for (auto* const pc : {&b, &c}) {
            QVERIFY(!pc->Connect());
            QVERIFY(!pc->Run());
        }
        // Both send at the same time.
        b.Play("laptop");
        c.Play("tv");
        b.flaky->fail_put = "pcs/";
        QVERIFY(b.Run());
        QVERIFY(!c.Run());
        b.flaky->fail_put.reset();
        QVERIFY(!b.Run());
        // The Desktop didn't play, but it can't know which one to take.
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::TwoVersions));
        QCOMPARE(a.Find()->there.size(), std::size_t{2});
        QCOMPARE(a.Live(), std::string{"one"});
        const auto& there = a.Find()->there;
        const std::size_t tv = there[0].pc == "TV" ? 0 : 1;
        QVERIFY(!a.ChooseThere(tv));
        QCOMPARE(a.Live(), std::string{"tv"});
        QVERIFY(a.HasBackup("laptop", true));
        QVERIFY(a.HasBackup("one", true));
        for (auto* const pc : {&b, &c}) {
            QVERIFY(!pc->Run());
            QCOMPARE(pc->Live(), std::string{"tv"});
            QVERIFY(pc->Is(State::UpToDate));
        }
    }

    void sameSaveOnBothAsksNothing() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("same");
        b.Play("same");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        QVERIFY(b.Is(State::UpToDate));
        b.Play("two");
        QVERIFY(!b.Run());
        QVERIFY(!a.Run());
        QCOMPARE(a.Live(), std::string{"two"});
    }

    void anEarlierVersionThatWasRestoredGoesUp() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        b.Play("two");
        QVERIFY(!b.Run());
        QVERIFY(!a.Run());
        QCOMPARE(a.Live(), std::string{"two"});
        const auto versions = Backups::List(a.context.folders, a.SaveOf().key);
        for (const auto& version : versions) {
            if (a.Live() == "two") {
                QVERIFY(!Backups::Restore(a.context.folders, a.SaveOf(), version.id, 1000).error);
            }
        }
        QCOMPARE(a.Live(), std::string{"one"});
        QVERIFY(!a.Run());
        QCOMPARE(a.Live(), std::string{"one"});
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"one"});
        QVERIFY(b.HasBackup("two"));
    }

    void removedFolderTouchesNoSave() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        for (const bool empty : {false, true}) {
            // The player deletes it, or a network drive isn't mounted and its folder is empty.
            fs::remove_all(folder.place / "Lichii saves");
            if (!empty) {
                fs::remove_all(folder.place);
            }
            for (auto* const pc : {&a, &b}) {
                const auto expected = empty ? Problem::Emptied : Problem::Unreachable;
                QCOMPARE(pc->Check().problem, expected);
                QCOMPARE(pc->Run().problem, expected);
                QCOMPARE(pc->Live(), std::string{"one"});
            }
            QCOMPARE(fs::exists(folder.place), empty);
            fs::create_directories(folder.place);
            QVERIFY2(fs::is_empty(folder.place), "a folder that is gone was made again");
        }
        QVERIFY(!Sync::StartAgain(a.context));
        QVERIFY(!a.Run());
        QCOMPARE(folder.Zips().size(), std::size_t{1});
        QVERIFY(!b.Run());
        QVERIFY(b.Is(State::UpToDate));
        QCOMPARE(b.Live(), std::string{"one"});
    }

    void missingZipsGoUpAgain() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        fs::remove(folder.Zips().at(0));
        QVERIFY(!a.Run());
        QCOMPARE(folder.Zips().size(), std::size_t{1});
        fs::resize_file(folder.Zips().at(0), 20);
        QVERIFY(!a.Run());
        auto b = folder.Make("Laptop");
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"one"});
    }

    void halfUploadedFilesAreNotUsed() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        a.Play("two");
        QVERIFY(!a.Run());
        // The app that syncs the folder brought the small file first.
        const auto zip = folder.Zips().back();
        const auto whole = ReadFile(zip);
        for (const auto& part : {whole.substr(0, whole.size() / 2), std::string{},
                                 std::string(whole.size(), 'x')}) {
            WriteFile(zip, part);
            QVERIFY(!b.Run());
            QCOMPARE(b.Find()->error.problem, Problem::NotThereYet);
            QCOMPARE(b.Live(), std::string{"one"});
        }
        fs::remove(zip);
        QVERIFY(!b.Run());
        QCOMPARE(b.Find()->error.problem, Problem::NotThereYet);
        WriteFile(zip, whole);
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"two"});

        // Half the file of a PC hides that PC, and nothing else.
        const auto pc = folder.FileOfPc("Desktop");
        const auto list = ReadFile(pc);
        WriteFile(pc, list.substr(0, list.size() / 2));
        b.Play("three");
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"three"});
        QVERIFY(!a.Run());
        QCOMPARE(a.Live(), std::string{"three"});
    }

    void filesFromElsewhereAreNotTrusted() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        const auto pc = folder.FileOfPc("Desktop");
        const auto list = ReadFile(pc);
        const auto replace = [&](const std::string& from, const std::string& to) {
            auto text = list;
            const auto at = text.find(from);
            QVERIFY(at != std::string::npos);
            WriteFile(pc, text.replace(at, from.size(), to));
        };
        QVERIFY(!b.Connect());
        replace("\"format\": 1", "\"format\": 2");
        QVERIFY(!b.Run());
        QVERIFY(b.items.empty());
        replace("0400F2C0115B6001-", "../../../../../evil-");
        QVERIFY(!b.Run());
        QVERIFY(b.items.empty());
        // Another save in a whole ZIP.
        replace("\"contents\": \"", "\"contents\": \"0");
        QVERIFY(!b.Run());
        QVERIFY(b.Find()->error);
        QVERIFY(b.Live().empty());
        WriteFile(folder.place / "Lichii saves" / "pcs" / "notes.txt", "hello");
        WriteFile(folder.place / "Lichii saves" / "pcs" / "0123456789abcdef.json", "[1, 2");
        WriteFile(pc, list);
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"one"});
    }

    void brokenConnectionIsMadeUpFor() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        QVERIFY(!a.Connect());
        QVERIFY(!b.Connect());
        a.Play("one");
        a.flaky->failures = 100;
        QCOMPARE(a.Run(Direction::Up).problem, Problem::Unreachable);
        QCOMPARE(a.Check().problem, Problem::Unreachable);
        QCOMPARE(a.Live(), std::string{"one"});
        a.flaky->failures = 0;
        // The save went up, and then the connection broke.
        a.flaky->fail_put = "pcs/";
        QCOMPARE(a.Run(Direction::Up).problem, Problem::Unreachable);
        QVERIFY(!b.Run());
        QVERIFY(b.Live().empty());
        a.flaky->fail_put.reset();
        const int before = a.flaky->puts;
        QVERIFY(!a.Run(Direction::Up));
        QCOMPARE(a.flaky->puts - before, 1);
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"one"});
    }

    void fullOrReadOnlyPlace() {
        for (const auto problem : {Problem::NoRoom, Problem::NotAllowed}) {
            const Folder folder;
            auto a = folder.Make("Desktop");
            a.Play("one");
            a.flaky->refuse = problem;
            QCOMPARE(a.Connect().problem, problem);
            QVERIFY2(!Sync::ReadSettings(a.context.folders.state).on,
                     "sync is on although the place doesn't work");
            a.flaky->refuse = Problem::None;
            QVERIFY(!a.Connect());
            QVERIFY(!a.Run());
            a.Play("two");
            a.flaky->refuse = problem;
            QCOMPARE(a.Run().problem, problem);
            QCOMPARE(a.Live(), std::string{"two"});
            QVERIFY(a.HasBackup("one"));
            QVERIFY(a.HasBackup("two"));
            a.flaky->refuse = Problem::None;
            QVERIFY(!a.Run());
            QVERIFY(a.Is(State::UpToDate));
        }
    }

    void folderThatCantBeWritten() {
#ifdef _WIN32
        QSKIP("Folders have no read-only mode on Windows");
#else
        if (geteuid() == 0) {
            QSKIP("root can write everywhere");
        }
        const Folder folder;
        auto a = folder.Make("Desktop");
        fs::permissions(folder.place, fs::perms::owner_read | fs::perms::owner_exec);
        QCOMPARE(a.Connect().problem, Problem::NotAllowed);
        fs::permissions(folder.place, fs::perms::owner_all);
        QVERIFY(!a.Connect());
#endif
    }

    void uploadThatStopsHalfway() {
#ifdef _WIN32
        QSKIP("Needs a limit for the size of a file");
#else
        const Folder folder;
        auto remote = Sync::OpenFolder(folder.place);
        const auto from = folder.root / "big";
        WriteFile(from, std::string(3 * 1024 * 1024, 'a'));
        std::signal(SIGXFSZ, SIG_IGN);
        rlimit before{};
        getrlimit(RLIMIT_FSIZE, &before);
        rlimit limit = before;
        limit.rlim_cur = 1024 * 1024;
        setrlimit(RLIMIT_FSIZE, &limit);
        const auto error = remote->Put(from, "saves/big.zip", {});
        setrlimit(RLIMIT_FSIZE, &before);
        QVERIFY(error);
        QVERIFY2(folder.Zips().empty(), "a part of a file stays at the place");
        QVERIFY(!remote->Put(from, "saves/big.zip", {}));
        QCOMPARE(fs::file_size(folder.Zips().at(0)), fs::file_size(from));
#endif
    }

    void noRoomForTheBackupHereChangesNothing() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        a.Play("two");
        QVERIFY(!a.Run());
        fs::rename(b.context.folders.backups, b.root / "unplugged");
        QVERIFY(!b.Run());
        QCOMPARE(b.Find()->error.problem, Problem::Local);
        QCOMPARE(b.Find()->error.local.code, Backups::ErrorCode::BackupFolderMissing);
        QCOMPARE(b.Live(), std::string{"one"});
        fs::rename(b.root / "unplugged", b.context.folders.backups);
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"two"});
        QVERIFY(b.HasBackup("one"));
    }

    void saveThatChangesMeanwhileStays() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        a.Play("two");
        QVERIFY(!a.Run());
        // Another program writes to the save after it was compared.
        bool wrote = false;
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step == "published the backup" && !std::exchange(wrote, true)) {
                b.Play("mine");
            }
        });
        QVERIFY(!b.Run());
        Files::SetStepHookForTest({});
        QVERIFY(wrote);
        QCOMPARE(b.Live(), std::string{"mine"});
        QVERIFY(!b.Run());
        QVERIFY(b.Is(State::TwoVersions));
    }

    void runningGameKeepsItsSave() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        a.Play("two");
        QVERIFY(!a.Run());
        Files::GameLock lock;
        QVERIFY(!Files::TakeGameLock(b.context.folders.state, Title, lock,
                                     std::chrono::milliseconds(100)));
        lock.working.Unlock();
        QVERIFY(!b.Run());
        QCOMPARE(b.Find()->error.local.code, Backups::ErrorCode::GameRunning);
        QCOMPARE(b.Live(), std::string{"one"});
        lock = {};
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"two"});
    }

    void deletedSaveIsOnlyOffered() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!Backups::Delete(a.context.folders, a.SaveOf(), 1000).error);
        QVERIFY(!a.Run());
        QVERIFY(a.Live().empty());
        QVERIFY(a.Is(State::Newer));
        QVERIFY(a.Find()->deleted_here);
        QCOMPARE(folder.Zips().size(), std::size_t{1});
        QVERIFY(!a.ChooseThere());
        QCOMPARE(a.Live(), std::string{"one"});
    }

    void newStartAfterADeletedSaveAsks() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("fifty hours");
        QVERIFY(!a.Connect());
        QVERIFY(!b.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"fifty hours"});
        QVERIFY(!Backups::Delete(a.context.folders, a.SaveOf(), 1000).error);
        // Before the game starts, and without a connection.
        a.flaky->failures = 100;
        QVERIFY(!Sync::NoteDeleted(a.context));
        a.Play("new start");
        a.flaky->failures = 0;
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::TwoVersions));
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"fifty hours"});
        QVERIFY(!a.ChooseHere());
        QVERIFY(a.HasBackup("fifty hours", true));
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"new start"});
        QVERIFY(b.HasBackup("fifty hours"));
        // The choice was the answer: it goes on without another question.
        a.Play("two hours");
        QVERIFY(!a.Run());
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"two hours"});
    }

    void deletedSaveThatComesBackContinues() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!Backups::Delete(a.context.folders, a.SaveOf(), 1000).error);
        QVERIFY(!a.Run());
        a.Play("one");
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::UpToDate));
        a.Play("two");
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::UpToDate));
    }

    void gamesThatAreOffStayHere() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        a.Play("one");
        a.Play("private", Other);
        auto settings = a.Settings();
        settings.off.insert("0100000000010000-" + Mila);
        QVERIFY(!Sync::Connect(a.context, settings));
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::Off, Other));
        QCOMPARE(folder.Zips().size(), std::size_t{1});
        QCOMPARE(Sync::ReadSettings(a.context.folders.state).off, settings.off);
    }

    void profilesThatWereNotChosenStayHere() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        a.Play("one");
        const Files::SaveKey guest{Title, "11111111111111111111111111111111"};
        WriteFile(Files::FindSave(a.context.save_root, guest) / "a.sav", "guest");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QCOMPARE(a.items.size(), std::size_t{1});
        QCOMPARE(folder.Zips().size(), std::size_t{1});
    }

    void sharedSaves() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop", "FFEEDDCCBBAA99887766554433221100");
        const Files::SaveKey shared{Title, std::string(32, '0')};
        WriteFile(Files::FindSave(a.context.save_root, shared) / "island.sav", "island");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        QCOMPARE(ReadFile(Files::FindSave(b.context.save_root, shared) / "island.sav"),
                 std::string{"island"});
    }

    void saveInTheNewerLayout() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        // The same save under the title and in the folder that the newer layout uses.
        const auto newer = b.context.save_root / "user" / "save" / "account" /
                           "ffeeddccbbaa99887766554433221100" / "0400F2C0115B6000" / "0";
        WriteFile(newer / "slot" / "progress.sav", "laptop");
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        QCOMPARE(b.items.size(), std::size_t{1});
        QVERIFY(b.Is(State::TwoVersions, 0x0400F2C0115B6000));
        const auto item = b.items[0];
        QVERIFY(!Sync::Choose(b.context, item, item.there[0].contents));
        QVERIFY(!b.Run());
        QCOMPARE(ReadFile(newer / "slot" / "progress.sav"), std::string{"one"});
        QVERIFY(!a.Run());
        QCOMPARE(a.items.size(), std::size_t{1});
        QVERIFY(a.Is(State::UpToDate));
        // And back. The ZIP names the other title of the game.
        WriteFile(newer / "slot" / "progress.sav", "two");
        QVERIFY(!b.Run());
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::UpToDate));
        QCOMPARE(a.Live(), std::string{"two"});
        a.Play("three");
        QVERIFY(!a.Run());
        QVERIFY(!b.Run());
        QCOMPARE(ReadFile(newer / "slot" / "progress.sav"), std::string{"three"});
    }

    void theOtherSaveIsPinnedBeforeTheSwap() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("one");
        b.Play("mine");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        QVERIFY(b.Is(State::TwoVersions));
        const auto mine = b.ContentsOf("mine");
        std::optional<bool> pinned;
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step == "unpacked the version") {
                pinned = std::ranges::any_of(
                    Backups::List(b.context.folders, b.SaveOf().key),
                    [&](const auto& each) { return each.contents == mine && each.pinned; });
            }
        });
        QVERIFY(!b.ChooseThere());
        QCOMPARE(pinned, std::optional{true});
        QCOMPARE(b.Live(), std::string{"one"});
    }

    void choosesWithRoomForOneBackup() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        b.context.keep = 1;
        a.Play("one");
        b.Play("mine");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        QVERIFY(!b.ChooseThere());
        QCOMPARE(b.Live(), std::string{"one"});
        QVERIFY(b.HasBackup("mine", true));
    }

    void pinsTheWholeBackupAndNotADamagedOne() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        const auto mine = Noise(4000);
        a.Play("one");
        b.Play(mine);
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        MakeDamagedBackup(b);
        QVERIFY(!b.HasBackup(mine));
        QVERIFY(!b.ChooseThere());
        QCOMPARE(b.Live(), std::string{"one"});
        const auto key = b.SaveOf().key;
        const auto contents = b.ContentsOf(mine);
        QVERIFY(std::ranges::any_of(
            Backups::List(b.context.folders, key), [&](const auto& version) {
                return version.contents == contents && version.pinned &&
                       !Backups::CopyOut(b.context.folders, key, version.id, b.root / "out.zip");
            }));
    }

    void aGameThatIsOffGetsNothing() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        a.Play("two");
        QVERIFY(!a.Run());
        QVERIFY(!b.Check());
        QVERIFY(b.Is(State::Newer));
        // The list from before, in which the game was still on.
        auto settings = b.Settings();
        settings.off.insert(b.Find()->id);
        QVERIFY(Sync::WriteSettings(b.context.folders.state, settings));
        QCOMPARE(b.ChooseThere().problem, Problem::Outdated);
        QCOMPARE(b.Live(), std::string{"one"});
    }

    void sendsThoughTheLastBackupIsDamaged() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        const auto progress = Noise(4000);
        a.Play(progress);
        QVERIFY(!a.Connect());
        MakeDamagedBackup(a);
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::UpToDate));
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        QVERIFY(b.Live() == progress);
    }

    void stopAfterTheDownloadKeepsTheSave() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        a.Play("two");
        QVERIFY(!a.Run());
        std::stop_source stop;
        b.context.stop = stop.get_token();
        Files::SetStepHookForTest([&](std::string_view step) {
            if (step == "published the backup") {
                stop.request_stop();
            }
        });
        QCOMPARE(b.Run().problem, Problem::Cancelled);
        QCOMPARE(b.Live(), std::string{"one"});
        b.context.stop = {};
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"two"});
    }

    void saveDeletedDuringAnUploadStaysDeleted() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        a.Play("two");
        QVERIFY(!Sync::Run(a.context, Direction::Up, a.items,
                           [&](const Sync::Item& item, std::size_t, std::size_t) {
                               fs::remove_all(item.save.path);
                           }));
        QCOMPARE(a.Live(), std::string{});
    }

    void uploadDoesNotFollowALink() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        a.Play("one");
        QVERIFY(!a.Connect());
        const auto outside = a.root / "outside";
        WriteFile(outside, "untouched");
        auto part = folder.FileOfPc("Desktop");
        part.replace_filename("." + part.filename().string() + ".part");
        std::error_code ec;
        fs::create_symlink(outside, part, ec);
        if (ec) {
            QSKIP("This system doesn't let the test make links");
        }
        QVERIFY(!a.Run());
        QCOMPARE(ReadFile(outside), std::string{"untouched"});
    }

    void gamesOfACollectionStayApart() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        constexpr u64 Collection = 0x010049900F546000;
        for (u64 game = 0; game < 4; ++game) {
            a.Play("game " + std::to_string(game), Collection + game);
        }
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        for (u64 game = 0; game < 4; ++game) {
            QCOMPARE(b.Live(Collection + game), "game " + std::to_string(game));
        }
        b.Play("more", Collection + 2);
        QVERIFY(!b.Run());
        QVERIFY(!a.Run());
        QCOMPARE(a.Live(Collection + 1), std::string{"game 1"});
        QCOMPARE(a.Live(Collection + 2), std::string{"more"});
    }

    void onlyTheLastVersionsStay() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        QVERIFY(!a.Connect());
        for (int i = 0; i < 8; ++i) {
            a.Play("version " + std::to_string(i));
            QVERIFY(!a.Run());
        }
        QCOMPARE(folder.Zips().size(), Sync::VersionsThere);
        auto b = folder.Make("Laptop");
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"version 7"});
    }

    void olderCopyOfLichiisFolder() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        fs::copy(a.context.folders.state, a.root / "old state", fs::copy_options::recursive);
        a.Play("two");
        QVERIFY(!a.Run());
        // The PC goes back to a snapshot, and the player goes on from there.
        fs::remove_all(a.context.folders.state);
        fs::rename(a.root / "old state", a.context.folders.state);
        a.Play("one and a half");
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::TwoVersions));
        QCOMPARE(a.Live(), std::string{"one and a half"});
    }

    void copyOfLichiisFolderOnAnotherPc() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        auto b = folder.Make("Laptop");
        fs::remove_all(b.root);
        fs::copy(a.root, b.root, fs::copy_options::recursive);
        a.Play("desktop");
        b.Play("laptop");
        QVERIFY(!a.Run());
        QVERIFY(!b.Run());
        QVERIFY(b.Is(State::TwoVersions));
        QVERIFY(!b.ChooseHere());
        QVERIFY(!a.Run());
        QCOMPARE(a.Live(), std::string{"laptop"});
    }

    void lostRecordAsks() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        b.Play("two");
        QVERIFY(!b.Run());
        for (const auto& text : {"", "{\"format\": 1", "[]"}) {
            WriteFile(a.context.folders.state / "sync" / "known.json", text);
            a.Play("mine");
            QVERIFY(!a.Run());
            QVERIFY(a.Is(State::TwoVersions));
            QCOMPARE(a.Live(), std::string{"mine"});
        }
    }

    void anotherPlace() {
        const Folder folder;
        const auto second = folder.root / "second";
        fs::create_directories(second);
        auto a = folder.Make("Desktop");
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        const auto first = a.context.remote;
        a.context.remote = Sync::OpenFolder(second);
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QCOMPARE(std::distance(fs::directory_iterator(second / "Lichii saves" / "saves"), {}),
                 std::ptrdiff_t{1});
        // And back: what is there already doesn't go up again.
        a.context.remote = first;
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::UpToDate));
        QCOMPARE(folder.Zips().size(), std::size_t{1});
    }

    void twoWindowsDontSyncAtOnce() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        QVERIFY(!a.Connect());
        Files::FileLock lock;
        QVERIFY(lock.Try(a.context.folders.state / "locks" / "sync", true) ==
                Files::FileLock::Outcome::Locked);
        QCOMPARE(a.Run().problem, Problem::Busy);
        QVERIFY(!a.Check());
    }

    void stopsWhenAsked() {
        const Folder folder;
        auto a = folder.Make("Desktop");
        a.Play("one");
        QVERIFY(!a.Connect());
        std::stop_source stop;
        a.context.stop = stop.get_token();
        stop.request_stop();
        QCOMPARE(a.Run().problem, Problem::Cancelled);
        QVERIFY(folder.Zips().empty());
        a.context.stop = {};
        QVERIFY(!a.Run());
        QCOMPARE(folder.Zips().size(), std::size_t{1});
    }

    void randomPlayNeverLosesAVersion_data() {
        QTest::addColumn<u32>("seed");
        const u32 count = qEnvironmentVariableIntValue("SAVE_SYNC_SEEDS") > 0
                              ? static_cast<u32>(qEnvironmentVariableIntValue("SAVE_SYNC_SEEDS"))
                              : 12;
        for (u32 seed = 1; seed <= count; ++seed) {
            QTest::addRow("seed %u", seed) << seed;
        }
    }

    void randomPlayNeverLosesAVersion() {
        QFETCH(const u32, seed);
        const Folder folder;
        auto a = folder.Make("Desktop");
        auto b = folder.Make("Laptop", "FFEEDDCCBBAA99887766554433221100");
        QVERIFY(!a.Connect());
        QVERIFY(!b.Connect());
        PlayAtRandom(a, b, seed, 60, 30);
    }
};

QTEST_GUILESS_MAIN(SaveSyncTest)

#include "save_sync.moc"
