// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QApplication>
#include <QDesktopServices>
#include <QDir>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPointer>
#include <QSysInfo>
#include <QTimer>
#include <QUrl>
#include <QUuid>
#include <QVBoxLayout>

#include "common/fs/path_util.h"
#include "common/string_util.h"
#include "core/core.h"
#include "core/hle/service/acc/profile_manager.h"
#include "lichii/save_manager.h"
#include "lichii/save_sync_manager.h"
#include "lichii/save_sync_page.h"
#include "lichii/saves_page.h"
#include "lichii/saves_widgets.h"
#include "lichii/spotlight/settings_page.h"
#include "qt_common/abstract/file_picker.h"
#include "qt_common/qt_common.h"
#include "qt_common/util/save_rclone.h"
#include "qt_common/util/save_webdav.h"

namespace Sync = QtCommon::SaveSync;
namespace Files = FrontendCommon::SaveFiles;
using namespace SaveWidgets;
namespace PasswordStore = QtCommon::PasswordStore;
using Sync::Problem;
using Sync::PlaceKind;
using Sync::State;

namespace {

QString ProfileName(const std::string& owner) {
    auto& manager = QtCommon::system->GetProfileManager();
    for (const auto uuid : manager.FindExistingProfileUUIDs()) {
        Service::Account::ProfileBase profile{};
        if (Files::OwnerOf(uuid.AsU128()) == owner && manager.GetProfileBase(uuid, profile)) {
            return QString::fromStdString(Common::StringFromFixedZeroTerminatedBuffer(
                reinterpret_cast<const char*>(profile.username.data()), profile.username.size()));
        }
    }
    return {};
}

QString ThisPcName() {
    return QSysInfo::machineHostName().section(QLatin1Char('.'), 0, 0);
}

QWidget* MakePoints(const QString& title, const QString& icon, const QColor& tint,
                    const QStringList& points, qreal scale) {
    const auto px = [scale](int size) { return qRound(size * scale); };
    auto* const box = Plain(new QWidget);
    auto* const column = new QVBoxLayout(box);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(px(10));
    column->addWidget(MakeText(title, Spotlight::Font(px(15), 600), Color::Text()));
    for (const auto& point : points) {
        auto* const line = new QHBoxLayout;
        line->setSpacing(px(10));
        line->addWidget(MakeIcon(icon, px(16), tint), 0, Qt::AlignTop);
        line->addWidget(MakeText(point, Spotlight::Font(px(13), 400), Color::TextSoft(), true), 1);
        column->addLayout(line);
    }
    column->addStretch(1);
    return box;
}

/// A line of text with its name above it. `text` always has what is in it.
QLineEdit* AddField(QVBoxLayout* rows, const QString& name, QString* text) {
    rows->addWidget(MakeText(name, Spotlight::Font(13, 600), Color::TextSoft()));
    auto* const field = new QLineEdit(*text);
    field->setFont(Spotlight::Font(14, 500));
    field->setMinimumHeight(42);
    field->setAccessibleName(name);
    QObject::connect(field, &QLineEdit::textChanged, field,
                     [text](const QString& now) { *text = now; });
    rows->addWidget(field);
    return field;
}

/// Where the files go.
QString PathOf(const Sync::Settings& place) {
    const auto folder = QString::fromLatin1(Sync::RemoteFolderName);
    return place.kind == PlaceKind::Folder
               ? QDir::toNativeSeparators(
                     QDir(QString::fromStdString(place.folder)).filePath(folder))
               : SaveSyncPage::tr("“%1” on %2").arg(folder, SaveSyncManager::PlaceName(place));
}

QString IconOf(const Sync::Settings& place) {
    return place.kind == PlaceKind::WebDav   ? QStringLiteral("hard-drives")
           : place.kind == PlaceKind::Rclone ? QStringLiteral("link")
                                             : QStringLiteral("folder-open");
}

struct Look {
    QString icon;
    QColor tint;
    QString title;
    QString detail;
};

/// An earlier look may have been before the player turned the game off or on.
bool IsOff(const Sync::Item& item) {
    return SaveSyncManager::Instance()->Current().off.contains(item.id);
}

Look LookOf(const Sync::Item& item) {
    using Page = SaveSyncPage;
    const auto pc = item.there.empty() || item.there.front().pc.empty()
                        ? Page::tr("Another PC")
                        : QString::fromStdString(item.there.front().pc);
    if (IsOff(item)) {
        return {QStringLiteral("prohibit"), Color::TextSecondary(), Page::tr("Off"),
                Page::tr("Stays on this PC")};
    }
    if (item.error) {
        return {QStringLiteral("warning-circle"), Color::Warning(), Page::tr("Not synced"),
                SaveSyncManager::Explain(item.error)};
    }
    switch (item.state) {
    case State::UpToDate:
        return {QStringLiteral("check-circle"), Color::Success(), Page::tr("Up to date"), {}};
    case State::GoesUp:
        return {QStringLiteral("arrow-circle-up"), Color::Accent(), Page::tr("Changed here"),
                SaveManager::Instance()->IsPlaying(item.save.key.title_id)
                    ? Page::tr("Goes up after you stop the game")
                    : Page::tr("Goes up with the next sync")};
    case State::Newer:
        return {QStringLiteral("cloud-arrow-down"), Color::Info(),
                item.here.contents.empty() ? Page::tr("Not on this PC")
                                           : Page::tr("%1 has a newer save").arg(pc),
                Page::tr("Saved there %1").arg(SaveText::Within(item.there.front().saved))};
    case State::TwoVersions:
        return {QStringLiteral("warning-circle"), Color::Warning(), Page::tr("Two versions"),
                Page::tr("Nothing goes up or down until you choose")};
    case State::Off:
        // Turned on since then.
        return {QStringLiteral("arrow-circle-up"), Color::Accent(), Page::tr("On again"),
                Page::tr("Lichii looks at it with the next sync")};
    }
    return {};
}

} // namespace

