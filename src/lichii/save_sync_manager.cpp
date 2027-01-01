// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <mutex>

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QProgressDialog>
#include <QSaveFile>
#include <QSysInfo>
#include <QTimer>
#include <QVBoxLayout>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "lichii/save_manager.h"
#include "lichii/save_sync_manager.h"
#include "lichii/saves_page.h"
#include "lichii/saves_widgets.h"
#include "lichii/spotlight/big_picture.h"
#include "qt_common/util/save_rclone.h"
#include "qt_common/util/save_webdav.h"

namespace fs = std::filesystem;
namespace Backups = QtCommon::SaveBackups;
namespace Files = FrontendCommon::SaveFiles;
namespace PasswordStore = QtCommon::PasswordStore;
using namespace SaveWidgets;
using QtCommon::SaveSync::Direction;
using QtCommon::SaveSync::Problem;
using QtCommon::SaveSync::PlaceKind;
using QtCommon::SaveSync::State;

namespace {

/// How long a game waits for the look at the place.
constexpr int LookLimitMs = 8'000;
constexpr int ShowProgressAfterMs = 400;

void ShowSoon(QProgressDialog& dialog) {
    dialog.setMinimumDuration(ShowProgressAfterMs);
    // Without a value, Qt keeps to the 4 seconds that it starts with.
    dialog.setValue(0);
}

SaveSyncManager* instance = nullptr;

std::string MachineId() {
    auto id = QSysInfo::machineUniqueId();
    if (id.isEmpty()) {
        id = QSysInfo::machineHostName().toUtf8();
    }
    return QCryptographicHash::hash(id, QCryptographicHash::Sha256)
        .toHex()
        .left(16)
        .toStdString();
}

QString Text(const std::string& text) {
    return QString::fromStdString(text);
}

QString PcName(const QtCommon::SaveSync::Side& side) {
    return side.pc.empty() ? SaveSyncManager::tr("Another PC") : Text(side.pc);
}

/// A password is only ever used for the server and the name that it was typed for.
QString AccountOf(const QtCommon::SaveSync::Settings& place) {
    if (place.kind == PlaceKind::Rclone) {
        return QStringLiteral("rclone");
    }
    const QUrl url(Text(place.address));
    return QStringLiteral("%1 %2").arg(
        url.adjusted(QUrl::RemovePath | QUrl::StripTrailingSlash).toString(), Text(place.user));
}

/// Only for players who chose this over typing the password each time.
QString PasswordFile() {
    return QDir(QString::fromStdString(Common::FS::PathToUTF8String(Files::StateFolder())))
        .filePath(QStringLiteral("sync/password.json"));
}

bool WritePasswordFile(const QString& account, const QString& password) {
    QSaveFile file(PasswordFile());
    const auto text = QJsonDocument(QJsonObject{{QStringLiteral("account"), account},
                                                {QStringLiteral("password"), password}})
                          .toJson();
    return QDir().mkpath(QFileInfo(file.fileName()).path()) && file.open(QIODevice::WriteOnly) &&
           file.setPermissions(QFile::ReadOwner | QFile::WriteOwner) &&
           file.write(text) == text.size() && file.commit();
}

std::optional<QString> ReadPasswordFile(const QString& account) {
    QFile file(PasswordFile());
    if (!file.open(QIODevice::ReadOnly)) {
        return std::nullopt;
    }
    const auto json = QJsonDocument::fromJson(file.readAll()).object();
    return json[QStringLiteral("account")] == account
               ? std::optional{json[QStringLiteral("password")].toString()}
               : std::nullopt;
}

/// A card in a dialog with one of the versions.
PillButton* AddVersion(QHBoxLayout* row, const QString& icon, const QString& title,
                       const QtCommon::SaveSync::Side& side, const QString& button_text) {
    auto* const card = new Panel(Color::Fill(), Color::StrokeSubtle());
    card->setMinimumWidth(200);
    auto* const column = new QVBoxLayout(card);
    column->setContentsMargins(18, 16, 18, 18);
    column->setSpacing(8);
    auto* const top = new QHBoxLayout;
    top->setSpacing(10);
    top->addWidget(MakeIcon(icon, 20, Color::TextSoft()), 0, Qt::AlignTop);
    top->addWidget(MakeText(title, Spotlight::Font(16, 600), Color::Text(), true), 1);
    column->addLayout(top);
    column->addWidget(MakeText(SaveSyncManager::tr("Saved %1").arg(SaveText::Within(side.saved)),
                               Spotlight::Font(14, 400), Color::Text(), true));
    column->addWidget(MakeText(SaveDetails::tr("%1, %n file(s)", nullptr,
                                               static_cast<int>(side.files))
                                   .arg(SaveText::Size(side.size)),
                               Spotlight::Font(13, 400), Color::TextSoft(), true));
    column->addStretch(1);
    column->addSpacing(4);
    auto* const button = MakeButton(button_text, {}, PillButton::Kind::Control, 38, 1.0);
    column->addWidget(button);
    row->addWidget(card, 1);
    return button;
}

} // namespace

