// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <fmt/format.h>

#include <QDir>
#include <QPointer>

#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "core/core.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "frontend_common/data_manager.h"
#include "lichii/save_manager.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"
#include "qt_common/util/game.h"

namespace fs = std::filesystem;
namespace Backups = QtCommon::SaveBackups;
namespace Files = FrontendCommon::SaveFiles;

namespace {

SaveManager* instance = nullptr;

QString PathText(const fs::path& path) {
    auto text = QString::fromStdString(Common::FS::PathToUTF8String(path));
    if (text.startsWith(QStringLiteral("\\\\?\\"))) {
        text.remove(0, 4);
    }
    return QDir::toNativeSeparators(text);
}

QString SizeText(u64 bytes) {
    return QString::fromStdString(FrontendCommon::DataManager::ReadableBytesSize(bytes));
}

} // namespace

SaveState ReadState(const Backups::Folders& folders, Backups::Save save, bool on_disk) {
    SaveState state{.save = std::move(save)};
    state.latest = Backups::Latest(folders, state.save.key);
    state.has_versions = state.latest || !Backups::List(folders, state.save.key).empty();
    if (!on_disk) {
        return state;
    }
    Backups::Tree tree;
    state.error = Files::Scan(state.save.path, tree);
    state.exists = state.error || !tree.IsEmpty();
    state.size = tree.size;
    state.files = static_cast<u32>(tree.files.size());
    state.saved = tree.modified / 1'000'000;
    state.backed_up =
        state.exists && !state.error && Backups::IsBackedUp(folders, state.save, tree);
    return state;
}

std::vector<SaveState> ReadSaves(const Backups::Folders& folders, const fs::path& save_root,
                                 const std::string& owner, std::optional<u64> title_id) {
    const auto wanted = [&](const Backups::SaveKey& key) {
        return Files::IsGame(key.title_id) && (key.owner == owner || key.IsShared()) &&
               (!title_id || Files::BaseTitle(key.title_id) == Files::BaseTitle(*title_id));
    };
    std::vector<SaveState> states;
    for (auto& save : Files::FindSaves(save_root)) {
        if (wanted(save.key)) {
            states.push_back(ReadState(folders, std::move(save), true));
        }
    }
    for (const auto& key : Backups::Keys(folders)) {
        const bool known = std::ranges::any_of(
            states, [&key](const SaveState& state) { return state.save.key == key; });
        if (known || !wanted(key)) {
            continue;
        }
        const auto path = Files::FindSave(save_root, key);
        std::error_code ec;
        auto state = ReadState(folders, {key, path}, fs::exists(path, ec));
        // A save in the newer layout can have its backups under the id it had before.
        const auto same = std::ranges::find(
            states, path, [](const SaveState& other) -> const auto& { return other.save.path; });
        if (same != states.end() && !same->has_versions) {
            *same = std::move(state);
        } else {
            states.push_back(std::move(state));
        }
    }
    std::erase_if(states,
                  [](const SaveState& state) { return !state.exists && !state.has_versions; });
    return states;
}

Backups::SaveKey FindSaveOf(const fs::path& save_root, u64 title_id, const std::string& owner,
                            const std::set<u64>& library) {
    const u64 base = Files::BaseTitle(title_id);
    std::optional<u64> in_library;
    if (library.contains(title_id)) {
        in_library = title_id;
    } else if (const auto it = library.lower_bound(base);
               it != library.end() && Files::BaseTitle(*it) == base) {
        in_library = *it;
    }
    Backups::SaveKey best{in_library.value_or(title_id), owner};
    int best_rank = 0;
    for (const auto& save : Files::FindSaves(save_root)) {
        if (save.key.owner != owner || Files::BaseTitle(save.key.title_id) != base ||
            (save.key.title_id != in_library && library.contains(save.key.title_id))) {
            continue;
        }
        // The game can have made an empty one under its other id.
        Files::Tree tree;
        const bool used = Files::Scan(save.path, tree) || !tree.IsEmpty();
        if (!used && in_library) {
            continue;
        }
        const int rank = (used ? 4 : 1) + (save.key.title_id == in_library) * 2 +
                         (save.key.title_id == title_id);
        if (rank > best_rank) {
            best = save.key;
            best_rank = rank;
        }
    }
    return best;
}