SaveSyncPage::SaveSyncPage(QWidget* parent) : QWidget(parent) {
    Plain(this);
    scale = PictureScale(QApplication::activeWindow() ? QApplication::activeWindow() : this);
    column = new QVBoxLayout(this);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(16);
    connect(SaveSyncManager::Instance(), &SaveSyncManager::Changed, this,
            &SaveSyncPage::ShowProfile);
}

QString SaveSyncPage::SearchText() {
    return QStringList{tr("Sync saves"), tr("Cloud saves"), tr("Save sync folder"),
                       QStringLiteral("OneDrive Dropbox iCloud Syncthing WebDAV Nextcloud NAS "
                                      "rclone Google Drive")}
        .join(QLatin1Char('\n'));
}

void SaveSyncPage::ShowProfile() {
    if (isVisible()) {
        Rebuild();
    }
}

void SaveSyncPage::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    Rebuild();
    SaveSyncManager::Instance()->Refresh();
}

void SaveSyncPage::Rebuild() {
    const auto focus = FocusKeyIn(this);
    Clear(column);
    if (SaveSyncManager::Instance()->Current().on) {
        BuildOn();
    } else {
        BuildOff();
    }
    RestoreFocus(this, focus);
}

void SaveSyncPage::BuildOff() {
    const auto px = [this](int size) { return qRound(size * scale); };
    auto* const title = MakeText(tr("Keep your saves on more than one PC"),
                                 Spotlight::DisplayFont(px(23)), Color::Text(), true);
    column->addWidget(title);
    column->addWidget(MakeText(tr("Lichii copies them to a place that you choose. You need no "
                                  "account, and we never see your saves."),
                               Spotlight::Font(px(15), 400), Color::TextSoft(), true));

    const auto text = [this](PlaceKind kind, const QString& usual) {
        return busy.isEmpty() || busy_with != kind ? usual : busy;
    };
    auto* const choose = MakeButton(text(PlaceKind::Folder, tr("Choose a folder")),
                                    QStringLiteral("folder-open"), PillButton::Kind::Accent, 36,
                                    scale);
    choose->setProperty("focusKey", QStringLiteral("folder"));
    choose->setEnabled(busy.isEmpty());
    connect(choose, &QAbstractButton::clicked, this, &SaveSyncPage::ChooseFolder);
    column->addWidget(MakeAction(QStringLiteral("folder-open"), Color::Accent(),
                                 tr("A folder that you already sync"),
                                 tr("OneDrive, Dropbox, iCloud Drive, Syncthing or a network drive. "
                                    "Your own app does the uploading. Lichii can't see when it is "
                                    "done, so wait for it before you go on with another PC."),
                                 choose, scale));
    auto* const server = MakeButton(text(PlaceKind::WebDav, tr("Enter the address")), {},
                                    PillButton::Kind::Control, 36, scale);
    server->setProperty("focusKey", QStringLiteral("webdav"));
    server->setEnabled(busy.isEmpty());
    connect(server, &QAbstractButton::clicked, this,
            [this] { EnterServer(SaveSyncManager::Instance()->Current()); });
    column->addWidget(MakeAction(QStringLiteral("hard-drives"), Color::Accent(),
                                 tr("Your own server"),
                                 tr("Nextcloud, a NAS or another server with WebDAV. Lichii talks "
                                    "to it directly and sees when a save has arrived."),
                                 server, scale));
    auto* const rclone = MakeButton(text(PlaceKind::Rclone, tr("Use rclone")), {},
                                    PillButton::Kind::Control, 36, scale);
    rclone->setProperty("focusKey", QStringLiteral("rclone"));
    rclone->setEnabled(busy.isEmpty());
    connect(rclone, &QAbstractButton::clicked, this, &SaveSyncPage::ChooseRclone);
    column->addWidget(MakeAction(QStringLiteral("link"), Color::Accent(),
                                 tr("Google Drive, OneDrive, Dropbox and others, with rclone"),
                                 tr("rclone is a free program that you set up yourself. Lichii "
                                    "uses a place that you already added to it."),
                                 rclone, scale));

    auto* const facts = Plain(new QWidget);
    auto* const row = new QHBoxLayout(facts);
    row->setContentsMargins(0, px(8), 0, 0);
    row->setSpacing(px(28));
    const auto add = [&](QWidget* points) { row->addWidget(points, 1); };
    add(MakePoints(tr("What goes up"), QStringLiteral("check"), Color::Success(),
                   {tr("The saves of your profile, and the ones that all profiles share"),
                    tr("The last %1 versions of each").arg(Sync::VersionsThere),
                    tr("The name of this PC and of your profile, and when you saved")},
                   scale));
    add(MakePoints(tr("What never goes up"), QStringLiteral("x"), Color::TextSecondary(),
                   {tr("Games, updates and DLC"), tr("Keys and firmware"),
                    tr("Mods, settings and logs")},
                   scale));
    add(MakePoints(tr("When"), QStringLiteral("clock"), Color::Info(),
                   {tr("Before a game starts, Lichii looks for a newer save"),
                    tr("After you stop, the new one goes up"),
                    tr("Without a connection you just play, and it goes up later")},
                   scale));
    column->addWidget(facts);
}