struct SaveSyncManager::Link {
    std::mutex mutex;
    SaveSyncManager* manager = nullptr;
};

struct SaveSyncManager::Secret {
    std::mutex mutex;
    QString account;
    std::optional<QString> password;
};

SaveSyncManager::SaveSyncManager(QObject* parent)
    : QObject(parent), link{std::make_shared<Link>()}, secret{std::make_shared<Secret>()} {
    instance = this;
    link->manager = this;
}

SaveSyncManager::~SaveSyncManager() {
    {
        std::scoped_lock lock{link->mutex};
        link->manager = nullptr;
    }
    for (auto& job : jobs) {
        job.stop.request_stop();
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for (auto& job : jobs) {
        while (!*job.finished && std::chrono::steady_clock::now() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        // A file on a network drive that is gone can block for minutes.
        *job.finished ? job.thread.join() : job.thread.detach();
    }
    instance = nullptr;
}

SaveSyncManager* SaveSyncManager::Instance() {
    return instance;
}

QString SaveSyncManager::PlaceName(const Settings& place) {
    switch (place.kind) {
    case PlaceKind::WebDav:
        return QUrl(Text(place.address)).host();
    case PlaceKind::Rclone:
        return Text(place.address.substr(0, place.address.find(':')));
    case PlaceKind::Folder:
        break;
    }
    return QDir(Text(place.folder)).dirName();
}

QString SaveSyncManager::Explain(const Error& error) {
    switch (error.problem) {
    case Problem::None:
        return {};
    case Problem::Unreachable:
        return tr("%1 can't be found. Is a drive unplugged, or is there no connection?")
            .arg(QDir::toNativeSeparators(Text(error.detail)));
    case Problem::NoServer:
        return tr("The server can't be reached: %1").arg(Text(error.detail));
    case Problem::Untrusted:
        return tr("The server's certificate isn't trusted, so Lichii didn't send your password: %1")
            .arg(Text(error.detail));
    case Problem::WrongAddress:
        return tr("There is no WebDAV folder at this address. Copy the address from the settings "
                  "of your server.");
    case Problem::SignIn:
        return error.detail == QtCommon::SaveSync::NoPassword
                   ? tr("Lichii needs your password for this place.")
               : error.detail == "rclone"
                   ? tr("This password doesn't open the configuration of rclone.")
                   : tr("The server doesn't accept the name or password.");
    case Problem::NoRclone:
        return tr("Lichii can't start rclone. Is it still installed?");
    case Problem::Rclone:
        return tr("rclone says: %1").arg(Text(error.detail));
    case Problem::NoFolder:
        return tr("There is no folder “%1”.").arg(Text(error.detail));
    case Problem::NoRoom:
        return tr("There is no room left for your saves there.");
    case Problem::NotAllowed:
        return tr("Lichii can't write there. Check whether you are allowed to.");
    case Problem::Missing:
    case Problem::NotThereYet:
        return tr("The save isn't there in full yet. Wait until the other PC or your sync app is "
                  "done, and try again.");
    case Problem::Cancelled:
        return tr("It was stopped. The rest goes on the next time.");
    case Problem::Failed:
        return tr("Something went wrong: %1").arg(Text(error.detail));
    case Problem::Emptied:
        return tr("The folder “%1” is gone or empty.")
            .arg(QString::fromLatin1(QtCommon::SaveSync::RemoteFolderName));
    case Problem::Outdated:
        return tr("One of the saves just changed. Look at them again.");
    case Problem::Busy:
        return tr("Another Lichii window is syncing. Try again when it is done.");
    case Problem::Local:
        return SaveManager::Explain(error.local);
    }
    return {};
}

std::function<std::optional<QString>()> SaveSyncManager::PasswordOf(const Settings& place) const {
    if (!QtCommon::SaveSync::HasPassword(place)) {
        return [] { return std::nullopt; };
    }
    return [known = secret, account = AccountOf(place),
            in_file = place.password_in_file]() -> std::optional<QString> {
        QString before;
        {
            std::scoped_lock lock{known->mutex};
            if (known->account == account && known->password) {
                return known->password;
            }
            before = known->account;
        }
        auto password = in_file ? ReadPasswordFile(account) : PasswordStore::Load(account);
        std::scoped_lock lock{known->mutex};
        if (known->account == account && known->password) {
            // The player typed it meanwhile.
            return known->password;
        }
        if (password && known->account == before) {
            known->account = account;
            known->password = password;
        }
        return password;
    };
}

QtCommon::SaveSync::Context SaveSyncManager::MakeContext(const Settings& place,
                                                         std::stop_token stop) const {
    const auto password = PasswordOf(place);
    std::shared_ptr<QtCommon::SaveSync::Remote> remote;
    switch (place.kind) {
    case PlaceKind::WebDav:
        remote = QtCommon::SaveSync::OpenWebDav(QUrl(Text(place.address)), Text(place.user),
                                                password);
        break;
    case PlaceKind::Rclone:
        remote = QtCommon::SaveSync::OpenRclone(Files::FromUtf8(place.program), place.address,
                                                password);
        break;
    case PlaceKind::Folder:
        remote = QtCommon::SaveSync::OpenFolder(Files::FromUtf8(place.folder));
        break;
    }
    return {
        .folders = SaveManager::Folders(),
        .save_root = Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir),
        .keep = SaveManager::VersionsToKeep(),
        .machine = MachineId(),
        .remote = std::move(remote),
        .stop = std::move(stop),
    };
}

void SaveSyncManager::Post(std::function<void()> call) {
    QMetaObject::invokeMethod(this, std::move(call), Qt::QueuedConnection);
}

std::stop_source SaveSyncManager::Do(std::function<void(std::stop_token)> work,
                                     std::function<void()> done) {
    std::erase_if(jobs, [](Job& job) {
        if (!*job.finished) {
            return false;
        }
        job.thread.join();
        return true;
    });
    auto& job = jobs.emplace_back();
    job.finished = std::make_shared<std::atomic_bool>(false);
    job.thread = std::thread([work = std::move(work), done = std::move(done),
                              stop = job.stop.get_token(), finished = job.finished,
                              link = link]() mutable {
        work(stop);
        work = {};
        {
            std::scoped_lock lock{link->mutex};
            if (link->manager) {
                link->manager->Post(std::move(done));
            }
        }
        *finished = true;
    });
    return job.stop;
}

void SaveSyncManager::Start() {
    settings = QtCommon::SaveSync::ReadSettings(Files::StateFolder());
    Sync(Direction::Up);
}

bool SaveSyncManager::ChangeSettings(const Settings& changed) {
    if (!QtCommon::SaveSync::WriteSettings(Files::StateFolder(), changed)) {
        return false;
    }
    for (auto& [item, stop] : choosing) {
        if (!changed.on || changed.off.contains(item)) {
            stop.request_stop();
        }
    }
    if (!changed.on) {
        Stop();
        connect_stop.request_stop();
        ForgetPassword(changed);
        items.clear();
        last_error = {};
        last_time = 0;
    } else if (syncing && changed.off != settings.off) {
        // A game that was just turned off must not go up or come down any more.
        next = next == Direction::Both ? Direction::Both : sync_direction;
        sync_stop.request_stop();
    }
    settings = changed;
    ++changes;
    emit Changed();
    return true;
}

void SaveSyncManager::Sync(Direction direction) {
    if (!settings.on) {
        return;
    }
    if (syncing) {
        next = next == Direction::Both ? Direction::Both : direction;
        return;
    }
    syncing = true;
    sync_direction = direction;
    progress.clear();
    struct Result {
        Error error;
        std::vector<Item> items;
    };
    const auto result = std::make_shared<Result>();
    sync_stop = Do(
        [result, direction, link = link, context = MakeContext(settings, {})](
            std::stop_token stop) mutable {
            context.stop = std::move(stop);
            result->error = QtCommon::SaveSync::Run(
                context, direction, result->items,
                [&link](const Item& item, std::size_t number, std::size_t count) {
                    std::scoped_lock lock{link->mutex};
                    if (!link->manager) {
                        return;
                    }
                    link->manager->Post([manager = link->manager, state = item.state,
                                         title_id = item.save.key.title_id, number, count] {
                        const auto name = SaveManager::Instance()->FindGame(title_id).name;
                        const auto text = state == State::GoesUp ? tr("Sending %1") : tr("Getting %1");
                        manager->progress =
                            count == 1 ? text.arg(name)
                                       : tr("%1 (%2 of %3)", "Sending Mario Kart World (2 of 5)")
                                             .arg(text.arg(name))
                                             .arg(number)
                                             .arg(count);
                        emit manager->Changed();
                    });
                });
        },
        [this, result] {
            syncing = false;
            progress.clear();
            auto failed = result->error;
            for (const auto& item : result->items) {
                failed = failed ? failed : item.error;
            }
            if (settings.on) {
                last_error = result->error;
                if (!result->items.empty() || !result->error) {
                    items = std::move(result->items);
                }
                if (!failed) {
                    last_time = QDateTime::currentMSecsSinceEpoch();
                }
                LOG_INFO(Frontend, "Save sync finished: problem={} detail='{}' saves={}",
                         static_cast<int>(last_error.problem), last_error.detail, items.size());
            }
            QStringList waiting;
            for (const auto& item : items) {
                if (item.state == State::TwoVersions) {
                    waiting << SaveManager::Instance()->FindGame(item.save.key.title_id).name;
                }
            }
            emit SaveManager::Instance() -> Changed();
            emit Changed();
            if (const auto again = std::exchange(next, std::nullopt); again && settings.on) {
                Sync(*again);
            } else {
                emit Finished(failed, waiting);
            }
            if (!syncing) {
                emit Idle();
            }
        });
    emit Changed();
}

void SaveSyncManager::Refresh() {
    if (!settings.on || syncing) {
        return;
    }
    const auto found = std::make_shared<std::pair<Error, std::vector<Item>>>();
    Do(
        [found, context = MakeContext(settings, {})](std::stop_token stop) mutable {
            context.stop = std::move(stop);
            found->first = QtCommon::SaveSync::Check(context, found->second);
        },
        [this, found, started = changes] {
            if (!settings.on || syncing) {
                return;
            }
            if (started != changes) {
                // It looked at the place from before.
                Refresh();
                return;
            }
            last_error = found->first;
            if (!last_error) {
                items = std::move(found->second);
            }
            emit Changed();
        });
}

void SaveSyncManager::Stop() {
    next.reset();
    if (syncing) {
        sync_stop.request_stop();
    }
}

void SaveSyncManager::UsePassword(const Settings& place, const QString& password) {
    std::scoped_lock lock{secret->mutex};
    secret->account = AccountOf(place);
    secret->password = password;
}

void SaveSyncManager::KeepPassword(const Settings& place,
                                   std::function<void(PasswordStore::Result)> done) {
    const auto result = std::make_shared<PasswordStore::Result>(PasswordStore::Result::Failed);
    Do(
        [result, known = secret, account = AccountOf(place),
         in_file = place.password_in_file](std::stop_token) {
            std::unique_lock lock{known->mutex};
            if (known->account != account || !known->password) {
                return;
            }
            const QString password = *known->password;
            if (in_file) {
                // Still locked, so that ForgetPassword removes the file after this or stops it.
                if (WritePasswordFile(account, password)) {
                    *result = PasswordStore::Result::Done;
                }
                return;
            }
            lock.unlock();
            *result = PasswordStore::Save(account, password);
        },
        [result, done = std::move(done)] { done(*result); });
}

void SaveSyncManager::ForgetPassword(const Settings& place) {
    if (!QtCommon::SaveSync::HasPassword(place)) {
        return;
    }
    {
        std::scoped_lock lock{secret->mutex};
        secret->password.reset();
    }
    QFile::remove(PasswordFile());
    Do([account = AccountOf(place)](std::stop_token) { PasswordStore::Remove(account); }, [] {});
}

void SaveSyncManager::ListRclonePlaces(
    const Settings& place, std::function<void(Error, std::vector<std::string>)> done) {
    const auto found = std::make_shared<std::pair<Error, std::vector<std::string>>>();
    Do(
        [found, program = Files::FromUtf8(place.program),
         password = PasswordOf(place)](std::stop_token stop) {
            auto error = QtCommon::SaveSync::ListRclonePlaces(program, password, found->second,
                                                              std::move(stop));
            found->first = {.problem = error.problem, .detail = std::move(error.detail)};
        },
        [found, done = std::move(done)] { done(found->first, std::move(found->second)); });
}

void SaveSyncManager::Look(const Settings& place,
                           std::function<void(Error, QtCommon::SaveSync::Preview)> done) {
    const auto found = std::make_shared<std::pair<Error, QtCommon::SaveSync::Preview>>();
    Do(
        [found, context = MakeContext(place, {})](std::stop_token stop) mutable {
            context.stop = std::move(stop);
            found->first = QtCommon::SaveSync::Look(context, found->second);
        },
        [found, done = std::move(done)] { done(found->first, std::move(found->second)); });
}

void SaveSyncManager::Connect(const Settings& place, std::function<void(Error)> done) {
    Stop();
    const auto error = std::make_shared<Error>();
    const auto stopped = std::make_shared<std::stop_token>();
    connect_stop = Do(
        [error, stopped, place, context = MakeContext(place, {})](std::stop_token stop) mutable {
            *stopped = stop;
            context.stop = std::move(stop);
            *error = QtCommon::SaveSync::Connect(context, place);
        },
        [this, error, stopped, place, done = std::move(done)] {
            if (!*error && stopped->stop_requested()) {
                // The player turned syncing off meanwhile, and this wrote that it is on.
                QtCommon::SaveSync::WriteSettings(Files::StateFolder(), settings);
                *error = {Problem::Cancelled};
            }
            if (!*error) {
                const auto off = std::exchange(settings, place).off;
                if (off != place.off) {
                    // The player turned a game off or on meanwhile.
                    settings.off = off;
                    QtCommon::SaveSync::WriteSettings(Files::StateFolder(), settings);
                }
                items.clear();
                last_error = {};
                Sync(Direction::Both);
            }
            done(*error);
        });
}

void SaveSyncManager::StartAgain(std::function<void(Error)> done) {
    Connect(settings, std::move(done));
}

std::stop_source SaveSyncManager::Choose(const Item& item, const std::string& contents,
                                         std::function<void(Error)> done) {
    Stop();
    const auto chosen = choosing.emplace(item.id, std::stop_source{std::nostopstate});
    const auto error = std::make_shared<Error>();
    chosen->second = Do(
        [error, item, contents, context = MakeContext(settings, {})](std::stop_token stop) mutable {
            context.stop = std::move(stop);
            *error = QtCommon::SaveSync::Choose(context, item, contents);
        },
        [this, error, chosen, done = std::move(done)] {
            choosing.erase(chosen);
            emit SaveManager::Instance() -> Changed();
            done(*error);
            if (!IsBusy()) {
                emit Idle();
            }
        });
    return chosen->second;
}

bool SaveSyncManager::AskPassword(QWidget* parent, const Error& error) {
    auto* const field = new QLineEdit;
    field->setEchoMode(QLineEdit::Password);
    field->setMinimumHeight(42);
    field->setAccessibleName(tr("Password"));
    QTimer::singleShot(0, field, [field] { field->setFocus(Qt::OtherFocusReason); });
    QString password;
    connect(field, &QLineEdit::textChanged, field,
            [&password](const QString& text) { password = text; });
    const int picked =
        Ask(parent, {.icon = QStringLiteral("key"),
                     .tint = Color::Accent(),
                     .title = settings.kind == PlaceKind::Rclone
                                  ? tr("Password of your rclone configuration")
                                  : tr("Password of %1 on %2").arg(Text(settings.user),
                                                                   PlaceName(settings)),
                     .text = error.detail == QtCommon::SaveSync::NoPassword
                                 ? tr("Lichii needs it to look for a newer save.")
                                 : Explain(error),
                     .choices = {tr("Continue"), tr("Play without syncing")},
                     .content = field,
                     .note = tr("Lichii forgets it when it closes."),
                     .width = 480});
    if (picked != 0) {
        return false;
    }
    if (settings.kind == PlaceKind::Rclone && !settings.rclone_locked) {
        // The configuration got its password after the player chose the place.
        auto locked = settings;
        locked.rclone_locked = true;
        ChangeSettings(locked);
    }
    UsePassword(settings, password);
    return true;
}

bool SaveSyncManager::BeforePlay(QWidget* parent, u64 title_id) {
    if (!settings.on || !Files::IsGame(title_id)) {
        return true;
    }
    Stop();
    QElapsedTimer waited;
    waited.start();
    if (const auto error = QtCommon::SaveSync::NoteDeleted(MakeContext(settings, {}))) {
        LOG_WARNING(Frontend, "Save sync could not look for deleted saves: problem={}",
                    static_cast<int>(error.problem));
    }
    struct Found {
        Error error{Problem::Cancelled};
        std::vector<Item> items;
    };
    const auto found = std::make_shared<Found>();
    bool typed = false;
    // Set once a save that the player picked didn't come.
    bool missed = false;
    bool none_here = false;
    /// Whether to play, or nothing to look again.
    const auto ask_again = [&](const Error& error, const QString& title,
                               const QString& safe) -> std::optional<bool> {
        missed = true;
        const int next_step =
            Ask(parent, {.icon = QStringLiteral("warning-circle"),
                         .tint = Color::Warning(),
                         .title = title,
                         .text = Explain(error),
                         .safe = safe,
                         .choices = {tr("Try again"),
                                     none_here ? tr("Play without a save")
                                               : tr("Play with this PC's save")},
                         .width = 480});
        if (next_step == 0) {
            return std::nullopt;
        }
        if (next_step < 0) {
            Sync(Direction::Up);
        }
        return next_step == 1;
    };
    const auto no_save_lost = tr("No save is lost. Lichii looks at them again the next time.");
    int limit = std::max(LookLimitMs - static_cast<int>(waited.elapsed()), 0);
    for (;; limit = LookLimitMs) {
        *found = {};
        QEventLoop loop;
        QProgressDialog dialog(tr("Looking for a newer save…"), tr("Start without it"), 0, 0,
                               parent);
        dialog.setWindowModality(Qt::ApplicationModal);
        ShowSoon(dialog);
        QTimer::singleShot(limit, &loop, &QEventLoop::quit);
        connect(&dialog, &QProgressDialog::canceled, &loop, &QEventLoop::quit);
        const auto result = std::make_shared<Found>();
        auto stop = Do(
            [result, title_id, context = MakeContext(settings, {})](std::stop_token token) mutable {
                context.stop = std::move(token);
                result->error = QtCommon::SaveSync::Check(context, result->items, title_id);
            },
            [result, found, waiting = QPointer<QEventLoop>{&loop}] {
                if (waiting) {
                    *found = std::move(*result);
                    waiting->quit();
                }
            });
        loop.exec();
        const bool skipped = dialog.wasCanceled();
        dialog.reset();
        stop.request_stop();
        if (found->error.problem == Problem::SignIn && !playing_signed_out &&
            (typed || found->error.detail == QtCommon::SaveSync::NoPassword)) {
            if (AskPassword(parent, found->error)) {
                typed = true;
                continue;
            }
            playing_signed_out = true;
        }
        if (found->error) {
            LOG_WARNING(Frontend, "Save sync could not look for a newer save: problem={} '{}'",
                        static_cast<int>(found->error.problem), found->error.detail);
            if (!missed || skipped) {
                return true;
            }
            if (const auto play =
                    ask_again(found->error, tr("That didn't work yet"), no_save_lost)) {
                return *play;
            }
            continue;
        }
        missed = false;
        const auto owner = CurrentSaveOwner();
        const auto item = std::ranges::find_if(found->items, [&](const Item& each) {
            return !each.error && (each.state == State::Newer || each.state == State::TwoVersions) &&
                   (each.save.key.owner == owner || each.save.key.IsShared());
        });
        if (item == found->items.end()) {
            return true;
        }
        none_here = item->here.contents.empty();
        const auto game = SaveManager::Instance()->FindGame(title_id);
        const auto play_on = [&] {
            // Another save of this game can have a question of its own.
            found->items.erase(item);
            return std::ranges::none_of(found->items, [&](const Item& each) {
                return each.state == State::Newer || each.state == State::TwoVersions;
            });
        };
        if (item->state == State::TwoVersions) {
            bool answered = false;
            std::optional<Error> outcome;
            QEventLoop asking;
            AskWhichSave(parent, *item, true, [&](std::optional<Error> error) {
                answered = true;
                outcome = std::move(error);
                asking.quit();
            });
            if (!answered) {
                asking.exec();
            }
            if (!outcome) {
                return true;
            }
            if (*outcome) {
                if (const auto play =
                        ask_again(*outcome, tr("That didn't work yet"), no_save_lost)) {
                    return *play;
                }
            } else if (play_on()) {
                return true;
            }
            continue;
        }

        const auto& there = item->there.front();
        const int picked = Ask(
            parent,
            {.picture = game.icon,
             .title = tr("%1 has a newer save", "the name of a PC").arg(PcName(there)),
             .text = item->deleted_here
                         ? tr("%1, saved there %2. You deleted the save on this PC.")
                               .arg(game.name, SaveText::Within(there.saved))
                     : none_here ? tr("%1, saved there %2. This PC has no save of it yet.")
                                       .arg(game.name, SaveText::Within(there.saved))
                                 : tr("%1, saved there %2. This PC's save didn't change since they "
                                      "were last the same.")
                                       .arg(game.name, SaveText::Within(there.saved)),
             .safe = none_here ? QString{} : tr("This PC's save is backed up first."),
             .choices = {tr("Use it and play"),
                         none_here ? tr("Play without a save") : tr("Play with this PC's save")},
             .note = tr("If you play without it, Lichii asks later which save to go on with."),
             .width = 500});
        if (picked < 0) {
            Sync(Direction::Up);
            return false;
        }
        if (picked == 1) {
            return true;
        }
        Error error{Problem::Cancelled};
        {
            QEventLoop getting;
            QProgressDialog wait(tr("Getting the save from %1…").arg(PcName(there)), tr("Stop"), 0,
                                 0, parent);
            wait.setWindowModality(Qt::ApplicationModal);
            ShowSoon(wait);
            auto getting_it = Choose(*item, there.contents, [&](const Error& result_error) {
                error = result_error;
                getting.quit();
            });
            connect(&wait, &QProgressDialog::canceled, this,
                    [&getting_it] { getting_it.request_stop(); });
            getting.exec();
            wait.reset();
        }
        if (!error) {
            if (play_on()) {
                return true;
            }
            continue;
        }
        if (const auto play =
                ask_again(error, tr("The newer save isn't here"),
                          none_here ? QString{} : tr("This PC's save wasn't touched."))) {
            return *play;
        }
    }
}

void SaveSyncManager::AskWhichSave(QWidget* parent, const Item& item, bool before_play,
                                   std::function<void(std::optional<Error>)> done) {
    const auto game = SaveManager::Instance()->FindGame(item.save.key.title_id);
    const bool has_here = !item.here.contents.empty();
    auto* const content = Plain(new QWidget);
    auto* const row = new QHBoxLayout(content);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(14);
    if (Spotlight::IsBigPictureActive() &&
        Spotlight::FormFactorForSize(parent->window()->size()) ==
            Spotlight::BigPictureFormFactor::Phone) {
        row->setDirection(QBoxLayout::TopToBottom);
    }
    std::string picked;
    PillButton* first = nullptr;
    const auto add = [&](const QString& icon, const QString& title,
                         const QtCommon::SaveSync::Side& side, const QString& button_text) {
        auto* const button = AddVersion(row, icon, title, side, button_text);
        first = first ? first : button;
        connect(button, &QAbstractButton::clicked, content, [&picked, &side, content] {
            picked = side.contents;
            qobject_cast<QDialog*>(content->window())->accept();
        });
    };
    if (has_here) {
        add(QStringLiteral("monitor"), tr("This PC"), item.here, tr("Use this PC's save"));
    }
    for (const auto& side : item.there) {
        add(QStringLiteral("desktop"), PcName(side), side,
            tr("Use the save from %1").arg(PcName(side)));
    }
    const auto later = has_here && before_play
                           ? tr("If you decide later, you play with this PC's save. Nothing goes up "
                                "or down for this game until you choose.")
                           : tr("Nothing goes up or down for this game until you choose.");
    Ask(parent,
        {.picture = game.icon,
         .title = tr("Which save do you want to go on with?"),
         .text = tr("%1 was played on two PCs, and one didn't have the other's save yet. Lichii "
                    "can't see how far each one is.")
                     .arg(game.name),
         .safe = tr("The save you don't pick is kept as a pinned backup on this PC. You can go "
                    "back to it at any time."),
         .choices = {tr("Decide later")},
         .content = content,
         .start = first,
         .note = later,
         .width = item.there.size() + has_here > 2 ? 820 : 620});
    if (picked.empty()) {
        done(std::nullopt);
        return;
    }
    // Goes away with the settings if the player closes them meanwhile.
    const QPointer wait{new QProgressDialog(tr("Keeping a backup and changing the save…"),
                                            tr("Stop"), 0, 0, parent)};
    wait->setWindowModality(Qt::ApplicationModal);
    ShowSoon(*wait);
    auto stop = Choose(
        item, picked,
        [this, wait, before_play, parent = QPointer<QWidget>{parent}, done = std::move(done)](
            const Error& error) {
            if (wait) {
                wait->reset();
                wait->deleteLater();
            }
            // The choice holds even if it can only go up later.
            if (error && parent && !before_play) {
                Ask(parent, {.icon = QStringLiteral("warning-circle"),
                             .tint = Color::Warning(),
                             .title = tr("That didn't work yet"),
                             .text = Explain(error),
                             .safe = tr("No save is lost. Lichii looks at them again the next "
                                        "time."),
                             .choices = {tr("OK")}});
            }
            Refresh();
            done(error);
        });
    connect(wait, &QProgressDialog::canceled, this,
            [stop = std::move(stop)]() mutable { stop.request_stop(); });
}