SaveManager::SaveManager(QObject* parent) : QObject(parent) {
    instance = this;
    pool.setMaxThreadCount(4);
}

SaveManager::~SaveManager() {
    session.reset();
    pool.waitForDone();
    instance = nullptr;
}

SaveManager* SaveManager::Instance() {
    return instance;
}

fs::path SaveManager::DefaultBackupFolder() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "save_backups";
}

Backups::Folders SaveManager::Folders() {
    const auto& chosen = UISettings::values.save_backup_folder.GetValue();
    Backups::Folders folders{Files::StateFolder(), Files::FromUtf8(chosen)};
    if (chosen.empty()) {
        folders.backups = DefaultBackupFolder();
        void(Common::FS::CreateDirs(folders.backups));
    }
    return folders;
}

std::size_t SaveManager::VersionsToKeep() {
    return std::max(UISettings::values.save_backups_kept.GetValue(), 1U);
}

QString SaveManager::Explain(const Backups::Error& error) {
    using enum Backups::ErrorCode;
    switch (error.code) {
    case None:
        return {};
    case GameRunning:
        return tr(
            "The game is running, so its save can change at any moment. Stop the game first.");
    case Busy:
        return tr("Another Lichii window is working on this save. Try again when it is done.");
    case SaveFolderMissing:
        return tr("%1 can't be found. Is a drive unplugged?").arg(PathText(error.path));
    case BackupFolderMissing:
        return tr("The backup folder %1 can't be found. Is a drive unplugged?")
            .arg(PathText(error.path));
    case NoRoom:
        return tr("There is no room for a backup. It needs %1 and the drive has %2 left.")
            .arg(SizeText(error.first), SizeText(error.second));
    case ReadFailed:
        return tr("%1 can't be read.").arg(PathText(error.path));
    case WriteFailed:
        return tr("%1 can't be written.").arg(PathText(error.path));
    case SaveChanged:
        return tr("Another program changed the save meanwhile. Close it and try again.");
    case SaveInUse:
        return tr("Another program has the save open. Close it and try again.");
    case Unsupported:
        return tr("The save has a link or a file name that Lichii can't back up: %1")
            .arg(PathText(error.path));
    case Damaged:
        return error.second == 0 ? tr("The backup can't be read back.")
                                 : tr("%1 of %2 files in the backup changed since Lichii made it.")
                                       .arg(error.first)
                                       .arg(error.second);
    case NoSuchVersion:
        return tr("This backup is gone.");
    case LastCopy:
        return tr("This is the only copy of this save.");
    case TooLarge:
        return tr("%1 is larger than any save.").arg(PathText(error.path));
    case NotOneSave:
        return tr("%1 doesn't hold one save of a game.").arg(PathText(error.path));
    case Unfinished:
        return tr("An earlier restore stopped halfway, and Lichii can't put the save back yet: %1")
            .arg(PathText(error.path));
    case Cancelled:
        return tr("The backup took too long.");
    }
    return {};
}

void SaveManager::Start() {
    for (const u64 title_id : Files::Repair(Files::StateFolder())) {
        LOG_ERROR(Frontend, "The save of {:016X} is still not in its place", title_id);
    }
    Run([folders = Folders()] { Backups::CleanUp(folders); }, {});
}

QString SaveManager::BeginPlay(u64 title_id) {
    // The same game can start again while its last save is still copied. Other games don't wait.
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (const auto& ended : ended_sessions) {
        const auto last = ended.session.lock();
        if (last && last->Includes(title_id) &&
            ended.copied.wait_until(until) != std::future_status::ready) {
            last->Cancel();
        }
    }
    std::unique_ptr<Backups::PlaySession> next;
    const auto error = Backups::PlaySession::Begin(
        {
            .folders = Folders(),
            .save_root = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir),
            .title_id = title_id,
            .back_up = UISettings::values.save_backups.GetValue(),
            .keep = VersionsToKeep(),
            .before =
                [this](Backups::PlayReport report) {
                    QMetaObject::invokeMethod(
                        this,
                        [this, report = std::move(report)]() mutable {
                            Report(std::move(report), true);
                        },
                        Qt::QueuedConnection);
                },
        },
        std::chrono::seconds(10), next);
    if (error) {
        LOG_ERROR(Frontend, "The saves of {:016X} are not ready: {}", title_id,
                  static_cast<int>(error.code));
        return Explain(error);
    }
    session = std::move(next);
    emit Changed();
    return {};
}