QWidget* SaveSyncPage::MakePlace() {
    const auto px = [this](int size) { return qRound(size * scale); };
    auto* const manager = SaveSyncManager::Instance();
    const auto& settings = manager->Current();
    const auto address = QString::fromStdString(settings.address);
    const auto inside = address.section(QLatin1Char(':'), 1);
    const auto path = settings.kind == PlaceKind::Folder
                          ? QDir::toNativeSeparators(QString::fromStdString(settings.folder))
                      : settings.kind == PlaceKind::Rclone
                          ? (inside.isEmpty() ? tr("Through rclone")
                                              : tr("%1, through rclone").arg(inside))
                      : settings.user.empty()
                          ? address
                          : tr("User %1").arg(QString::fromStdString(settings.user));
    auto* const group = MakeGroup();
    auto* const rows = RowsOf(group);
    auto* const top = Plain(new QWidget);
    auto* const line = new QHBoxLayout(top);
    line->setContentsMargins(px(18), px(14), px(14), px(14));
    line->setSpacing(px(10));
    line->addWidget(MakeIcon(IconOf(settings), px(22), Color::Accent()));
    line->addSpacing(px(4));
    auto* const words = new QVBoxLayout;
    words->setSpacing(px(2));
    words->addWidget(MakeText(SaveSyncManager::PlaceName(settings),
                              Spotlight::Font(px(16), 600), Color::Text(), true));
    words->addWidget(MakeText(tr("%1 · This PC is called %2")
                                  .arg(path, QString::fromStdString(settings.pc_name)),
                              Spotlight::Font(px(13), 400), Color::TextSoft(), true));
    line->addLayout(words, 1);
    if (settings.kind == PlaceKind::Folder) {
        auto* const open = MakeButton(tr("Open"), {}, PillButton::Kind::Control, 34, scale);
        open->setProperty("focusKey", QStringLiteral("open"));
        open->setAccessibleName(tr("Open the folder"));
        connect(open, &QAbstractButton::clicked, this, [folder = settings.folder] {
            QDesktopServices::openUrl(QUrl::fromLocalFile(QString::fromStdString(folder)));
        });
        line->addWidget(open);
    }
    auto* const off = MakeButton(tr("Turn off"), {}, PillButton::Kind::Control, 34, scale);
    off->setProperty("focusKey", QStringLiteral("off"));
    connect(off, &QAbstractButton::clicked, this, &SaveSyncPage::TurnOff);
    line->addWidget(off);
    rows->addWidget(top);

    auto* const bottom = new DividedRow(true);
    auto* const state = new QHBoxLayout(bottom);
    state->setContentsMargins(px(18), px(12), px(14), px(12));
    state->setSpacing(px(14));
    const auto& error = manager->LastError();
    const bool waiting = std::ranges::any_of(
        manager->Items(), [](const auto& item) { return item.state == State::GoesUp; });
    const bool stopped = error && error.problem != Problem::Cancelled;
    state->addWidget(MakeIcon(manager->IsSyncing() ? u"arrow-clockwise"
                              : stopped            ? u"warning-circle"
                                                   : u"check-circle",
                              px(17),
                              manager->IsSyncing() ? Color::Accent()
                              : stopped            ? Color::Warning()
                                                   : Color::Success()));
    auto text = manager->IsSyncing()
                    ? (manager->Progress().isEmpty() ? tr("Syncing…") : manager->Progress())
                : stopped ? SaveSyncManager::Explain(error)
                : waiting ? tr("Some saves still have to go up")
                : manager->LastTime() == 0
                    ? tr("Ready")
                    : tr("Last synced %1").arg(SaveText::Within(manager->LastTime()));
    state->addWidget(MakeText(text, Spotlight::Font(px(14), 500), Color::Text(), true), 1);
    auto* const sync = MakeButton(
        manager->IsSyncing() ? tr("Stop") : tr("Sync now"),
        manager->IsSyncing() ? QString{} : QStringLiteral("arrow-clockwise"),
        manager->IsSyncing() ? PillButton::Kind::Control : PillButton::Kind::Accent, 34, scale);
    sync->setProperty("focusKey", QStringLiteral("sync"));
    connect(sync, &QAbstractButton::clicked, this, [manager] {
        if (manager->IsSyncing()) {
            manager->Stop();
        } else {
            manager->Sync(Sync::Direction::Both);
        }
    });
    if (error.problem == Problem::SignIn && !manager->IsSyncing()) {
        auto* const sign_in =
            MakeButton(busy.isEmpty() ? tr("Sign in") : busy, {}, PillButton::Kind::Accent, 34, scale);
        sign_in->setProperty("focusKey", QStringLiteral("sync"));
        sign_in->setEnabled(busy.isEmpty());
        connect(sign_in, &QAbstractButton::clicked, this,
                [this, settings] {
                    if (settings.kind == PlaceKind::WebDav) {
                        EnterServer(settings);
                    } else if (AskRclonePassword(settings, {})) {
                        auto next = settings;
                        next.rclone_locked = true;
                        SignIn(next);
                    }
                });
        state->addWidget(sign_in);
    }
    if (error.problem != Problem::Emptied &&
        (error.problem != Problem::SignIn || manager->IsSyncing())) {
        state->addWidget(sync);
    } else {
        sync->deleteLater();
    }
    rows->addWidget(bottom);
    return group;
}

