// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include <QTest>

#include "qt_common/util/save_sync.h"

/// What the tests of save sync share: made-up PCs and a connection that breaks.
namespace SyncWorld {

namespace fs = std::filesystem;
namespace Files = FrontendCommon::SaveFiles;
namespace Backups = QtCommon::SaveBackups;
namespace Sync = QtCommon::SaveSync;
using Sync::Direction;
using Sync::Problem;
using Sync::State;

inline constexpr u64 Title = 0x0400F2C0115B6001;
inline constexpr u64 Other = 0x0100000000010000;
inline const std::string Mila = "00112233445566778899AABBCCDDEEFF";

inline std::string ReadFile(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

inline void WriteFile(const fs::path& path, std::string_view data) {
    fs::create_directories(path.parent_path());
    std::ofstream file(path, std::ios::binary);
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
}

/// Breaks the connection before, during or after a call, and can be out of room or read-only.
class Flaky final : public Sync::Remote {
public:
    explicit Flaky(std::unique_ptr<Remote> inner_) : inner{std::move(inner_)} {}

    Sync::RemoteError List(const std::string& folder, std::vector<Sync::RemoteFile>& files,
                           std::stop_token stop) override {
        return Broken() ? Lost() : inner->List(folder, files, stop);
    }
    Sync::RemoteError Get(const std::string& path, const fs::path& to,
                          std::stop_token stop) override {
        if (Broken()) {
            WriteFile(to, "half");
            return Lost();
        }
        ++gets;
        return inner->Get(path, to, stop);
    }
    Sync::RemoteError Put(const fs::path& from, const std::string& path,
                          std::stop_token stop) override {
        ++puts;
        if (refuse != Problem::None) {
            return {refuse, "refused"};
        }
        if (fail_put && path.starts_with(*fail_put)) {
            return Lost();
        }
        if (Broken()) {
            if (random() % 2 == 0) {
                // A server that keeps half a file under the real name.
                const auto data = ReadFile(from);
                const auto half = from.parent_path() / "half";
                WriteFile(half, std::string_view{data}.substr(0, random() % (data.size() + 1)));
                void(inner->Put(half, path, stop));
            } else {
                // All of it arrived, but the answer didn't.
                void(inner->Put(from, path, stop));
            }
            return Lost();
        }
        return inner->Put(from, path, stop);
    }
    Sync::RemoteError Remove(const std::string& path, std::stop_token stop) override {
        return Broken() ? Lost() : inner->Remove(path, stop);
    }

    /// Calls in a hundred that fail.
    u32 failures = 0;
    Problem refuse = Problem::None;
    std::optional<std::string> fail_put;
    int puts = 0;
    int gets = 0;
    std::mt19937 random{1};

private:
    bool Broken() {
        return failures != 0 && random() % 100 < failures;
    }
    static Sync::RemoteError Lost() {
        return {Problem::Unreachable, "lost"};
    }

    std::unique_ptr<Remote> inner;
};

struct Pc {
    Pc(const fs::path& root_, std::string name_, std::unique_ptr<Sync::Remote> remote,
       std::string owner_ = Mila)
        : root{root_ / name_}, name{std::move(name_)}, owner{std::move(owner_)},
          flaky{std::make_shared<Flaky>(std::move(remote))},
          context{.folders = {root / "state", root / "backups"},
                  .save_root = root / "nand",
                  .keep = 1000,
                  .machine = name,
                  .remote = flaky} {
        fs::create_directories(context.folders.backups);
    }

    Sync::Settings Settings(const std::string& player = Mila) const {
        return {.on = true, .folder = "", .pc_name = name, .players = {{owner, {player, "Mila"}}},
                .off = {}};
    }

    Sync::Error Connect(const std::string& player = Mila) {
        return Sync::Connect(context, Settings(player));
    }

    Files::Save SaveOf(u64 title = Title) const {
        const Files::SaveKey key{title, owner};
        return {key, Files::FindSave(context.save_root, key)};
    }

    /// The game saves something.
    void Play(const std::string& progress, u64 title = Title) const {
        WriteFile(SaveOf(title).path / "slot" / "progress.sav", progress);
    }

    /// What the game would load, or nothing.
    std::string Live(u64 title = Title) const {
        const auto file = SaveOf(title).path / "slot" / "progress.sav";
        return fs::exists(file) ? ReadFile(file) : std::string{};
    }

    /// Whether a backup that can be restored has this.
    bool HasBackup(const std::string& progress, bool pinned = false, u64 title = Title) const {
        const auto key = SaveOf(title).key;
        const auto contents = ContentsOf(progress);
        for (const auto& version : Backups::List(context.folders, key)) {
            if (version.contents == contents && !version.damaged && (version.pinned || !pinned)) {
                return !Backups::CopyOut(context.folders, key, version.id, root / "probe.zip");
            }
        }
        return false;
    }

    /// How the engine names a save in which the game saved this.
    std::string ContentsOf(const std::string& progress) const {
        const Files::Save probe{SaveOf().key, root / "probe"};
        fs::remove_all(probe.path);
        WriteFile(probe.path / "slot" / "progress.sav", progress);
        std::string contents;
        void(Backups::ReadContents({root / "no state", root / "no backups"}, probe, contents));
        return contents;
    }

    Sync::Error Run(Direction direction = Direction::Both) {
        return Sync::Run(context, direction, items);
    }

    Sync::Error Check() {
        return Sync::Check(context, items);
    }

    /// The item of a title after the last Run or Check.
    const Sync::Item* Find(u64 title = Title) const {
        const auto it = std::ranges::find_if(
            items, [title](const auto& item) { return item.save.key.title_id == title; });
        return it == items.end() ? nullptr : &*it;
    }

    bool Is(State state, u64 title = Title) const {
        const auto* const item = Find(title);
        return item && item->state == state && !item->error;
    }

    Sync::Error Choose(const std::string& contents) {
        if (auto error = Sync::Choose(context, *Find(), contents)) {
            return error;
        }
        return Run(Direction::Up);
    }
    Sync::Error ChooseHere() {
        return Choose(std::string{Find()->here.contents});
    }
    Sync::Error ChooseThere(std::size_t index = 0) {
        return Choose(std::string{Find()->there.at(index).contents});
    }

    fs::path root;
    std::string name;
    std::string owner;
    std::shared_ptr<Flaky> flaky;
    Sync::Context context;
    std::vector<Sync::Item> items;
};

/// Two PCs play, sync, choose, restore and delete at random while the connection keeps breaking.
/// Every state that a game ever saved has to stay in a save or a whole backup, and a save may only
/// be replaced without a question by one that continues it.
inline void PlayAtRandom(Pc& a, Pc& b, u32 seed, int steps, u32 failures) {
    std::mt19937 random{seed};
    for (auto* const pc : {&a, &b}) {
        pc->flaky->random.seed(seed + 7);
    }
    // For each state, the states that it continues.
    std::map<std::string, std::set<std::string>> history{{"", {}}};
    std::map<std::string, std::string> names;
    int number = 0;
    const auto check = [&](const std::string& what, bool read = false) {
        std::set<std::string> kept;
        for (const auto* const pc : {&a, &b}) {
            kept.insert(pc->ContentsOf(pc->Live()));
            for (const auto& version : Backups::List(pc->context.folders, pc->SaveOf().key)) {
                if (!version.damaged) {
                    kept.insert(version.contents);
                }
            }
        }
        for (const auto& [contents, progress] : names) {
            if (!kept.contains(contents) ||
                (read && a.Live() != progress && b.Live() != progress && !a.HasBackup(progress) &&
                 !b.HasBackup(progress))) {
                QFAIL(qPrintable(QStringLiteral("seed %1: %2 is lost after %3")
                                     .arg(seed)
                                     .arg(QString::fromStdString(progress),
                                          QString::fromStdString(what))));
            }
        }
    };
    const auto replaced_well = [&](const std::string& before, const std::string& after) {
        return before == after || before.empty() || history[after].contains(before);
    };
    const auto choose = [&](Pc& pc) {
        if (!pc.Is(State::TwoVersions)) {
            return;
        }
        const auto here = pc.Live();
        const bool keep = !here.empty() && random() % 2 == 0;
        const auto sides = pc.Find()->there;
        void(keep ? pc.ChooseHere() : pc.ChooseThere(random() % sides.size()));
        const auto now = pc.Live();
        const auto failures_now = std::exchange(pc.flaky->failures, 0);
        QVERIFY(!pc.Check());
        pc.flaky->failures = failures_now;
        if (!pc.Is(State::TwoVersions)) {
            // The player decided that the one that is here now continues all of them.
            auto continued = history[here];
            continued.insert(here);
            for (const auto& side : sides) {
                const auto& other = names.at(side.contents);
                continued.insert(other);
                continued.insert(history[other].begin(), history[other].end());
            }
            history[now].merge(continued);
        }
        if (now != here && !here.empty()) {
            QVERIFY2(pc.HasBackup(here, true), "the save that was not chosen is not pinned");
        }
    };
    for (int step = 0; step < steps; ++step) {
        auto& pc = random() % 2 == 0 ? a : b;
        pc.flaky->failures = random() % 3 == 0 ? 0 : failures;
        const auto before = pc.Live();
        const auto dice = random() % 100;
        std::string what;
        if (dice < 35) {
            QVERIFY(!Sync::NoteDeleted(pc.context));
            const auto next = pc.name + " " + std::to_string(++number);
            pc.Play(next);
            auto& continues = history[next];
            continues = history[before];
            continues.insert(before);
            names[pc.ContentsOf(next)] = next;
            // The backup that Lichii makes when the game stops.
            QVERIFY(!Backups::BackUpChanged(pc.context.folders, pc.SaveOf(), 1000).error);
            what = "playing";
        } else if (dice < 55) {
            void(pc.Run(Direction::Up));
            QCOMPARE(pc.Live(), before);
            what = "sending";
        } else if (dice < 80) {
            void(pc.Run());
            QVERIFY2(replaced_well(before, pc.Live()),
                     qPrintable(QStringLiteral("seed %1: %2 replaced %3 without a question")
                                    .arg(seed)
                                    .arg(QString::fromStdString(pc.Live()),
                                         QString::fromStdString(before))));
            what = "syncing";
        } else if (dice < 95) {
            if (!pc.Check()) {
                choose(pc);
            }
            if (QTest::currentTestFailed()) {
                return;
            }
            what = "choosing";
        } else if (!before.empty()) {
            QVERIFY(!Backups::Delete(pc.context.folders, pc.SaveOf(), 1000).error);
            what = "deleting";
        }
        check(what);
        if (QTest::currentTestFailed()) {
            return;
        }
    }
    // With a good connection they end up with the same save.
    a.flaky->failures = b.flaky->failures = 0;
    for (int round = 0; round < 4; ++round) {
        for (auto* const pc : {&a, &b}) {
            QVERIFY(!pc->Run());
            QVERIFY(!pc->Check());
            if (pc->Is(State::Newer)) {
                QVERIFY(!pc->ChooseThere());
            } else {
                choose(*pc);
            }
            check("the end", round == 3);
            if (QTest::currentTestFailed()) {
                return;
            }
        }
    }
    QCOMPARE(a.Live(), b.Live());
    QVERIFY(number == 0 || !a.Live().empty());
    for (auto* const pc : {&a, &b}) {
        QVERIFY(!pc->Check());
        QVERIFY(number == 0 || pc->Is(State::UpToDate));
    }
}

} // namespace SyncWorld