void SaveManager::EndPlay() {
    if (!session) {
        return;
    }
    auto ended = std::exchange(session, nullptr);
    std::erase_if(ended_sessions, [](const auto& old) { return old.session.expired(); });
    const auto copied = std::make_shared<std::promise<void>>();
    ended_sessions.push_back({ended, copied->get_future().share()});
    const auto report = std::make_shared<Backups::PlayReport>();
    Run(
        [ended = std::move(ended), copied, report]() mutable {
            bool told = false;
            *report = ended->Finish([&] {
                copied->set_value();
                told = true;
            });
            if (!told) {
                copied->set_value();
            }
            ended.reset();
        },
        [this, report] {
            Report(std::move(*report), false);
            emit Changed();
        });
}

void SaveManager::AbortPlay() {
    session.reset();
}

void SaveManager::Cancel() {
    for (const auto& ended : ended_sessions) {
        if (const auto pending = ended.session.lock()) {
            pending->Cancel();
        }
    }
}

bool SaveManager::IsPlaying(std::optional<u64> title_id) const {
    return session && (!title_id || session->Includes(*title_id));
}

SaveManager::Game SaveManager::FindGame(u64 title_id) const {
    if (find_in_library) {
        if (auto game = find_in_library(title_id)) {
            return *std::move(game);
        }
    }
    const auto [entry, added] = others.try_emplace(title_id);
    auto& game = entry->second;
    if (added) {
        game.console = title_id >> 56 == 4 ? tr("Switch 2") : tr("Switch 1");
        const auto artwork = QtCommon::Game::ReadCustomArtwork(title_id);
        game.icon.loadFromData(artwork.data(), static_cast<uint>(artwork.size()));
        auto& name = game.name;
        name = QString::fromStdString(QtCommon::Game::ReadCustomTitle(title_id));
        if (name.isEmpty()) {
            const FileSys::PatchManager patch{title_id, QtCommon::system->GetFileSystemController(),
                                              QtCommon::system->GetContentProvider()};
            if (const auto control = patch.GetControlMetadata().first) {
                name = QString::fromStdString(control->GetApplicationName());
            }
        }
        if (name.isEmpty()) {
            name =
                tr("Unknown game %1").arg(QString::fromStdString(fmt::format("{:016X}", title_id)));
        }
    }
    return game;
}

Backups::Error SaveManager::SetBackupFolder(const fs::path& folder) {
    std::error_code ec;
    auto& setting = UISettings::values.save_backup_folder;
    const auto before = setting.GetValue();
    setting = fs::equivalent(folder, DefaultBackupFolder(), ec)
                  ? std::string{}
                  : Common::FS::PathToUTF8String(folder);
    if (!store_settings || store_settings()) {
        return {};
    }
    // The file still has the old folder. The next time that anything stores the settings must not
    // bring the new one back.
    setting = before;
    static_cast<void>(store_settings());
    return {Backups::ErrorCode::WriteFailed,
            Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "qt-config.ini"};
}

void SaveManager::Run(std::function<void()> work, std::function<void()> done) {
    ++tasks;
    pool.start([this, work = std::move(work), done = std::move(done)]() mutable {
        work();
        work = {};
        QMetaObject::invokeMethod(
            this,
            [this, done = std::move(done)] {
                --tasks;
                if (done) {
                    done();
                }
                if (tasks == 0) {
                    emit Idle();
                }
            },
            Qt::QueuedConnection);
    });
}

void SaveManager::Report(Backups::PlayReport report, bool before) {
    for (const auto& [save, error] : report.failed) {
        LOG_ERROR(Frontend, "Save backup of {:016X} {} the game failed: {} '{}'", save.key.title_id,
                  before ? "before" : "after", static_cast<int>(error.code),
                  Common::FS::PathToUTF8String(error.path));
    }
    emit PlayBackupFinished(report, before);
    if (before && !report.made.empty()) {
        emit Changed();
    }
}