void SaveSyncPage::BuildOn() {
    auto* const manager = SaveSyncManager::Instance();
    const auto& settings = manager->Current();
    column->addWidget(MakePlace());

    if (manager->LastError().problem == Problem::Emptied) {
        auto* const again =
            MakeButton(tr("Send them again"), {}, PillButton::Kind::Control, 34, scale);
        again->setProperty("focusKey", QStringLiteral("again"));
        connect(again, &QAbstractButton::clicked, this, &SaveSyncPage::StartAgain);
        column->addWidget(MakeMessage(
            QStringLiteral("shield-check"), Color::Warning(),
            tr("Your saves on this PC are all still here"),
            settings.kind != PlaceKind::Folder
                ? tr("Lichii stopped syncing, because the folder %1 is gone or empty. If you "
                     "deleted it, send your saves again.")
                      .arg(PathOf(settings))
                : tr("Lichii stopped syncing, because the folder “%1” is gone or empty. If a drive "
                     "isn't connected, connect it. If you deleted the folder, send your saves "
                     "again.")
                      .arg(QString::fromLatin1(Sync::RemoteFolderName)),
            scale, again));
        // What the last look found says nothing about a new folder.
        return;
    }
    const auto owner = CurrentSaveOwner();
    if (!owner.empty() && !settings.players.contains(owner)) {
        auto* const add = MakeButton(busy.isEmpty() ? tr("Sync them too") : busy, {},
                                     PillButton::Kind::Control, 34, scale);
        add->setProperty("focusKey", QStringLiteral("profile"));
        add->setEnabled(busy.isEmpty());
        connect(add, &QAbstractButton::clicked, this,
                [this] { Prepare(SaveSyncManager::Instance()->Current()); });
        column->addWidget(MakeMessage(QStringLiteral("user-circle"), Color::Info(),
                                      tr("The saves of %1 aren't synced").arg(ProfileName(owner)),
                                      {}, scale, add));
    }

    std::vector<const Sync::Item*> shown;
    std::size_t on = 0;
    for (const auto& item : manager->Items()) {
        if (item.save.key.owner == owner || item.save.key.IsShared()) {
            shown.push_back(&item);
            on += !IsOff(item);
        }
    }
    if (shown.empty()) {
        if (!manager->IsSyncing() && !manager->LastError()) {
            column->addWidget(MakeText(tr("No saves yet. They go up after you play."),
                                       Spotlight::Font(qRound(14 * scale), 400), Color::TextSoft(),
                                       true));
        }
        return;
    }
    const auto name = [manager = SaveManager::Instance()](const Sync::Item* item) {
        return manager->FindGame(item->save.key.title_id).name;
    };
    // What needs the player comes first.
    std::ranges::stable_sort(shown, [&](const Sync::Item* a, const Sync::Item* b) {
        const auto rank = [](const Sync::Item* item) {
            return item->error                         ? 1
                   : item->state == State::TwoVersions ? 0
                   : item->state == State::Newer       ? 2
                   : item->state == State::GoesUp      ? 3
                   : item->state == State::UpToDate    ? 4
                                                       : 5;
        };
        return rank(a) != rank(b) ? rank(a) < rank(b)
                                  : name(a).compare(name(b), Qt::CaseInsensitive) < 0;
    });
    column->addWidget(MakeHeading(tr("Games"),
                                  tr("%1 of %2 are synced", "numbers of saves")
                                      .arg(on)
                                      .arg(shown.size()),
                                  nullptr, scale));
    auto* const group = MakeGroup();
    auto* const rows = RowsOf(group);
    for (const auto* const item : shown) {
        rows->addWidget(MakeRow(*item, item == shown.front()));
    }
    column->addWidget(group);
}

QWidget* SaveSyncPage::MakeRow(const Sync::Item& item, bool first) {
    const auto px = [this](int size) { return qRound(size * scale); };
    const auto game = SaveManager::Instance()->FindGame(item.save.key.title_id);
    const auto look = LookOf(item);
    const auto id = QString::fromStdString(item.id);
    auto* const row = new DividedRow(!first);
    row->setMinimumHeight(px(62));
    row->setProperty("searchText", game.name);
    auto* const line = new QHBoxLayout(row);
    line->setContentsMargins(px(18), px(9), px(14), px(9));
    line->setSpacing(px(14));
    if (game.icon.isNull()) {
        auto* const icon = MakeIcon(u"floppy-disk", px(20), Color::TextSecondary());
        icon->setFixedSize(px(40), px(40));
        icon->setAlignment(Qt::AlignCenter);
        line->addWidget(icon);
    } else {
        auto* const picture = new QLabel;
        picture->setFixedSize(px(40), px(40));
        picture->setPixmap(
            Spotlight::SettingsPage::WholeIcon(game.icon, px(40), devicePixelRatioF()));
        line->addWidget(picture);
    }
    const auto words = [&](const QString& title, const QString& detail) {
        auto* const box = new QVBoxLayout;
        box->setSpacing(px(2));
        box->addStretch(1);
        box->addWidget(MakeText(title, Spotlight::Font(px(15), 500), Color::Text(), true));
        if (!detail.isEmpty()) {
            box->addWidget(
                MakeText(detail, Spotlight::Font(px(13), 400), Color::TextSoft(), true));
        }
        box->addStretch(1);
        return box;
    };
    QStringList about;
    if (!item.here.contents.empty()) {
        about << tr("Saved %1").arg(SaveText::Within(item.here.saved));
    }
    if (item.save.key.IsShared()) {
        about << tr("Shared by all profiles");
    }
    line->addLayout(words(game.name, about.join(QStringLiteral(" · "))), 5);
    line->addWidget(MakeIcon(look.icon, px(17), look.tint));
    line->addLayout(words(look.title, look.detail), 5);

    // As wide in every row, so that the states stay below each other.
    auto* const action = Plain(new QWidget);
    action->setMinimumWidth(px(92));
    auto* const action_line = new QHBoxLayout(action);
    action_line->setContentsMargins(0, 0, 0, 0);
    action_line->addStretch(1);
    const bool usable = !IsOff(item) && !SaveSyncManager::Instance()->IsSyncing() &&
                        !SaveManager::Instance()->IsPlaying(item.save.key.title_id);
    if (item.state == State::TwoVersions && usable) {
        auto* const compare =
            MakeButton(tr("Compare"), {}, PillButton::Kind::Control, 34, scale);
        compare->setAccessibleName(tr("Compare the saves of %1").arg(game.name));
        compare->setProperty("focusKey", QString(QStringLiteral("save-") + id));
        connect(compare, &QAbstractButton::clicked, this, [this, item] {
            SaveSyncManager::Instance()->AskWhichSave(
                this, item, false, [](const std::optional<Sync::Error>& error) {
                    if (error && !*error) {
                        SaveSyncManager::Instance()->Sync(Sync::Direction::Up);
                    }
                });
        });
        action_line->addWidget(compare);
    } else if (item.state == State::Newer && usable) {
        auto* const get = MakeButton(tr("Get it"), {}, PillButton::Kind::Control, 34, scale);
        get->setAccessibleName(tr("Get the save of %1").arg(game.name));
        get->setProperty("focusKey", QString(QStringLiteral("save-") + id));
        connect(get, &QAbstractButton::clicked, this, [this, item] { Get(item); });
        action_line->addWidget(get);
    }
    line->addWidget(action);
    auto* const toggle = new Spotlight::ToggleSwitch;
    toggle->setChecked(!IsOff(item));
    toggle->setAccessibleName(tr("Sync %1").arg(game.name));
    toggle->setProperty("focusKey", QString(QStringLiteral("toggle-") + id));
    connect(toggle, &QAbstractButton::toggled, this, [this, item_id = item.id](bool on) {
        auto* const manager = SaveSyncManager::Instance();
        auto settings = manager->Current();
        if (on) {
            settings.off.erase(item_id);
        } else {
            settings.off.insert(item_id);
        }
        if (!manager->ChangeSettings(settings)) {
            ShowProblem(tr("Lichii can't remember this"),
                        {Problem::Local,
                         {},
                         {QtCommon::SaveBackups::ErrorCode::WriteFailed, Files::StateFolder()}});
        }
        if (on) {
            manager->Sync(Sync::Direction::Up);
        } else {
            manager->Refresh();
        }
    });
    line->addWidget(toggle);
    return row;
}

void SaveSyncPage::ChooseFolder() {
    const auto picked = QtCommon::FilePicker::GetExistingDirectory(
        this, tr("Choose a folder that your sync app keeps the same"), QDir::homePath());
    if (picked.isEmpty()) {
        return;
    }
    auto next = SaveSyncManager::Instance()->Current();
    QDir folder(picked);
    // The folder that Lichii made on another PC means the one around it.
    if (folder.dirName() == QLatin1String(Sync::RemoteFolderName) &&
        folder.exists(QStringLiteral("pcs"))) {
        folder.cdUp();
    }
    next.kind = PlaceKind::Folder;
    next.folder = folder.absolutePath().toStdString();
    const auto path = Files::FromUtf8(next.folder);
    const auto inside = [&path](const std::filesystem::path& parent) {
        std::error_code ec;
        const auto relative = std::filesystem::weakly_canonical(path, ec)
                                  .lexically_relative(std::filesystem::weakly_canonical(parent, ec));
        return !relative.empty() && *relative.begin() != "..";
    };
    if (inside(Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir) / "user") ||
        inside(SaveManager::Folders().backups)) {
        Ask(this, {.icon = QStringLiteral("warning-circle"),
                   .tint = Color::Warning(),
                   .title = tr("Choose another folder"),
                   .text = tr("Lichii keeps your saves or their backups in this one."),
                   .choices = {tr("OK")}});
        return;
    }
    Prepare(std::move(next));
}

bool SaveSyncPage::AskServer(QWidget* parent, const QString& title, const QString& text, bool known,
                             Server& server) {
    for (;;) {
        auto* const content = Plain(new QWidget);
        auto* const rows = new QVBoxLayout(content);
        rows->setContentsMargins(0, 0, 0, 0);
        rows->setSpacing(8);
        QLineEdit* first = nullptr;
        if (!known) {
            first = AddField(rows, tr("Address of a folder on the server"), &server.address);
            first->setPlaceholderText(
                QStringLiteral("https://cloud.example.org/remote.php/dav/files/mila/"));
        }
        auto* const name = AddField(rows, tr("Name"), &server.user);
        auto* const secret = AddField(rows, tr("Password"), &server.password);
        secret->setEchoMode(QLineEdit::Password);
        first = first ? first : server.user.isEmpty() ? name : secret;
        QTimer::singleShot(0, first, [first] { first->setFocus(Qt::OtherFocusReason); });
        if (Ask(parent, {.icon = QStringLiteral("hard-drives"),
                         .tint = Color::Accent(),
                         .title = title,
                         .text = text,
                         .safe = tr("The password only goes to this server."),
                         .choices = {tr("Continue"), tr("Cancel")},
                         .content = content,
                         .note = tr("Do you sign in there with a code from your phone? Then make "
                                    "an app password in your account on the server and use that "
                                    "one."),
                         .width = 520}) != 0) {
            return false;
        }
        const auto url = Sync::ParseWebDavAddress(server.address);
        if (!url) {
            Ask(parent, {.icon = QStringLiteral("warning-circle"),
                         .tint = Color::Warning(),
                         .title = tr("That isn't an address"),
                         .text = tr("It looks like https://cloud.example.org/files/"),
                         .choices = {tr("OK")}});
            continue;
        }
        if (!known && url->scheme() == QLatin1String("http") && !Sync::IsAtHome(*url) &&
            Ask(parent, {.icon = QStringLiteral("warning-circle"),
                         .tint = Color::Warning(),
                         .title = tr("Others can read this connection"),
                         .text = tr("The address starts with http, and %1 doesn't look like a "
                                    "server in your home. Everyone between you and it can read "
                                    "your password and your saves. Use https if the server has it.")
                                     .arg(url->host()),
                         .choices = {tr("Use it anyway"), tr("Go back")},
                         .destructive = true}) != 0) {
            continue;
        }
        server.address = url->toString(QUrl::FullyEncoded);
        server.user = server.user.trimmed();
        return true;
    }
}

void SaveSyncPage::EnterServer(Sync::Settings next) {
    const bool on = next.on;
    next.kind = PlaceKind::WebDav;
    next.password_in_file = next.password_in_file && on;
    Server server{QString::fromStdString(next.address), QString::fromStdString(next.user), {}};
    if (!AskServer(this,
                   on ? tr("Sign in to %1").arg(SaveSyncManager::PlaceName(next))
                      : tr("Which server?"),
                   on ? QString{}
                      : tr("In Nextcloud you find the address in Files, under the settings at the "
                           "bottom left. On a NAS, turn on WebDAV first."),
                   on, server)) {
        return;
    }
    next.address = server.address.toStdString();
    next.user = server.user.toStdString();
    SaveSyncManager::Instance()->UsePassword(next, server.password);
    if (!on) {
        Prepare(std::move(next));
        return;
    }
    SignIn(next);
}

void SaveSyncPage::ChooseRclone() {
    auto next = SaveSyncManager::Instance()->Current();
    next.kind = PlaceKind::Rclone;
    next.rclone_locked = false;
    next.password_in_file = false;
    auto program = Files::FromUtf8(next.program);
    std::error_code ec;
    if (program.empty() || !std::filesystem::is_regular_file(program, ec)) {
        program = Sync::FindRclone();
    }
    if (program.empty()) {
        const int picked =
            Ask(this, {.icon = QStringLiteral("link"),
                       .tint = Color::Accent(),
                       .title = tr("Lichii can't find rclone"),
                       .text = tr("Install it from rclone.org and add your cloud with “rclone "
                                  "config”. If you have it already, show Lichii where it is."),
                       .choices = {tr("Find it myself"), tr("Open rclone.org"), tr("Cancel")},
                       .width = 480});
        if (picked == 1) {
            QDesktopServices::openUrl(QUrl(QStringLiteral("https://rclone.org/install/")));
        }
        if (picked != 0) {
            return;
        }
#ifdef _WIN32
        const auto filter = QStringLiteral("rclone (rclone.exe)");
#else
        const auto filter = QStringLiteral("rclone (rclone*)");
#endif
        const auto file = QtCommon::FilePicker::ChooseOpenFile(this, tr("Where is rclone?"),
                                                               QDir::homePath(), filter);
        if (file.isEmpty()) {
            return;
        }
        program = Files::FromUtf8(file.toStdString());
    }
    next.program = Common::FS::PathToUTF8String(program);
    ListRclonePlaces(std::move(next));
}

bool SaveSyncPage::AskRclonePassword(const Sync::Settings& place, const QString& text) {
    QString password;
    auto* const content = Plain(new QWidget);
    auto* const rows = new QVBoxLayout(content);
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(8);
    auto* const field = AddField(rows, tr("Password"), &password);
    field->setEchoMode(QLineEdit::Password);
    QTimer::singleShot(0, field, [field] { field->setFocus(Qt::OtherFocusReason); });
    if (Ask(this, {.icon = QStringLiteral("key"),
                   .tint = Color::Accent(),
                   .title = tr("Password of your rclone configuration"),
                   .text = text,
                   .safe = tr("Lichii only gives it to rclone."),
                   .choices = {tr("Continue"), tr("Cancel")},
                   .content = content,
                   .width = 480}) != 0) {
        return false;
    }
    SaveSyncManager::Instance()->UsePassword(place, password);
    return true;
}

void SaveSyncPage::ListRclonePlaces(Sync::Settings next) {
    busy_with = PlaceKind::Rclone;
    busy = tr("Looking…");
    Rebuild();
    SaveSyncManager::Instance()->ListRclonePlaces(
        next, [self = QPointer<SaveSyncPage>{this}, next](const Sync::Error& error,
                                                          const std::vector<std::string>& names) {
            if (!self) {
                return;
            }
            self->busy.clear();
            self->Rebuild();
            if (error.problem == Problem::SignIn) {
                auto locked = next;
                locked.rclone_locked = true;
                if (self->AskRclonePassword(locked, next.rclone_locked
                                                        ? SaveSyncManager::Explain(error)
                                                        : QString{})) {
                    self->ListRclonePlaces(std::move(locked));
                }
            } else if (error) {
                self->ShowProblem(tr("Lichii can't use rclone"), error);
            } else if (names.empty()) {
                Ask(self, {.icon = QStringLiteral("link"),
                           .tint = Color::Accent(),
                           .title = tr("rclone has no places yet"),
                           .text = tr("Add your cloud with “rclone config” in a terminal. Then come "
                                      "back here."),
                           .choices = {tr("OK")}});
            } else {
                self->PickRclonePlace(next, names);
            }
        });
}

void SaveSyncPage::PickRclonePlace(Sync::Settings next, const std::vector<std::string>& names) {
    const auto before = QString::fromStdString(next.address);
    QStringList choices;
    for (const auto& name : names) {
        choices << QString::fromStdString(name);
    }
    int place = std::max(static_cast<int>(choices.indexOf(before.section(QLatin1Char(':'), 0, 0))),
                         0);
    QString folder;
    auto* const content = Plain(new QWidget);
    auto* const rows = new QVBoxLayout(content);
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(8);
    rows->addWidget(
        MakeText(tr("Place in rclone"), Spotlight::Font(13, 600), Color::TextSoft()));
    auto* const pill = new ChoicePill(QStringLiteral("link"), tr("Place in rclone"), 40, 1.0);
    pill->SetChoices(choices, place);
    pill->chosen = [&place](int index) { place = index; };
    pill->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    rows->addWidget(pill);
    AddField(rows, tr("Folder there, if you want one"), &folder);
    if (Ask(this, {.icon = QStringLiteral("link"),
                   .tint = Color::Accent(),
                   .title = tr("Where should your saves go?"),
                   .text = tr("Lichii makes a folder “%1” there.")
                               .arg(QString::fromLatin1(Sync::RemoteFolderName)),
                   .safe = tr("Lichii doesn't change your rclone configuration."),
                   .choices = {tr("Continue"), tr("Cancel")},
                   .content = content,
                   .note = tr("A folder that you name has to exist. Places such as Amazon S3 need "
                              "one: the bucket."),
                   .width = 500}) != 0) {
        return;
    }
    next.address = QStringLiteral("%1:%2").arg(choices[place], folder.trimmed()).toStdString();
    Prepare(std::move(next));
}

void SaveSyncPage::SignIn(const Sync::Settings& next) {
    auto* const manager = SaveSyncManager::Instance();
    busy_with = next.kind;
    busy = tr("Signing in…");
    Rebuild();
    manager->Look(next, [self = QPointer<SaveSyncPage>{this}, next](const Sync::Error& error,
                                                                    const Sync::Preview&) {
        if (!self) {
            return;
        }
        self->busy.clear();
        self->Rebuild();
        if (!SaveSyncManager::Instance()->Current().on) {
            return;
        }
        if (error) {
            self->ShowProblem(tr("That didn't work yet"), error);
            return;
        }
        self->KeepPassword(next, [](const Sync::Settings& kept) {
            auto* const syncs = SaveSyncManager::Instance();
            // The player can have turned syncing off or changed something else meanwhile.
            auto now = syncs->Current();
            if (!now.on) {
                syncs->ForgetPassword(kept);
                return;
            }
            if (now.kind != kept.kind || now.address != kept.address) {
                return;
            }
            now.user = kept.user;
            now.password_in_file = kept.password_in_file;
            now.rclone_locked = kept.rclone_locked;
            syncs->ChangeSettings(now);
            syncs->Sync(Sync::Direction::Both);
        });
    });
}

void SaveSyncPage::KeepPassword(Sync::Settings next,
                                std::function<void(Sync::Settings)> go_on) {
    if (!Sync::HasPassword(next)) {
        go_on(std::move(next));
        return;
    }
    SaveSyncManager::Instance()->KeepPassword(
        next, [self = QPointer<SaveSyncPage>{this}, next,
               go_on = std::move(go_on)](PasswordStore::Result result) mutable {
            if (!self) {
                return;
            }
            if (result == PasswordStore::Result::Done) {
                go_on(std::move(next));
                return;
            }
            const int picked = Ask(
                self,
                {.icon = QStringLiteral("key"),
                 .tint = Color::Warning(),
                 .title = next.password_in_file
                              ? tr("Lichii can't write that file")
                              : tr("Your system can't keep the password"),
                 .text = tr("Lichii found no keyring that takes it. It can ask you before the "
                            "first game each time, or keep the password in a file."),
                 .choices = {tr("Ask me each time"), tr("Keep it in a file")},
                 .note = tr("In a file, every program that you run can read it."),
                 .width = 500});
            next.password_in_file = picked == 1;
            if (picked == 1) {
                self->KeepPassword(std::move(next), std::move(go_on));
            } else if (picked == 0) {
                go_on(std::move(next));
            } else {
                self->busy.clear();
                self->Rebuild();
            }
        });
}

void SaveSyncPage::Prepare(Sync::Settings next) {
    if (!next.on) {
        // The question only shows what the profile in use sends. The others join by themselves.
        std::erase_if(next.players, [owner = CurrentSaveOwner()](const auto& player) {
            return player.first != owner;
        });
    }
    busy_with = next.kind;
    busy = tr("Looking…");
    Rebuild();
    SaveSyncManager::Instance()->Look(
        next, [self = QPointer<SaveSyncPage>{this}, next,
               looked_for = CurrentSaveOwner()](const Sync::Error& error,
                                                const Sync::Preview& preview) {
            if (!self) {
                return;
            }
            if (error) {
                self->busy.clear();
                self->Rebuild();
                self->ShowProblem(tr("Lichii can't use this place"), error);
                if (self && next.kind == PlaceKind::WebDav && !next.on) {
                    self->EnterServer(next);
                }
                return;
            }
            const auto states = std::make_shared<std::vector<SaveState>>();
            const auto owner = CurrentSaveOwner();
            SaveManager::Instance()->Run(
                [states, owner, folders = SaveManager::Folders()] {
                    *states = ReadSaves(
                        folders, Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir), owner);
                },
                [self, next, preview, states, owner, looked_for] {
                    if (!self) {
                        return;
                    }
                    if (owner != looked_for || owner != CurrentSaveOwner()) {
                        // The player switched profiles meanwhile.
                        self->Prepare(next);
                        return;
                    }
                    self->busy.clear();
                    self->Rebuild();
                    std::size_t saves = 0;
                    u64 bytes = 0;
                    for (const auto& state : *states) {
                        saves += state.exists;
                        bytes += state.size;
                    }
                    self->Confirm(next, preview, saves, bytes);
                });
        });
}

void SaveSyncPage::Confirm(Sync::Settings next, const Sync::Preview& preview, std::size_t saves,
                           u64 bytes) {
    const auto owner = CurrentSaveOwner();
    const auto profile = ProfileName(owner);
    const bool added = next.on;
    auto* const content = Plain(new QWidget);
    auto* const rows = new QVBoxLayout(content);
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(10);
    const auto label = [&](const QString& text) {
        rows->addWidget(MakeText(text, Spotlight::Font(13, 600), Color::TextSoft()));
    };

    // Two profiles of this PC can't share the saves of one player.
    auto there = preview.players;
    std::erase_if(there, [&](const auto& found) {
        return std::ranges::any_of(next.players, [&](const auto& player) {
            return player.first != owner && player.second.id == found.player.id;
        });
    });
    // The one that this profile had before, else the one with its name.
    int player = static_cast<int>(there.size());
    const auto before = next.players.find(owner);
    const bool known = before != next.players.end() &&
                       std::ranges::any_of(there, [&before](const auto& found) {
                           return found.player.id == before->second.id;
                       });
    QStringList players;
    for (std::size_t i = 0; i < there.size(); ++i) {
        const auto& found = there[i];
        QStringList pcs;
        for (const auto& pc : found.pcs) {
            pcs << QString::fromStdString(pc);
        }
        const auto name = QString::fromStdString(found.player.name);
        players << tr("%1's saves from %2", "Mila's saves from Desktop")
                       .arg(name, QLocale().createSeparatedList(pcs));
        if (known ? before->second.id == found.player.id : name == profile) {
            player = static_cast<int>(i);
        }
    }
    if (!players.isEmpty()) {
        players << tr("Somebody else's. Keep mine apart.");
        label(tr("Whose saves are there?"));
        auto* const whose =
            new ChoicePill(QStringLiteral("user-circle"), tr("Whose saves are there?"), 40, 1.0);
        whose->SetChoices(players, player);
        whose->chosen = [&player](int index) { player = index; };
        whose->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        rows->addWidget(whose);
        rows->addWidget(MakeText(tr("With the same player, a save continues on both PCs. Where both "
                                    "already have one, Lichii asks which to go on with."),
                                 Spotlight::Font(13, 400), Color::TextSoft(), true));
        rows->addSpacing(4);
    }
    QLineEdit* pc_name = nullptr;
    if (!added) {
        label(tr("The name of this PC"));
        pc_name = new QLineEdit(next.pc_name.empty() ? ThisPcName()
                                                     : QString::fromStdString(next.pc_name));
        pc_name->setMaxLength(40);
        pc_name->setFont(Spotlight::Font(14, 500));
        pc_name->setMinimumHeight(42);
        pc_name->setAccessibleName(tr("The name of this PC"));
        rows->addWidget(pc_name);
    }

    const auto folder = PathOf(next);
    QString name_now = pc_name ? pc_name->text() : QString{};
    if (pc_name) {
        connect(pc_name, &QLineEdit::textChanged, content,
                [&name_now](const QString& text) { name_now = text; });
    }
    const int picked = Ask(
        this,
        {.icon = IconOf(next),
         .tint = Color::Accent(),
         .title = added ? tr("Sync the saves of %1 too?").arg(profile)
                        : tr("Start syncing your saves?"),
         .text = saves == 0
                     ? tr("This PC has no saves yet. They go to %1 after you play.").arg(folder)
                     : tr("%n save(s), %1 in all, go to %2. So do new ones after you play.", nullptr,
                          static_cast<int>(saves))
                           .arg(SaveText::Size(bytes), folder),
         .safe = tr("Your saves stay on this PC. Lichii never replaces one without a backup."),
         .choices = {tr("Start"), tr("Cancel")},
         .content = content,
         .note = tr("Everyone who can open that folder can read your saves, the name of this PC and "
                    "of your profile."),
         .width = 540});
    if (picked != 0) {
        return;
    }
    if (const auto name = name_now.trimmed(); !name.isEmpty()) {
        next.pc_name = name.toStdString();
    } else if (next.pc_name.empty()) {
        next.pc_name = ThisPcName().toStdString();
    }
    const auto index = static_cast<std::size_t>(player);
    if (index < there.size()) {
        next.players[owner] = {there[index].player.id, profile.toStdString()};
    } else {
        // The id of the profile, unless somebody brought this very profile over from there.
        const bool taken = std::ranges::any_of(
            preview.players, [&](const auto& found) { return found.player.id == owner; });
        next.players[owner] = {taken ? QUuid::createUuid()
                                           .toString(QUuid::Id128)
                                           .toUpper()
                                           .toStdString()
                                     : owner,
                               profile.toStdString()};
    }
    next.on = true;
    busy = tr("Starting…");
    Rebuild();
    if (added) {
        Connect(next);
        return;
    }
    KeepPassword(std::move(next), [this](const Sync::Settings& kept) { Connect(kept); });
}

void SaveSyncPage::Connect(const Sync::Settings& next) {
    SaveSyncManager::Instance()->Connect(
        next, [self = QPointer<SaveSyncPage>{this}, next](const Sync::Error& error) {
            auto* const manager = SaveSyncManager::Instance();
            if (error && !manager->Current().on) {
                manager->ForgetPassword(next);
            }
            if (!self) {
                return;
            }
            self->busy.clear();
            self->Rebuild();
            if (error && error.problem != Problem::Cancelled) {
                self->ShowProblem(tr("Lichii can't use this place"), error);
            }
        });
}

void SaveSyncPage::TurnOff() {
    const auto& now = SaveSyncManager::Instance()->Current();
    if (Ask(this, {.icon = IconOf(now),
                   .tint = Color::Accent(),
                   .title = tr("Stop syncing on this PC?"),
                   .text = Sync::HasPassword(now)
                               ? tr("The files at the other end stay there, and your other PCs go "
                                    "on. Lichii forgets the password.")
                               : tr("The files at the other end stay there, and your other PCs go "
                                    "on."),
                   .safe = tr("All your saves and backups stay on this PC."),
                   .choices = {tr("Turn off"), tr("Cancel")}}) != 0) {
        return;
    }
    auto settings = SaveSyncManager::Instance()->Current();
    settings.on = false;
    if (!SaveSyncManager::Instance()->ChangeSettings(settings)) {
        ShowProblem(tr("Lichii can't turn it off"),
                    {Problem::Local,
                     {},
                     {QtCommon::SaveBackups::ErrorCode::WriteFailed, Files::StateFolder()}});
    }
}

void SaveSyncPage::StartAgain() {
    SaveSyncManager::Instance()->StartAgain(
        [self = QPointer<SaveSyncPage>{this}](const Sync::Error& error) {
            if (self && error) {
                self->ShowProblem(tr("Lichii can't use this place"), error);
            }
        });
}

void SaveSyncPage::Get(const Sync::Item& item) {
    SaveSyncManager::Instance()->Choose(
        item, item.there.front().contents,
        [self = QPointer<SaveSyncPage>{this}](const Sync::Error& error) {
            SaveSyncManager::Instance()->Refresh();
            if (self && error && error.problem != Problem::Cancelled) {
                self->ShowProblem(tr("The newer save isn't here"), error);
            }
        });
}

void SaveSyncPage::ShowProblem(const QString& title, const Sync::Error& error) {
    Ask(this, {.icon = QStringLiteral("warning-circle"),
               .tint = Color::Warning(),
               .title = title,
               .text = SaveSyncManager::Explain(error),
               .safe = error.local.code == QtCommon::SaveBackups::ErrorCode::Unfinished
                           ? tr("Nothing is lost. Lichii tries again at the next start.")
                           : tr("Your saves weren't touched."),
               .choices = {tr("OK")}});
}
