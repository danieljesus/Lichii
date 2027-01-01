// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <map>
#include <set>
#include <utility>

#include <QAbstractButton>
#include <QApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPainter>
#include <QPointer>
#include <QRegularExpression>
#include <QScrollArea>
#include <QShortcut>
#include <QStorageInfo>
#include <QStyle>
#include <QTemporaryDir>
#include <QUrl>
#include <QVBoxLayout>

#include "common/fs/path_util.h"
#include "common/string_util.h"
#include "core/core.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/launch_timestamp_cache.h"
#include "frontend_common/config.h"
#include "frontend_common/data_manager.h"
#include "lichii/configuration/settings_dialog.h"
#include "lichii/game/search_field.h"
#include "lichii/save_manager.h"
#include "lichii/save_recovery_dialog.h"
#include "lichii/save_sync_manager.h"
#include "lichii/saves_page.h"
#include "lichii/saves_widgets.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"
#include "qt_common/abstract/file_picker.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"
#include "qt_common/util/console_saves.h"
#include "qt_common/util/save_webdav.h"

namespace Backups = QtCommon::SaveBackups;
namespace Color = Spotlight::Color;
namespace Console = QtCommon::ConsoleSaves;
namespace Files = FrontendCommon::SaveFiles;
namespace Sync = QtCommon::SaveSync;
namespace fs = std::filesystem;
using Backups::ErrorCode;
using Backups::Kind;
using namespace SaveWidgets;

namespace {

constexpr int RowHeight = 62;
/// Below this, a row has its last backup under the game.
constexpr int NarrowRow = 640;
constexpr int NarrowTools = 900;
constexpr int FirstVersions = 10;

fs::path SaveRoot() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::SaveDir);
}

QString PathText(const fs::path& path) {
    return QDir::toNativeSeparators(QString::fromStdString(Common::FS::PathToUTF8String(path)));
}

void OpenInFiles(const fs::path& path) {
    QDesktopServices::openUrl(
        QUrl::fromLocalFile(QString::fromStdString(Common::FS::PathToUTF8String(path))));
}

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

s64 LastPlayed(u64 title_id) {
    return Core::LaunchTimestampCache::FindLaunchTimestamp(title_id).value_or(0) * 1000;
}

QString KindName(const Backups::Version& version) {
    if (!version.name.empty()) {
        return QString::fromStdString(version.name);
    }
    switch (version.kind) {
    case Kind::BeforePlay:
        return SaveDetails::tr("Before you played");
    case Kind::AfterPlay:
        return SaveDetails::tr("After you played");
    case Kind::BeforeRestore:
        return SaveDetails::tr("Before you restored");
    case Kind::BeforeDelete:
        return SaveDetails::tr("Before you deleted the save");
    case Kind::Synced:
        return SaveDetails::tr("Synced with another PC");
    case Kind::Manual:
        break;
    }
    return SaveDetails::tr("Your backup");
}

QString SizeAndFiles(u64 size, u32 files) {
    return SaveDetails::tr("%1, %n file(s)", nullptr, static_cast<int>(files))
        .arg(SaveText::Size(size));
}

/// A save in the list, or something else to choose from. The whole row can be clicked.
class SaveRow final : public QAbstractButton {
public:
    SaveRow(const QString& name_, const QString& about_, const QPixmap& picture_, bool first_,
            qreal scale_)
        : name{name_}, first{first_}, scale{scale_}, picture{picture_}, about{about_} {
        SetUp(QStringLiteral("%1. %2").arg(name, about));
    }

    SaveRow(const SaveState& state, const SaveManager::Game& game, bool playing, bool first_,
            qreal scale_)
        : name{game.name}, size{state.exists ? SaveText::Size(state.size) : QString{}},
          first{first_}, scale{scale_}, picture{game.icon} {
        QStringList parts;
        if (!game.console.isEmpty()) {
            parts << game.console;
        }
        const s64 played = LastPlayed(state.save.key.title_id);
        parts << (playing         ? SavesList::tr("Playing now")
                  : !state.exists ? SavesList::tr("No save, only backups")
                  : played > 0    ? SavesList::tr("Played %1").arg(SaveText::Within(played))
                                  : SavesList::tr("Saved %1").arg(SaveText::Within(state.saved)));
        if (state.save.key.IsShared()) {
            parts << SavesList::tr("Shared by all profiles");
        }
        about = parts.join(QStringLiteral(" · "));
        if (state.error) {
            icon = QStringLiteral("warning-circle");
            tint = Color::Warning();
            backup = SavesList::tr("The save can't be read");
        } else if (!state.latest) {
            icon = QStringLiteral("warning-circle");
            tint = Color::Warning();
            backup = state.has_versions ? SavesList::tr("The backups are damaged")
                                        : SavesList::tr("No backup yet");
        } else {
            const bool current = state.backed_up || !state.exists;
            icon = current ? QStringLiteral("check-circle") : QStringLiteral("clock");
            tint = current ? Color::Success() : Color::TextSecondary();
            backup = SaveText::When(state.latest->created);
        }
        SetUp(QStringLiteral("%1. %2. %3. %4: %5")
                  .arg(name, about, size, SavesList::tr("Last backup"), backup));
    }

    static int SizeLeft(int width) {
        return width * 56 / 100;
    }
    static int BackupLeft(int width) {
        return width * 69 / 100;
    }

    bool hasHeightForWidth() const override {
        return true;
    }
    int heightForWidth(int width) const override {
        return Px(width < Px(NarrowRow) && !backup.isEmpty() ? RowHeight + 22 : RowHeight);
    }
    QSize sizeHint() const override {
        return {Px(400), heightForWidth(width())};
    }
    QSize minimumSizeHint() const override {
        return {Px(240), heightForWidth(width())};
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setRenderHint(QPainter::SmoothPixmapTransform);
        const bool focused = Spotlight::HasKeyboardFocus(this);
        if (!first && !focused) {
            painter.fillRect(QRect(0, 0, width(), 1), Color::Divider());
        }
        if (focused || underMouse()) {
            painter.setPen(focused ? QPen(Color::Accent(), Spotlight::IsBigPictureActive() ? 3 : 2)
                                   : QPen(Qt::NoPen));
            painter.setBrush(focused ? Color::AccentSoft() : Color::FillFaint());
            painter.drawRoundedRect(QRectF(rect()).adjusted(1, 1, -1, -1), GroupRadius,
                                    GroupRadius);
        }
        const bool narrow = width() < Px(NarrowRow) || backup.isEmpty();
        const int side = Px(40);
        const int left = Px(18);
        const QRect tile(left, (height() - side) / 2, side, side);
        if (picture.isNull()) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(Color::Fill());
            painter.drawRoundedRect(tile, Px(10), Px(10));
            painter.drawPixmap(tile.adjusted(side / 4, side / 4, -side / 4, -side / 4),
                               Spotlight::IconPixmap(u"floppy-disk", side / 2,
                                                     Color::TextSecondary(), devicePixelRatioF()));
        } else {
            Spotlight::PaintWholeIcon(painter, tile, picture, Px(10));
        }
        const int caret = Px(15);
        const int right = width() - Px(14);
        painter.drawPixmap(right - caret, (height() - caret) / 2,
                           Spotlight::IconPixmap(u"caret-right", caret, Color::TextSecondary(),
                                                 devicePixelRatioF()));
        const int text = left + side + Px(14);
        const int text_end = (narrow ? right - caret : SizeLeft(width())) - Px(14);
        Line(painter, QRect(text, Px(11), text_end - text, Px(21)), name,
             Spotlight::Font(Px(15), 500), Color::Text());
        Line(painter, QRect(text, Px(32), text_end - text, Px(19)), about,
             Spotlight::Font(Px(13), 400), Color::TextSoft());
        if (backup.isEmpty()) {
            return;
        }
        const auto font = Spotlight::Font(Px(13), 500);
        if (narrow) {
            const QRect below(text, Px(54), text_end - text, Px(19));
            painter.drawPixmap(below.left(), below.top() + Px(2),
                               Spotlight::IconPixmap(icon, Px(15), tint, devicePixelRatioF()));
            Line(painter, below.adjusted(Px(22), 0, 0, 0),
                 size.isEmpty() ? backup : QStringLiteral("%1 · %2").arg(backup, size), font,
                 Color::Text());
            return;
        }
        Line(painter,
             QRect(SizeLeft(width()), 0, BackupLeft(width()) - SizeLeft(width()), height()), size,
             Spotlight::Font(Px(13), 400), Color::TextSoft());
        const int status = BackupLeft(width());
        painter.drawPixmap(status, (height() - Px(16)) / 2,
                           Spotlight::IconPixmap(icon, Px(16), tint, devicePixelRatioF()));
        Line(painter, QRect(status + Px(24), 0, right - caret - Px(30) - status, height()), backup,
             font, Color::Text());
    }

private:
    void SetUp(const QString& accessible_name) {
        Plain(this);
        setText(name);
        setAccessibleName(accessible_name);
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        QSizePolicy policy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        policy.setHeightForWidth(true);
        setSizePolicy(policy);
    }

    int Px(int value) const {
        return qRound(value * scale);
    }

    static void Line(QPainter& painter, const QRect& area, const QString& text, const QFont& font,
                     const QColor& color) {
        painter.setFont(font);
        painter.setPen(color);
        painter.drawText(area, Qt::AlignLeft | Qt::AlignVCenter,
                         painter.fontMetrics().elidedText(text, Qt::ElideRight, area.width()));
    }

    const QString name;
    const QString size;
    const bool first;
    const qreal scale;
    const QPixmap picture;
    QString about;
    QString icon;
    QString backup;
    QColor tint;
};

/// The names of the columns, above the rows.
class ListHeader final : public QWidget {
public:
    ListHeader(QString total_, qreal scale_) : total{std::move(total_)}, scale{scale_} {
        Plain(this);
        setFixedHeight(qRound(36 * scale));
        setAccessibleName(total);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setFont(Spotlight::Font(qRound(13 * scale), 500));
        painter.setPen(Color::TextSoft());
        const auto draw = [&](int left, const QString& text) {
            painter.drawText(QRect(left, 0, width() - left, height()),
                             Qt::AlignLeft | Qt::AlignVCenter, text);
        };
        draw(qRound(18 * scale), total);
        if (width() >= qRound(NarrowRow * scale)) {
            draw(SaveRow::SizeLeft(width()), SavesList::tr("Size"));
            draw(SaveRow::BackupLeft(width()), SavesList::tr("Last backup"));
        }
    }

private:
    const QString total;
    const qreal scale;
};

/// How far one save is from another, such as "18 hours older".
QString Difference(s64 time, s64 from) {
    const s64 minutes = std::abs(time - from) / 60'000;
    if (minutes < 1) {
        return SaveDetails::tr("From the same time");
    }
    const auto count = [](s64 value) { return static_cast<int>(value); };
    const QString span = minutes < 60 ? SaveDetails::tr("%n minute(s)", nullptr, count(minutes))
                         : minutes < 48 * 60
                             ? SaveDetails::tr("%n hour(s)", nullptr, count(minutes / 60))
                             : SaveDetails::tr("%n day(s)", nullptr, count(minutes / 60 / 24));
    return time < from ? SaveDetails::tr("%1 older", "18 hours older").arg(span)
                       : SaveDetails::tr("%1 newer", "18 hours newer").arg(span);
}

struct Choice {
    QString name;
    QString about;
    QPixmap picture;
};

/// Shows a list to choose from, with a search if it is long. Returns the index, or -1.
int Pick(QWidget* parent, Question question, const std::vector<Choice>& choices) {
    constexpr int VisibleRows = 6;
    const qreal scale = PictureScale(parent->window());
    auto* const content = Plain(new QWidget);
    auto* const column = new QVBoxLayout(content);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(10);
    auto* const list = Plain(new QWidget);
    auto* const rows = new QVBoxLayout(list);
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(0);
    int picked = -1;
    std::vector<SaveRow*> buttons;
    for (const auto& choice : choices) {
        const int index = static_cast<int>(buttons.size());
        auto* const row = new SaveRow(choice.name, choice.about, choice.picture, index == 0, scale);
        QObject::connect(row, &QAbstractButton::clicked, content, [content, &picked, index] {
            picked = index;
            static_cast<QDialog*>(content->window())->accept();
        });
        rows->addWidget(row);
        buttons.push_back(row);
    }
    rows->addStretch();
    if (buttons.size() > VisibleRows) {
        auto* const search = new GameListSearchField;
        search->setPlaceholderText(SavesList::tr("Search"));
        search->setAccessibleName(SavesList::tr("Search"));
        search->SetShortcutLabel({});
        search->setMaximumWidth(QWIDGETSIZE_MAX);
        QObject::connect(search, &QLineEdit::textChanged, content, [buttons](const QString& text) {
            const auto words = text.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            for (auto* const row : buttons) {
                row->setVisible(std::ranges::all_of(words, [row](const QString& word) {
                    return row->accessibleName().contains(word, Qt::CaseInsensitive);
                }));
            }
        });
        column->addWidget(search);
    }
    auto* const scroll = new QScrollArea;
    Plain(scroll);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setWidget(list);
    Plain(scroll->viewport());
    scroll->setFixedHeight(std::min(static_cast<int>(buttons.size()), VisibleRows) *
                           qRound(RowHeight * scale));
    auto* const group = MakeGroup();
    RowsOf(group)->addWidget(scroll);
    column->addWidget(group);
    question.content = content;
    question.start = buttons.front();
    question.choices = {SavesList::tr("Cancel")};
    question.width = 600;
    Ask(parent, question);
    return picked;
}

struct Side {
    QString title;
    s64 time = 0;
    u64 size = 0;
    u32 files = 0;
    QString icon;
    QColor tint;
    QString note;
};

/// What takes the place of a save, next to what is there now, if anything.
QWidget* MakeComparison(const QWidget* window, const std::optional<Side>& now, const Side& next) {
    auto* const compare = Plain(new QWidget);
    auto* const sides = new QHBoxLayout(compare);
    sides->setContentsMargins(0, 0, 0, 0);
    sides->setSpacing(16);
    if (Spotlight::IsBigPictureActive() &&
        Spotlight::FormFactorForSize(window->size()) == Spotlight::BigPictureFormFactor::Phone) {
        sides->setDirection(QBoxLayout::TopToBottom);
    }
    const auto add = [sides](const Side& side, bool target) {
        auto* const box =
            new Panel(target ? Color::AccentSoft() : Color::FillFaint(),
                      target ? Color::WithAlpha(Color::Accent(), 0x80) : Color::Stroke(),
                      Spotlight::Radius::Panel);
        auto* const lines = new QVBoxLayout(box);
        lines->setContentsMargins(17, 15, 17, 15);
        lines->setSpacing(6);
        lines->addWidget(MakeText(side.title, Spotlight::Font(13, 500), Color::TextSoft(), true));
        lines->addWidget(
            MakeText(SaveText::When(side.time), Spotlight::Font(17, 600), Color::Text(), true));
        lines->addWidget(MakeText(SizeAndFiles(side.size, side.files), Spotlight::Font(13, 400),
                                  Color::TextSoft(), true));
        auto* const line = new QHBoxLayout;
        line->setSpacing(8);
        line->addWidget(MakeIcon(side.icon, 15, side.tint));
        line->addWidget(MakeText(side.note, Spotlight::Font(13, 600), side.tint, true), 1);
        lines->addLayout(line);
        sides->addWidget(box, 1);
    };
    if (now) {
        add(*now, false);
        sides->addWidget(
            MakeIcon(sides->direction() == QBoxLayout::TopToBottom ? u"arrow-down" : u"arrow-right",
                     18, Color::Accent()),
            0, Qt::AlignCenter);
    }
    add(next, true);
    return compare;
}

Side WhatIsThereNow(const SaveState& state) {
    return {.title = SaveDetails::tr("What you have now"),
            .time = state.saved,
            .size = state.size,
            .files = state.files,
            .icon = QStringLiteral("floppy-disk"),
            .tint = Color::Success(),
            .note = SaveDetails::tr("Kept as a backup")};
}

/// Numbered things for the player to do, each with a line that explains it.
QWidget* MakeSteps(const std::vector<std::pair<QString, QString>>& steps) {
    auto* const list = Plain(new QWidget);
    auto* const rows = new QVBoxLayout(list);
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(12);
    int number = 0;
    for (const auto& [title, text] : steps) {
        auto* const row = new QHBoxLayout;
        row->setSpacing(14);
        auto* const tile = new Panel(Color::Fill(), Qt::transparent, 15);
        tile->setFixedSize(30, 30);
        auto* const centre = new QVBoxLayout(tile);
        centre->setContentsMargins(0, 0, 0, 0);
        centre->addWidget(
            MakeText(QString::number(++number), Spotlight::Font(14, 600), Color::Accent()), 0,
            Qt::AlignCenter);
        row->addWidget(tile, 0, Qt::AlignTop);
        auto* const words = new QVBoxLayout;
        words->setSpacing(2);
        words->addWidget(MakeText(title, Spotlight::Font(14, 600), Color::Text(), true));
        words->addWidget(MakeText(text, Spotlight::Font(13, 400), Color::TextSoft(), true));
        row->addLayout(words, 1);
        rows->addLayout(row);
    }
    return list;
}

bool IsSwitch2(u64 title_id) {
    return title_id >> 56 == 4;
}

/// The game of a console backup as the player knows it.
QString GameName(const Console::Found& found) {
    SaveManager::Game game;
    if (found.title_id) {
        game = SaveManager::Instance()->FindGame(*found.title_id);
    }
    if (game.in_library || found.game_folder.empty()) {
        return game.name.isEmpty()
                   ? QString::fromStdString(Common::FS::PathToUTF8String(found.path.filename()))
                   : game.name;
    }
    // Checkpoint puts the id in front: "0x0100F2C0115B6000 Its name".
    const auto folder = QString::fromStdString(found.game_folder);
    return found.tool == Console::Tool::Checkpoint && folder.size() > 19 ? folder.mid(19) : folder;
}

QString ToolName(Console::Tool tool) {
    return tool == Console::Tool::Jksv         ? QStringLiteral("JKSV")
           : tool == Console::Tool::Checkpoint ? QStringLiteral("Checkpoint")
                                               : QString{};
}

std::unique_ptr<Sync::WebDavFolder> OpenServer(const SaveSyncPage::Server& server) {
    return Sync::OpenWebDavFolder(QUrl(server.address), server.user,
                                  [password = server.password] { return std::optional{password}; });
}

/// Asks before it removes old backups, and then calls `after`.
void FreeUpSpace(QWidget* parent, std::function<void()> after) {
    const auto usage = std::make_shared<Backups::Usage>();
    const auto folders = SaveManager::Folders();
    SaveManager::Instance()->Run(
        [usage, folders] { *usage = Backups::Measure(folders); },
        [usage, folders, after = std::move(after), window = QPointer<QWidget>{parent}] {
            if (!window) {
                return;
            }
            if (usage->removable_versions == 0) {
                Ask(window, {.icon = QStringLiteral("info"),
                             .tint = Color::Info(),
                             .title = SaveFolders::tr("There is nothing to remove"),
                             .text = SaveFolders::tr("Lichii only has the last backup of each save "
                                                     "and the ones you pinned."),
                             .choices = {SaveFolders::tr("OK")}});
                return;
            }
            if (Ask(window,
                    {.title = SaveFolders::tr("Remove old backups?"),
                     .text = SaveFolders::tr("This frees %1 and removes %n backup(s).", nullptr,
                                             static_cast<int>(usage->removable_versions))
                                 .arg(SaveText::Size(usage->removable_bytes)),
                     .safe = SaveFolders::tr(
                         "The last backup of each save and the ones you pinned stay."),
                     .choices = {SaveFolders::tr("Remove them"), SaveFolders::tr("Cancel")},
                     .destructive = true}) != 0) {
                return;
            }
            const auto error = std::make_shared<Backups::Error>();
            SaveManager::Instance()->Run(
                [error, folders] { *error = Backups::FreeUp(folders); },
                [error, after, window] {
                    emit SaveManager::Instance() -> Changed();
                    if (window && *error) {
                        Ask(window, {.icon = QStringLiteral("warning-circle"),
                                     .tint = Color::Warning(),
                                     .title = SaveFolders::tr("Not all of them could be removed"),
                                     .text = SaveManager::Explain(*error),
                                     .choices = {SaveFolders::tr("OK")}});
                    } else if (window && after) {
                        after();
                    }
                });
        });
}

} // namespace

QString SaveText::When(s64 milliseconds) {
    const auto time = QDateTime::fromMSecsSinceEpoch(milliseconds);
    const auto today = QDate::currentDate();
    const auto clock = QLocale().toString(time.time(), QLocale::ShortFormat);
    if (time.date() == today) {
        return SavesList::tr("Today, %1").arg(clock);
    }
    if (time.date() == today.addDays(-1)) {
        return SavesList::tr("Yesterday, %1").arg(clock);
    }
    const auto day = QLocale().toString(time.date(), time.date().year() == today.year()
                                                         ? QStringLiteral("d MMM")
                                                         : QStringLiteral("d MMM yyyy"));
    return SavesList::tr("%1, %2", "a day, a time").arg(day, clock);
}

QString SaveText::Within(s64 milliseconds) {
    const auto time = QDateTime::fromMSecsSinceEpoch(milliseconds);
    const auto today = QDate::currentDate();
    const auto clock = QLocale().toString(time.time(), QLocale::ShortFormat);
    return time.date() == today               ? SavesList::tr("today, %1").arg(clock)
           : time.date() == today.addDays(-1) ? SavesList::tr("yesterday, %1").arg(clock)
                                              : When(milliseconds);
}

QString SaveText::Size(u64 bytes) {
    return QString::fromStdString(FrontendCommon::DataManager::ReadableBytesSize(bytes));
}

std::string CurrentSaveOwner() {
    const auto uuid = QtCommon::system->GetProfileManager().GetUser(
        static_cast<std::size_t>(Settings::values.current_user.GetValue()));
    return Files::OwnerOf(uuid ? uuid->AsU128() : u128{});
}

SavesList::SavesList(QWidget* parent) : QWidget(parent) {
    Plain(this);
    auto* const column = new QVBoxLayout(this);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(16);
    tools = Plain(new QWidget);
    tools_layout = new QGridLayout(tools);
    tools_layout->setContentsMargins(0, 0, 0, 0);
    tools_layout->setHorizontalSpacing(10);
    tools_layout->setVerticalSpacing(10);
    column->addWidget(tools);
    body = new QVBoxLayout;
    body->setSpacing(16);
    column->addLayout(body);

    const qreal picture =
        PictureScale(QApplication::activeWindow() ? QApplication::activeWindow() : this);
    search = new GameListSearchField;
    search->setPlaceholderText(tr("Search games"));
    search->setAccessibleName(tr("Search games"));
    search->SetShortcutLabel({});
    search->SetFieldHeight(qRound(36 * picture), qRound(260 * picture));
    connect(search, &QLineEdit::textChanged, this, &SavesList::Rebuild);

    auto* const who = new ChoicePill(QStringLiteral("user-circle"), tr("Profile"), 36, picture);
    who->chosen = [this](int index) {
        profile = static_cast<std::size_t>(index);
        result.clear();
        Load();
    };
    profile_choice = who;
    auto* const sort = new ChoicePill(QStringLiteral("sort-ascending"), tr("Sort by"), 36, picture);
    sort->SetChoices({tr("Last played"), tr("Name"), tr("Size"), tr("Last backup")}, 0);
    sort->chosen = [this](int index) {
        order = index;
        Rebuild();
    };
    order_choice = sort;
    back_up_all = MakeButton(tr("Back up all"), QStringLiteral("floppy-disk"),
                             PillButton::Kind::Accent, 36, picture);
    connect(back_up_all, &QAbstractButton::clicked, this, &SavesList::BackUpAll);
    bring_in = MakeButton(tr("Bring a save in"), QStringLiteral("download-simple"),
                          PillButton::Kind::Control, 36, picture);
    connect(bring_in, &QAbstractButton::clicked, this, &SavesList::BringIn);
    PlaceTools();
    connect(SaveManager::Instance(), &SaveManager::Changed, this, [this] {
        if (isVisible() && !working) {
            Load();
        }
    });
}

QString SavesList::SearchText() const {
    QStringList words{tr("Saves"),
                      tr("Back up all"),
                      tr("Restore"),
                      tr("Backup"),
                      tr("Bring a save in"),
                      QStringLiteral("JKSV"),
                      QStringLiteral("Checkpoint")};
    for (const auto& state : saves) {
        words << SaveManager::Instance()->FindGame(state.save.key.title_id).name;
    }
    return words.join(QLatin1Char('\n'));
}

void SavesList::PlaceTools() {
    narrow = width() < qRound(NarrowTools * PictureScale(window()));
    while (QLayoutItem* const item = tools_layout->takeAt(0)) {
        delete item;
    }
    const int row = narrow ? 1 : 0;
    const int column = narrow ? 0 : 1;
    search->setMaximumWidth(narrow ? QWIDGETSIZE_MAX : search->sizeHint().width());
    tools_layout->addWidget(search, 0, 0, 1, narrow ? 3 : 1);
    tools_layout->addWidget(profile_choice, row, column);
    tools_layout->addWidget(order_choice, row, column + 1);
    for (int i = 0; i < 6; ++i) {
        tools_layout->setColumnStretch(i, i == column + 2 ? 1 : 0);
    }
    tools_layout->addWidget(bring_in, 0, 3 + column);
    tools_layout->addWidget(back_up_all, row, narrow ? 3 : 5);
}

void SavesList::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    if (narrow != (width() < qRound(NarrowTools * PictureScale(window())))) {
        PlaceTools();
    }
}

void SavesList::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    if (!working) {
        ReadProfiles();
        Load();
    }
}

void SavesList::ReadProfiles() {
    const auto shown = profiles.empty() ? CurrentSaveOwner() : profiles[profile].owner;
    profiles.clear();
    for (const auto uuid : QtCommon::system->GetProfileManager().FindExistingProfileUUIDs()) {
        const auto owner = Files::OwnerOf(uuid.AsU128());
        profiles.push_back({owner, ProfileName(owner)});
    }
    if (profiles.empty()) {
        profiles.push_back({shown, tr("Profile")});
    }
    const auto found = std::ranges::find(profiles, shown, &Profile::owner);
    profile = found == profiles.end() ? 0 : static_cast<std::size_t>(found - profiles.begin());
    QStringList names;
    for (const auto& entry : profiles) {
        names << entry.name;
    }
    static_cast<ChoicePill*>(profile_choice)->SetChoices(names, static_cast<int>(profile));
}

void SavesList::Load() {
    const int now = ++request;
    const auto read = std::make_shared<std::vector<SaveState>>();
    const auto root = SaveRoot();
    const auto missing = std::make_shared<bool>(!Config::MissingSaveDirectory().empty());
    if (saves_of != profiles[profile].owner) {
        // The saves of another profile can't be opened or backed up meanwhile.
        saves_of = profiles[profile].owner;
        saves.clear();
        loaded = false;
    }
    if (!loaded) {
        Rebuild();
    }
    SaveManager::Instance()->Run(
        [read, missing, root, folders = SaveManager::Folders(), owner = profiles[profile].owner] {
            std::error_code ec;
            *missing = *missing || !fs::is_directory(root, ec);
            *read = ReadSaves(folders, root, owner);
        },
        [self = QPointer<SavesList>{this}, read, missing, now] {
            if (!self || now != self->request) {
                return;
            }
            self->saves = std::move(*read);
            self->folder_missing = *missing;
            self->loaded = true;
            self->Rebuild();
            emit self->Loaded();
        });
}

void SavesList::Rebuild() {
    const bool returned = loaded && isVisible() && !next_focus.isEmpty();
    const auto focused =
        returned ? std::exchange(next_focus, {}) : FocusKeyIn(body->parentWidget());
    Clear(body);
    scale = PictureScale(window());
    const auto px = [this](int size) { return qRound(size * scale); };
    const auto folders = SaveManager::Folders();
    std::error_code ec;
    if (folder_missing) {
        auto* const choose =
            MakeButton(tr("Choose the folder"), {}, PillButton::Kind::Control, 36, scale);
        connect(choose, &QAbstractButton::clicked, this, &SavesList::FoldersRequested);
        const auto missing = Config::MissingSaveDirectory();
        body->addWidget(MakeMessage(
            QStringLiteral("hard-drives"), Color::Warning(), tr("The save folder is gone"),
            tr("%1 can't be found. Is a drive unplugged?")
                .arg(missing.empty() ? PathText(SaveRoot())
                                     : QDir::toNativeSeparators(QString::fromStdString(missing))),
            scale, choose));
    } else if (!fs::is_directory(folders.backups, ec)) {
        auto* const choose =
            MakeButton(tr("Choose another folder"), {}, PillButton::Kind::Control, 36, scale);
        connect(choose, &QAbstractButton::clicked, this, &SavesList::FoldersRequested);
        body->addWidget(MakeMessage(
            QStringLiteral("hard-drives"), Color::Warning(), tr("The backup folder is gone"),
            tr("%1 can't be found. Is a drive unplugged? Until it is back, Lichii makes no "
               "backups.")
                .arg(PathText(folders.backups)),
            scale, choose));
    }
    if (!result.isEmpty()) {
        body->addWidget(MakeMessage(
            result_good ? QStringLiteral("shield-check") : QStringLiteral("warning-circle"),
            result_good ? Color::Success() : Color::Warning(), result, {}, scale));
    }
    const bool empty = loaded && saves.empty();
    search->setVisible(!empty);
    profile_choice->setVisible(!empty || profiles.size() > 1);
    order_choice->setVisible(!empty);
    back_up_all->setVisible(!empty);
    search->setEnabled(!saves.empty());
    order_choice->setEnabled(!saves.empty());
    bring_in->setEnabled(loaded && !folder_missing && !working);
    back_up_all->setEnabled(!saves.empty() && !working);
    if (empty) {
        body->addWidget(MakeEmpty());
        return;
    }

    struct Shown {
        const SaveState* state;
        SaveManager::Game game;
        s64 played;
    };
    auto* const manager = SaveManager::Instance();
    std::vector<Shown> shown;
    u64 total = 0;
    const auto words = search->text().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    for (const auto& state : saves) {
        auto game = manager->FindGame(state.save.key.title_id);
        if (std::ranges::all_of(words, [&game](const QString& word) {
                return game.name.contains(word, Qt::CaseInsensitive);
            })) {
            total += state.size;
            const s64 played = LastPlayed(state.save.key.title_id);
            shown.push_back({&state, std::move(game), played > 0 ? played : state.saved});
        }
    }
    std::ranges::stable_sort(shown, [this](const Shown& a, const Shown& b) {
        const auto backup = [](const Shown& entry) {
            return entry.state->latest ? entry.state->latest->created : 0;
        };
        switch (order) {
        case 1:
            return a.game.name.localeAwareCompare(b.game.name) < 0;
        case 2:
            return a.state->size > b.state->size;
        case 3:
            return backup(a) > backup(b);
        default:
            return a.played > b.played;
        }
    });

    auto* const group = MakeGroup();
    auto* const rows = RowsOf(group);
    if (!loaded || shown.empty()) {
        auto* const none = MakeText(loaded ? tr("No games found") : tr("Reading your saves…"),
                                    Spotlight::Font(px(14), 400), Color::TextSoft());
        none->setAlignment(Qt::AlignCenter);
        none->setFixedHeight(px(RowHeight));
        rows->addWidget(none);
    } else {
        rows->addWidget(new ListHeader(tr("%n game(s), %1", nullptr, static_cast<int>(shown.size()))
                                           .arg(SaveText::Size(total)),
                                       scale));
    }
    for (const auto& entry : shown) {
        const auto& key = entry.state->save.key;
        auto* const row =
            new SaveRow(*entry.state, entry.game, manager->IsPlaying(key.title_id), false, scale);
        const auto id = QStringLiteral("%1/%2")
                            .arg(key.title_id, 16, 16, QLatin1Char('0'))
                            .arg(QString::fromStdString(key.owner));
        row->setProperty("focusKey", id);
        connect(row, &QAbstractButton::clicked, this, [this, row, key, id, name = entry.game.name] {
            const bool keyboard = Spotlight::HasKeyboardFocus(row);
            next_focus = keyboard ? id : QString{};
            emit OpenRequested(key, name, keyboard);
        });
        rows->addWidget(row);
    }
    body->addWidget(group);
    RestoreFocus(this, focused);
}

QWidget* SavesList::MakeEmpty() {
    const auto px = [this](int size) { return qRound(size * scale); };
    auto* const area = Plain(new QWidget);
    auto* const middle = new QVBoxLayout(area);
    middle->setContentsMargins(0, px(90), 0, px(24));
    middle->setSpacing(0);
    auto* const tile = new Panel(Color::Fill(), Qt::transparent, px(20));
    tile->setFixedSize(px(76), px(76));
    auto* const tile_layout = new QVBoxLayout(tile);
    tile_layout->addWidget(MakeIcon(u"floppy-disk", px(36), Color::Accent()), 0, Qt::AlignCenter);
    middle->addWidget(tile, 0, Qt::AlignHCenter);
    middle->addSpacing(px(16));
    middle->addWidget(MakeText(tr("No saves yet"), Spotlight::DisplayFont(px(28)), Color::Text()),
                      0, Qt::AlignHCenter);
    middle->addSpacing(px(10));
    const auto centered = [&](const QString& text, int wide) {
        auto* const label = MakeText(text, Spotlight::Font(px(14), 400), Color::TextSoft(), true);
        label->setAlignment(Qt::AlignCenter);
        const int room = std::min(px(wide), std::max(width() - px(24), px(220)));
        label->setFixedSize(room, label->heightForWidth(room));
        return label;
    };
    middle->addWidget(centered(tr("Play a game and save in it. Its save shows up here, and Lichii "
                                  "keeps earlier versions for you."),
                               470),
                      0, Qt::AlignHCenter);
    middle->addSpacing(px(38));
    auto* const look = MakeButton(tr("Look for them"), {}, PillButton::Kind::Control, 36, scale);
    connect(look, &QAbstractButton::clicked, this, &SavesList::FoldersRequested);
    auto* const before = MakeMessage(
        QStringLiteral("info"), Color::Info(), tr("Did you have saves before?"),
        tr("They may be under another profile or in another folder. This is the list of %1, from "
           "the folder %2.")
            .arg(profiles[profile].name, PathText(SaveRoot())),
        scale, look);
    before->setMaximumWidth(px(600));
    auto* const line = new QHBoxLayout;
    line->addStretch(1);
    line->addWidget(before, 20);
    line->addStretch(1);
    middle->addLayout(line);
    return area;
}

void SavesList::BackUpAll() {
    struct Work {
        std::vector<Backups::Save> saves;
        int made = 0;
        int same = 0;
        int playing = 0;
        std::vector<std::pair<u64, Backups::Error>> failed;
    };
    const auto work = std::make_shared<Work>();
    for (const auto& state : saves) {
        if (state.exists) {
            work->saves.push_back(state.save);
        }
    }
    working = true;
    result.clear();
    back_up_all->setText(tr("Backing up…"));
    PlaceTools();
    Rebuild();
    const QPointer<SavesList> self{this};
    SaveManager::Instance()->Run(
        [work, self, folders = SaveManager::Folders(), keep = SaveManager::VersionsToKeep()] {
            for (const auto& save : work->saves) {
                const auto outcome = Backups::BackUpChanged(folders, save, keep);
                if (outcome.error.code == ErrorCode::GameRunning) {
                    ++work->playing;
                } else if (outcome.error) {
                    work->failed.emplace_back(save.key.title_id, outcome.error);
                } else if (outcome.version) {
                    ++work->made;
                } else {
                    ++work->same;
                }
            }
        },
        [self, work] {
            emit SaveManager::Instance() -> Changed();
            if (!self) {
                return;
            }
            QStringList parts;
            if (!work->failed.empty()) {
                const auto& [title, error] = work->failed.front();
                parts << tr("%n save(s) couldn't be backed up.", nullptr,
                            static_cast<int>(work->failed.size()));
                parts << QStringLiteral("%1: %2").arg(SaveManager::Instance()->FindGame(title).name,
                                                      SaveManager::Explain(error));
            }
            if (work->made > 0) {
                parts << tr("%n save(s) backed up.", nullptr, work->made);
            }
            if (work->same > 0) {
                parts << tr("%n already had a backup.", nullptr, work->same);
            }
            if (work->playing > 0) {
                parts << tr("The game you are playing is backed up when you stop.");
            }
            self->working = false;
            self->result = parts.join(QLatin1Char(' '));
            self->result_good = work->failed.empty();
            self->back_up_all->setText(tr("Back up all"));
            self->PlaceTools();
            self->Load();
        });
}

SavesList::~SavesList() {
    online.request_stop();
}

std::function<void()> SavesList::Begin(const QString& text, std::function<void()> done) {
    working = true;
    result.clear();
    bring_in->setText(text);
    PlaceTools();
    Rebuild();
    return [self = QPointer<SavesList>{this}, done = std::move(done)] {
        if (!self) {
            return;
        }
        self->working = false;
        self->bring_in->setText(tr("Bring a save in"));
        self->PlaceTools();
        self->Load();
        done();
    };
}

void SavesList::Work(const QString& text, std::function<void()> work, std::function<void()> done) {
    SaveManager::Instance()->Run(std::move(work), Begin(text, std::move(done)));
}

void SavesList::WorkOnline(const QString& text, std::function<void(std::stop_token)> work,
                           std::function<void()> done) {
    online = SaveSyncManager::Instance()->Do(std::move(work), Begin(text, std::move(done)));
}

void SavesList::BringIn() {
    const int picked =
        Ask(this, {.icon = QStringLiteral("download-simple"),
                   .tint = Color::Accent(),
                   .title = tr("Bring a save in"),
                   .text = tr("From a modified Switch, as a backup that JKSV or Checkpoint made. "
                              "Choose the SD card to see all of them, or one backup. If JKSV "
                              "uploads to your own server, Lichii can get them there."),
                   .safe = tr("Nothing changes until you have seen what gets replaced."),
                   .choices = {tr("SD card or folder"), tr("ZIP file"), tr("Server"),
                               tr("Cancel")},
                   .width = 480});
    if (picked == 2) {
        AskServer();
        return;
    }
    QString place;
    if (picked == 0) {
        place = QtCommon::FilePicker::GetExistingDirectory(
            this, tr("Choose the SD card or the folder of a backup"));
    } else if (picked == 1) {
        place = QtCommon::FilePicker::ChooseOpenFile(this, tr("Choose a backup"), {},
                                                     tr("ZIP files (*.zip)"));
    }
    if (place.isEmpty()) {
        return;
    }
    const auto found = std::make_shared<std::vector<Console::Found>>();
    Work(
        tr("Looking for saves…"),
        [found, path = Files::FromUtf8(place.toStdString())] { *found = Console::Find(path); },
        [this, found, place] {
            if (found->empty()) {
                if (Ask(this, {.icon = QStringLiteral("info"),
                               .tint = Color::Info(),
                               .title = tr("No saves there"),
                               .text = tr("%1 has no backups from JKSV or Checkpoint.")
                                           .arg(QDir::toNativeSeparators(place)),
                               .choices = {tr("Choose again"), tr("Cancel")}}) == 0) {
                    BringIn();
                }
                return;
            }
            if (found->size() == 1) {
                ReadIncoming(found->front());
                return;
            }
            std::vector<Choice> choices;
            for (const auto& backup : *found) {
                QStringList about{ToolName(backup.tool), SaveText::When(backup.saved)};
                if (backup.shared.value_or(false)) {
                    about << tr("Shared by all users");
                }
                about << QString::fromStdString(
                    Common::FS::PathToUTF8String(backup.path.filename()));
                about.removeAll(QString{});
                choices.push_back({GameName(backup), about.join(QStringLiteral(" · ")),
                                   backup.title_id
                                       ? SaveManager::Instance()->FindGame(*backup.title_id).icon
                                       : QPixmap{}});
            }
            const int index = Pick(this,
                                   {.title = tr("Which save do you want?"),
                                    .text = tr("%n backup(s), the newest first.", nullptr,
                                               static_cast<int>(found->size()))},
                                   choices);
            if (index >= 0) {
                ReadIncoming((*found)[static_cast<std::size_t>(index)]);
            }
        });
}

void SavesList::AskServer() {
    const auto& sync = SaveSyncManager::Instance()->Current();
    if (server.address.isEmpty() && sync.kind == Sync::PlaceKind::WebDav) {
        server.address = QString::fromStdString(sync.address);
        server.user = QString::fromStdString(sync.user);
    }
    if (SaveSyncPage::AskServer(
            this, tr("Where does JKSV upload to?"),
            tr("Use the address, the name and the password that JKSV has in webdav.json on the SD "
               "card. The folder after “basepath” belongs at the end of the address."),
            false, server)) {
        ChooseGameThere();
    }
}

void SavesList::ShowServerProblem(const Sync::RemoteError& error) {
    if (Ask(this, {.icon = QStringLiteral("warning-circle"),
                   .tint = Color::Warning(),
                   .title = tr("Lichii can't get the backups"),
                   .text = SaveSyncManager::Explain({.problem = error.problem,
                                                     .detail = error.detail}),
                   .safe = tr("None of your saves changed."),
                   .choices = {tr("Try again"), tr("Cancel")}}) == 0) {
        AskServer();
    }
}

void SavesList::ChooseGameThere() {
    struct Listed {
        Sync::RemoteError error;
        std::string root;
        std::vector<std::string> folders;
    };
    const auto listed = std::make_shared<Listed>();
    WorkOnline(
        tr("Looking for saves…"),
        [listed, login = server](std::stop_token stop) {
            const auto place = OpenServer(login);
            listed->error = place->ListFolders({}, listed->folders, stop);
            const auto jksv = std::ranges::find_if(listed->folders, [](const std::string& name) {
                return QString::fromStdString(name).compare(QLatin1String("JKSV"),
                                                            Qt::CaseInsensitive) == 0;
            });
            if (!listed->error && jksv != listed->folders.end()) {
                listed->root = *jksv + "/";
                listed->error = place->ListFolders(std::string{*jksv}, listed->folders, stop);
            }
        },
        [this, listed] {
            if (listed->error) {
                ShowServerProblem(listed->error);
                return;
            }
            std::erase(listed->folders, "_TRASH_");
            if (listed->folders.empty()) {
                ShowNothingThere();
                return;
            }
            auto* const manager = SaveManager::Instance();
            const auto library = manager->list_library ? manager->list_library()
                                                       : std::map<u64, SaveManager::Game>{};
            struct There {
                std::string folder;
                Choice choice;
                bool in_library = false;
            };
            std::vector<There> games;
            for (const auto& folder : listed->folders) {
                const auto game = std::ranges::find_if(library, [&folder](const auto& known) {
                    return Console::IsSameName(known.second.name.toStdString(), folder);
                });
                const bool known = game != library.end();
                games.push_back({folder,
                                 {known ? game->second.name : QString::fromStdString(folder),
                                  known ? game->second.console : tr("Not in your library"),
                                  known ? game->second.icon : QPixmap{}},
                                 known});
            }
            std::ranges::sort(games, [](const There& a, const There& b) {
                return a.in_library != b.in_library
                           ? a.in_library
                           : a.choice.name.localeAwareCompare(b.choice.name) < 0;
            });
            std::vector<Choice> choices;
            for (const auto& game : games) {
                choices.push_back(game.choice);
            }
            const int index = Pick(this,
                                   {.title = tr("Which game do you want the save of?"),
                                    .text = tr("%n game(s) on the server.", nullptr,
                                               static_cast<int>(games.size()))},
                                   choices);
            if (index >= 0) {
                const auto& game = games[static_cast<std::size_t>(index)];
                ChooseBackupThere(listed->root + game.folder, game.choice.name);
            }
        });
}

void SavesList::ShowNothingThere() {
    if (Ask(this, {.icon = QStringLiteral("info"),
                   .tint = Color::Info(),
                   .title = tr("No saves there"),
                   .text = tr("Lichii found no backups from JKSV in this folder on the server."),
                   .choices = {tr("Try again"), tr("Cancel")}}) == 0) {
        AskServer();
    }
}

void SavesList::ChooseBackupThere(const std::string& folder, const QString& game) {
    const auto files = std::make_shared<std::vector<Sync::RemoteFile>>();
    const auto error = std::make_shared<Sync::RemoteError>();
    WorkOnline(
        tr("Looking for saves…"),
        [=, login = server](std::stop_token stop) {
            *error = OpenServer(login)->List(folder, *files, stop);
        },
        [=, this] {
            if (*error) {
                ShowServerProblem(*error);
                return;
            }
            std::erase_if(*files, [](const Sync::RemoteFile& file) {
                return !QString::fromStdString(file.name)
                            .endsWith(QLatin1String(".zip"), Qt::CaseInsensitive);
            });
            if (files->empty()) {
                ShowNothingThere();
                return;
            }
            std::ranges::stable_sort(*files, std::greater{}, &Sync::RemoteFile::modified);
            std::size_t index = 0;
            if (files->size() > 1) {
                std::vector<Choice> choices;
                for (const auto& file : *files) {
                    QStringList about{file.modified
                                          ? tr("Uploaded %1").arg(SaveText::Within(file.modified))
                                          : QString{},
                                      SaveText::Size(file.size)};
                    about.removeAll(QString{});
                    choices.push_back({QString::fromStdString(file.name).chopped(4),
                                       about.join(QStringLiteral(" · ")),
                                       {}});
                }
                const int picked =
                    Pick(this,
                         {.title = tr("Which save do you want?"),
                          .text = tr("%n backup(s) of %1, the newest first.", nullptr,
                                     static_cast<int>(files->size()))
                                      .arg(game)},
                         choices);
                if (picked < 0) {
                    return;
                }
                index = static_cast<std::size_t>(picked);
            }
            const auto& file = (*files)[index];
            GetBackup(folder + "/" + file.name, file.modified);
        });
}

void SavesList::GetBackup(const std::string& path, s64 saved) {
    received = std::make_shared<QTemporaryDir>();
    const auto parts = QString::fromStdString(path).split(QLatin1Char('/'));
    const auto game = parts[parts.size() - 2];
    // Names on the server can have characters that a file here can't.
    static const QRegularExpression Unusable(QStringLiteral("[<>:\"/\\\\|?*\\x00-\\x1f]"));
    auto name = parts.last();
    name.replace(Unusable, QStringLiteral("_"));
    const auto received_file = received->filePath(name);
    const auto file = Files::FromUtf8(received_file.toStdString());
    const auto error = std::make_shared<Sync::RemoteError>();
    const auto found = std::make_shared<Console::Found>();
    WorkOnline(
        tr("Getting the backup…"),
        [=, login = server, holder = received](std::stop_token stop) {
            *error = OpenServer(login)->Get(path, file, stop);
            if (*error) {
                return;
            }
            if (QFile copy(received_file); saved && copy.open(QIODevice::ReadWrite)) {
                copy.setFileTime(QDateTime::fromMSecsSinceEpoch(saved),
                                 QFileDevice::FileModificationTime);
            }
            *found = Console::Find(file).front();
            found->tool = Console::Tool::Jksv;
            found->game_folder = game.toStdString();
            if (!found->title_id) {
                found->title_id = Console::ParseTitle(found->game_folder);
            }
        },
        [=, this] {
            if (*error) {
                ShowServerProblem(*error);
                return;
            }
            ReadIncoming(*found);
        });
}

void SavesList::ReadIncoming(const Console::Found& found) {
    const auto backup = std::make_shared<Console::Backup>();
    const auto error = std::make_shared<Backups::Error>();
    Work(
        tr("Reading the backup…"), [=] { *error = Console::Read(found, *backup); },
        [this, backup, error] {
            if (!*error) {
                ChooseGame(backup);
            } else if (Ask(this, {.icon = QStringLiteral("warning-circle"),
                                  .tint = Color::Warning(),
                                  .title = tr("Lichii can't use this backup"),
                                  .text = error->code == ErrorCode::Damaged
                                              ? tr("It is damaged or has a password. Copy it from "
                                                   "the card again, or choose another backup.")
                                              : SaveManager::Explain(*error),
                                  .safe = tr("None of your saves changed."),
                                  .choices = {tr("Choose again"), tr("Cancel")}}) == 0) {
                BringIn();
            }
        });
}

void SavesList::ChooseGame(const Incoming& backup) {
    const auto& from = backup->from;
    auto title_id = from.title_id;
    if (!title_id) {
        auto* const manager = SaveManager::Instance();
        auto games =
            manager->list_library ? manager->list_library() : std::map<u64, SaveManager::Game>{};
        for (const auto& state : saves) {
            const u64 known = state.save.key.title_id;
            if (std::ranges::none_of(games, [known](const auto& game) {
                    return Files::BaseTitle(game.first) == Files::BaseTitle(known);
                })) {
                games.emplace(known, manager->FindGame(known));
            }
        }
        std::erase_if(games, [](const auto& game) { return !Files::IsGame(game.first); });
        if (games.empty()) {
            Ask(this, {.icon = QStringLiteral("info"),
                       .tint = Color::Info(),
                       .title = tr("Add the game first"),
                       .text = tr("This backup doesn't say which game it is from, and your library "
                                  "has no games to choose from."),
                       .choices = {tr("OK")}});
            return;
        }
        const auto is_named = [&from](const auto& game) {
            return Console::IsSameName(game.second.name.toStdString(), from.game_folder);
        };
        std::vector<std::pair<u64, SaveManager::Game>> sorted(games.begin(), games.end());
        std::ranges::sort(sorted, [&](const auto& a, const auto& b) {
            return is_named(a) != is_named(b) ? is_named(a)
                                              : a.second.name.localeAwareCompare(b.second.name) < 0;
        });
        std::vector<Choice> choices;
        for (const auto& game : sorted) {
            choices.push_back(
                {game.second.name,
                 is_named(game)
                     ? tr("%1 · Has the name of the folder on the card").arg(game.second.console)
                     : game.second.console,
                 game.second.icon});
        }
        const int index =
            Pick(this,
                 {.title = tr("Which game is this save from?"),
                  .text = tr("“%1” doesn't say. With the wrong game, the save doesn't work.")
                              .arg(QString::fromStdString(
                                  Common::FS::PathToUTF8String(from.path.filename())))},
                 choices);
        if (index < 0) {
            return;
        }
        title_id = sorted[static_cast<std::size_t>(index)].first;
    }
    auto shared = from.shared;
    if (!shared) {
        const int picked =
            Ask(this, {.icon = QStringLiteral("question"),
                       .tint = Color::Info(),
                       .title = tr("Was this the save of one user?"),
                       .text = tr("The backup doesn't say. Most games have a save for each user. "
                                  "JKSV shows the ones that all users share under Device."),
                       .choices = {tr("One user"), tr("All users"), tr("Cancel")}});
        if (picked != 0 && picked != 1) {
            return;
        }
        shared = picked == 1;
    }
    ChooseProfile(backup, *title_id, *shared);
}

void SavesList::ChooseProfile(const Incoming& backup, u64 title_id, bool shared) {
    std::vector<Profile> owners = profiles;
    if (shared) {
        owners = {{std::string(32, '0'), {}}};
    }
    std::set<u64> library;
    if (const auto& list = SaveManager::Instance()->list_library) {
        for (const auto& [id, game] : list()) {
            library.insert(id);
        }
    }
    const auto states = std::make_shared<std::vector<SaveState>>();
    Work(
        tr("Reading your saves…"),
        [=, root = SaveRoot(), folders = SaveManager::Folders()] {
            for (const auto& owner : owners) {
                const auto key = FindSaveOf(root, title_id, owner.owner, library);
                const auto path = Files::FindSave(root, key);
                std::error_code ec;
                states->push_back(ReadState(folders, {key, path}, fs::exists(path, ec)));
            }
        },
        [this, backup, owners, states] {
            int index = 0;
            if (states->size() > 1) {
                std::vector<Choice> choices;
                for (std::size_t i = 0; i < states->size(); ++i) {
                    const auto& state = (*states)[i];
                    choices.push_back(
                        {owners[i].name,
                         state.exists ? tr("Has a save from %1").arg(SaveText::Within(state.saved))
                                      : tr("No save yet"),
                         {}});
                }
                index = Pick(this,
                             {.title = tr("Which profile gets the save?"),
                              .text = tr("The other profiles keep their own.")},
                             choices);
            }
            if (index >= 0) {
                Confirm(backup, (*states)[static_cast<std::size_t>(index)]);
            }
        });
}

void SavesList::Confirm(const Incoming& backup, const SaveState& now) {
    const auto& key = now.save.key;
    const auto game = SaveManager::Instance()->FindGame(key.title_id);
    const auto tool = ToolName(backup->from.tool);
    // Without an id in the backup, the player chose the game.
    QStringList about{game.in_library || !backup->from.title_id ? game.name
                                                                : GameName(backup->from),
                      key.IsShared() ? tr("Shared by all profiles") : ProfileName(key.owner)};
    about.removeAll(QString{});
    QStringList note;
    if (!game.in_library) {
        note << tr("This game isn't in your library. The save waits until you add it.");
    }
    if (IsSwitch2(key.title_id)) {
        note << tr("Moving Switch 2 saves is experimental. The game may not accept it.");
    }
    note << (now.exists
                 ? tr("Lichii can't look inside a save, so it can't say how far you were. If this "
                      "is the wrong one, restore the backup it makes now.")
                 : tr("Lichii can't look inside a save, so it can't say how far you were."));
    const Side next{.title = tr("Comes in"),
                    .time = backup->from.saved,
                    .size = backup->tree.size,
                    .files = static_cast<u32>(backup->tree.files.size()),
                    .icon = QStringLiteral("download-simple"),
                    .tint = Color::Text(),
                    .note = now.exists       ? Difference(backup->from.saved, now.saved)
                            : tool.isEmpty() ? tr("From a folder or ZIP")
                                             : tr("Made by %1").arg(tool)};
    if (Ask(this,
            {.icon = QStringLiteral("download-simple"),
             .tint = Color::Accent(),
             .picture = game.icon,
             .title = now.exists ? tr("Replace this save?") : tr("Bring this save in?"),
             .text = about.join(QStringLiteral(" · ")),
             .choices = {now.exists ? tr("Replace my save") : tr("Bring it in"), tr("Cancel")},
             .content = MakeComparison(
                 window(), now.exists ? std::optional{WhatIsThereNow(now)} : std::nullopt, next),
             .note = note.join(QLatin1Char(' ')),
             .width = 640}) == 0) {
        Replace(backup, now);
    }
}

void SavesList::Replace(const Incoming& backup, const SaveState& now) {
    const auto outcome = std::make_shared<Backups::Outcome>();
    Work(
        tr("Bringing it in…"),
        [=, holder = received, folders = SaveManager::Folders(),
         keep = SaveManager::VersionsToKeep()] {
            *outcome = Console::Import(folders, now.save, *backup, keep);
            // Also when the page is closed by then.
            QMetaObject::invokeMethod(SaveManager::Instance(), &SaveManager::Changed,
                                      Qt::QueuedConnection);
        },
        [this, backup, now, outcome] {
            const auto& error = outcome->error;
            if (error) {
                const bool folder =
                    error.code == ErrorCode::NoRoom || error.code == ErrorCode::BackupFolderMissing;
                const int picked =
                    Ask(this, {.icon = QStringLiteral("warning-circle"),
                               .tint = Color::Warning(),
                               .title = tr("That didn't work"),
                               .text = SaveManager::Explain(error),
                               .safe = error.code == ErrorCode::Unfinished
                                           ? tr("Nothing is lost. Lichii tries again at the next "
                                                "start.")
                                           : tr("Your save wasn't touched."),
                               .choices = {folder ? tr("Choose another folder") : tr("Try again"),
                                           tr("Cancel")}});
                if (picked == 0 && folder) {
                    emit FoldersRequested();
                } else if (picked == 0) {
                    Replace(backup, now);
                }
                return;
            }
            const auto name = SaveManager::Instance()->FindGame(now.save.key.title_id).name;
            QString text = tr("Start the game and look at your progress.");
            QStringList choices{tr("Done")};
            if (outcome->version) {
                text +=
                    QLatin1Char(' ') +
                    tr("The save you had is in its list as “%1”.").arg(KindName(*outcome->version));
                choices << tr("Show the list");
            }
            if (Ask(this, {.icon = QStringLiteral("check-circle"),
                           .tint = Color::Success(),
                           .title = tr("The save is in Lichii"),
                           .text = text,
                           .choices = choices}) == 1) {
                emit OpenRequested(now.save.key, name, false);
            }
        });
}

SaveDetails::SaveDetails(Backups::SaveKey key_, QString name_, QWidget* parent)
    : QWidget(parent), key{std::move(key_)}, name{std::move(name_)} {
    Plain(this);
    column = new QVBoxLayout(this);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(16);
    connect(SaveManager::Instance(), &SaveManager::Changed, this, [this] {
        if (isVisible() && progress.isEmpty()) {
            Load();
        }
    });
}

void SaveDetails::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    if (progress.isEmpty()) {
        Load();
    }
}

void SaveDetails::FocusWhenLoaded() {
    next_focus = QStringLiteral("backup");
}

void SaveDetails::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    if (loaded && narrow != (width() < qRound(NarrowRow * PictureScale(window())))) {
        // The widgets of this page can't go while Qt lays them out.
        QMetaObject::invokeMethod(this, &SaveDetails::Rebuild, Qt::QueuedConnection);
    }
}

bool SaveDetails::CanChange() const {
    return loaded && progress.isEmpty() && !SaveManager::Instance()->IsPlaying(key.title_id);
}

void SaveDetails::Load() {
    struct Read {
        SaveState state;
        std::vector<Version> versions;
        std::string contents;
    };
    const int now = ++request;
    const auto read = std::make_shared<Read>();
    if (!loaded) {
        Rebuild();
    }
    SaveManager::Instance()->Run(
        [read, key = key, root = SaveRoot(), folders = SaveManager::Folders()] {
            const auto path = Files::FindSave(root, key);
            std::error_code ec;
            read->state = ReadState(folders, {key, path}, fs::exists(path, ec));
            read->versions = Backups::List(folders, key);
            if (read->state.exists && !read->state.error && !read->versions.empty()) {
                void(Backups::ReadContents(folders, read->state.save, read->contents));
            }
        },
        [self = QPointer<SaveDetails>{this}, read, now] {
            if (!self || now != self->request) {
                return;
            }
            self->state = std::move(read->state);
            self->versions = std::move(read->versions);
            self->contents = std::move(read->contents);
            for (auto& version : self->versions) {
                version.damaged |= self->damaged.contains(version.id);
            }
            if (self->state.latest && self->damaged.contains(self->state.latest->id)) {
                const auto good = std::ranges::find(self->versions, false, &Version::damaged);
                self->state.latest =
                    good == self->versions.end() ? std::nullopt : std::optional{*good};
                self->state.backed_up = false;
            }
            self->loaded = true;
            self->Rebuild();
        });
}

void SaveDetails::Rebuild() {
    const auto focused =
        loaded && !next_focus.isEmpty() ? std::exchange(next_focus, {}) : FocusKeyIn(this);
    Clear(column);
    scale = PictureScale(window());
    narrow = width() < qRound(NarrowRow * scale);
    const auto px = [this](int size) { return qRound(size * scale); };
    column->addWidget(MakeCurrent());
    if (!loaded) {
        return;
    }
    if (SaveManager::Instance()->IsPlaying(key.title_id)) {
        column->addWidget(MakeMessage(
            QStringLiteral("game-controller"), Color::Info(), tr("%1 is running").arg(name),
            tr("Its save can change at any moment. Backing up, restoring and deleting wait until "
               "you stop. Lichii then makes a backup by itself."),
            scale));
    }
    if (state.error) {
        column->addWidget(MakeMessage(QStringLiteral("warning-circle"), Color::Warning(),
                                      tr("The save can't be read"),
                                      SaveManager::Explain(state.error), scale));
    }

    auto* const change = MakeButton(tr("Change"), {}, PillButton::Kind::Control, 30, scale);
    change->setProperty("focusKey", QStringLiteral("limit"));
    change->setToolTip(tr("Change how backups are made"));
    connect(change, &QAbstractButton::clicked, this, &SaveDetails::FoldersRequested);
    column->addWidget(
        MakeHeading(tr("Earlier versions"),
                    UISettings::values.save_backups.GetValue()
                        ? tr("The last %n are kept, and the ones you pin", nullptr,
                             static_cast<int>(SaveManager::VersionsToKeep()))
                        : tr("Lichii makes none by itself, because that is turned off"),
                    change, scale));
    auto* const group = MakeGroup();
    auto* const rows = RowsOf(group);
    if (versions.empty()) {
        auto* const none = MakeText(state.exists ? tr("There is no backup of this save yet.")
                                                 : tr("There are none yet."),
                                    Spotlight::Font(px(14), 400), Color::TextSoft(), true);
        none->setContentsMargins(px(20), px(20), px(20), px(20));
        rows->addWidget(none);
    }
    const std::size_t shown =
        expanded || versions.size() <= FirstVersions + 1 ? versions.size() : FirstVersions;
    for (std::size_t i = 0; i < shown; ++i) {
        rows->addWidget(MakeVersion(versions[i], i == 0));
    }
    if (shown < versions.size()) {
        auto* const more = MakeButton(tr("Show all %1").arg(versions.size()), {},
                                      PillButton::Kind::Control, 32, scale);
        more->setProperty("focusKey", QStringLiteral("more"));
        connect(more, &QAbstractButton::clicked, this, [this] {
            expanded = true;
            Rebuild();
        });
        auto* const line = Plain(new QWidget);
        auto* const layout = new QHBoxLayout(line);
        layout->setContentsMargins(0, px(12), 0, px(12));
        layout->addWidget(more, 0, Qt::AlignCenter);
        rows->addWidget(line);
    }
    column->addWidget(group);
    if (state.exists && !state.error) {
        column->addWidget(MakeCopy());
        column->addWidget(MakeDelete());
    }
    RestoreFocus(this, focused);
}

QWidget* SaveDetails::MakeCurrent() {
    const auto px = [this](int size) { return qRound(size * scale); };
    auto* const manager = SaveManager::Instance();
    auto* const card =
        new Panel(Color::FillFaint(), Color::StrokeSubtle(), Spotlight::Radius::Card);
    auto* const layout = new QVBoxLayout(card);
    layout->setContentsMargins(px(20), px(20), px(20), px(20));
    layout->setSpacing(px(16));

    auto* const top = new QHBoxLayout;
    top->setSpacing(px(18));
    auto* const picture = new QLabel;
    picture->setFixedSize(px(72), px(72));
    picture->setPixmap(Spotlight::SettingsPage::WholeIcon(manager->FindGame(key.title_id).icon,
                                                          px(72), devicePixelRatioF()));
    top->addWidget(picture, 0, Qt::AlignVCenter);
    auto* const words = new QVBoxLayout;
    words->setSpacing(px(3));
    words->addWidget(MakeText(name, Spotlight::Font(px(13), 500), Color::TextSoft(), true));
    words->addWidget(MakeText(
        !loaded || state.exists ? key.IsShared() ? tr("The save of all profiles") : tr("Your save")
                                : tr("No save now"),
        Spotlight::DisplayFont(px(20)), Color::Text(), true));
    QStringList about;
    if (!loaded) {
        about << tr("Reading the save…");
    } else if (state.exists) {
        about << tr("Saved %1").arg(SaveText::Within(state.saved))
              << SizeAndFiles(state.size, state.files);
    } else {
        about << (!state.latest
                      ? tr("The game makes one when you play and save.")
                      : tr("Restore an earlier version, or start the game from the beginning."));
    }
    if (const auto owner = ProfileName(key.owner); loaded && state.exists && !owner.isEmpty()) {
        about << owner;
    }
    words->addWidget(MakeText(about.join(QStringLiteral(" · ")), Spotlight::Font(px(13), 400),
                              Color::TextSoft(), true));
    top->addLayout(words, 1);

    auto* const actions = new QHBoxLayout;
    actions->setSpacing(px(10));
    if (state.exists || (loaded && open_new_folder)) {
        auto* const open = MakeButton(tr("Open folder"), QStringLiteral("folder-open"),
                                      PillButton::Kind::Control, 36, scale);
        open->setProperty("focusKey", QStringLiteral("open"));
        connect(open, &QAbstractButton::clicked, this, &SaveDetails::OpenFolder);
        actions->addWidget(open);
    }
    if (state.exists) {
        auto* const back_up =
            MakeButton(progress.isEmpty() ? tr("Back up now") : progress,
                       QStringLiteral("floppy-disk"), PillButton::Kind::Accent, 36, scale);
        back_up->setProperty("focusKey", QStringLiteral("backup"));
        back_up->setEnabled(CanChange() && !state.error);
        connect(back_up, &QAbstractButton::clicked, this, &SaveDetails::BackUp);
        actions->addWidget(back_up);
    }
    if (narrow) {
        layout->addLayout(top);
        actions->addStretch();
        layout->addLayout(actions);
    } else {
        top->addLayout(actions);
        layout->addLayout(top);
    }

    if (!loaded || (!state.exists && !state.latest)) {
        return card;
    }
    auto* const facts = new QHBoxLayout;
    facts->setSpacing(px(24));
    const auto fact = [&](const QString& icon, const QColor& tint, const QColor& ink,
                          const QString& title, const QString& text) {
        auto* const line = new QHBoxLayout;
        line->setSpacing(px(10));
        line->addWidget(MakeIcon(icon, px(17), tint), 0, Qt::AlignTop);
        auto* const lines = new QVBoxLayout;
        lines->setSpacing(px(2));
        lines->addWidget(MakeText(title, Spotlight::Font(px(14), 600), ink, true));
        lines->addWidget(MakeText(text, Spotlight::Font(px(13), 400), Color::TextSoft(), true));
        line->addLayout(lines, 1);
        facts->addLayout(line, 1);
    };
    const bool same = std::ranges::any_of(versions, [this](const Version& version) {
        return !version.damaged && !contents.empty() && version.contents == contents;
    });
    if (!state.latest) {
        fact(QStringLiteral("warning-circle"), Color::Warning(), Color::Warning(),
             versions.empty() ? tr("Not backed up yet") : tr("The backups are damaged"),
             tr("Make a backup to be able to go back"));
    } else if (same || !state.exists) {
        fact(QStringLiteral("check-circle"), Color::Success(), Color::Success(),
             tr("Backed up on this PC"), SaveText::When(state.latest->created));
    } else {
        fact(QStringLiteral("clock"), Color::Warning(), Color::Warning(),
             tr("Changed since the last backup"), SaveText::When(state.latest->created));
    }
    if (const s64 played = LastPlayed(key.title_id); played > 0) {
        fact(QStringLiteral("play"), Color::TextSoft(), Color::Text(), tr("Last played"),
             SaveText::When(played));
    }
    layout->addLayout(facts);
    return card;
}

QWidget* SaveDetails::MakeVersion(const Version& version, bool first) {
    const auto px = [this](int size) { return qRound(size * scale); };
    const bool same = !version.damaged && !contents.empty() && version.contents == contents;
    const auto id = QString::fromStdString(version.id);
    auto* const row = new DividedRow(!first);
    auto* const layout = new QHBoxLayout(row);
    layout->setContentsMargins(px(18), px(9), px(14), px(9));
    layout->setSpacing(px(14));
    const auto [icon, tint] = [&]() -> std::pair<QString, QColor> {
        if (version.damaged) {
            return {QStringLiteral("warning-circle"), Color::Destructive()};
        }
        if (version.pinned) {
            return {QStringLiteral("push-pin"), Color::Warning()};
        }
        if (same) {
            return {QStringLiteral("check-circle"), Color::Success()};
        }
        switch (version.kind) {
        case Kind::BeforePlay:
        case Kind::AfterPlay:
            return {QStringLiteral("play"), Color::TextSoft()};
        case Kind::BeforeRestore:
            return {QStringLiteral("arrow-counter-clockwise"), Color::TextSoft()};
        case Kind::BeforeDelete:
            return {QStringLiteral("trash"), Color::TextSoft()};
        case Kind::Synced:
            return {QStringLiteral("arrow-clockwise"), Color::TextSoft()};
        case Kind::Manual:
            break;
        }
        return {QStringLiteral("floppy-disk"), Color::TextSoft()};
    }();
    layout->addWidget(MakeIcon(icon, px(17), tint));

    auto* const words = new QVBoxLayout;
    words->setSpacing(px(2));
    const auto title = KindName(version);
    words->addWidget(MakeText(title, Spotlight::Font(px(15), 500), Color::Text(), true));
    QStringList about;
    if (version.damaged) {
        about << tr("This backup is damaged");
    } else if (version.kind == Kind::Manual) {
        about << tr("You made this");
    } else if (!version.name.empty()) {
        auto plain = version;
        plain.name.clear();
        about << KindName(plain);
    }
    const auto when = SaveText::When(version.created);
    about << when;
    const auto kept = tr("Kept until you delete it");
    const auto now = tr("Same as your save");
    if (narrow) {
        if (same) {
            about << now;
        }
        if (!version.damaged) {
            about << SaveText::Size(version.size);
        }
    }
    words->addWidget(MakeText(about.join(QStringLiteral(" · ")), Spotlight::Font(px(13), 400),
                              Color::TextSoft(), true));
    layout->addLayout(words, 1);

    if (!narrow) {
        if (version.pinned) {
            auto* const badge =
                new Panel(Color::WithAlpha(Color::Warning(), 0x1f), Qt::transparent, px(13));
            badge->setFixedHeight(px(26));
            auto* const line = new QHBoxLayout(badge);
            line->setContentsMargins(px(11), 0, px(11), 0);
            line->addWidget(MakeText(kept, Spotlight::Font(px(12), 600), Color::Warning()));
            layout->addWidget(badge);
        }
        if (same) {
            layout->addWidget(MakeText(now, Spotlight::Font(px(13), 400), Color::TextSoft()));
        }
        auto* const size = MakeText(version.damaged ? QString{} : SaveText::Size(version.size),
                                    Spotlight::Font(px(13), 400), Color::TextSoft());
        size->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        size->setMinimumWidth(px(74));
        layout->addWidget(size);
    }
    auto* const restore = MakeButton(tr("Restore"), {}, PillButton::Kind::Control, 32, scale);
    restore->setAccessibleName(tr("Restore %1, %2").arg(title, when));
    restore->setProperty("focusKey", QString(QStringLiteral("restore ") + id));
    restore->setEnabled(CanChange());
    if (same || version.damaged) {
        QSizePolicy policy = restore->sizePolicy();
        policy.setRetainSizeWhenHidden(!narrow);
        restore->setSizePolicy(policy);
        restore->hide();
    }
    connect(restore, &QAbstractButton::clicked, this, [this, version] { Restore(version); });
    layout->addWidget(restore);
    auto* const menu = new Spotlight::CircleButton(QStringLiteral("dots-three"), px(32));
    menu->setAccessibleName(tr("More for %1, %2").arg(title, when));
    menu->setProperty("focusKey", QString(QStringLiteral("menu ") + id));
    menu->setEnabled(progress.isEmpty());
    connect(menu, &QAbstractButton::clicked, this,
            [this, version, menu] { ShowMenu(version, menu); });
    layout->addWidget(menu);
    return row;
}

QWidget* SaveDetails::MakeCopy() {
    auto* const copy = MakeButton(tr("Copy"), {}, PillButton::Kind::Control, 32, scale);
    copy->setAccessibleName(tr("Copy to a modified Switch"));
    copy->setProperty("focusKey", QStringLiteral("copy"));
    copy->setEnabled(CanChange());
    connect(copy, &QAbstractButton::clicked, this, &SaveDetails::CopyToSwitch);
    return MakeAction(QStringLiteral("export"), Color::TextSoft(), tr("Copy to a modified Switch"),
                      IsSwitch2(key.title_id)
                          ? tr("Makes a ZIP that JKSV can restore. Experimental for Switch 2.")
                          : tr("Makes a ZIP that JKSV can restore"),
                      copy, scale);
}

QWidget* SaveDetails::MakeDelete() {
    auto* const remove = MakeButton(tr("Delete"), {}, PillButton::Kind::Control, 32, scale);
    remove->SetForegroundColor(Color::DestructiveText());
    remove->setAccessibleName(tr("Delete this save"));
    remove->setProperty("focusKey", QStringLiteral("delete"));
    remove->setEnabled(CanChange());
    connect(remove, &QAbstractButton::clicked, this, &SaveDetails::DeleteSave);
    return MakeAction(QStringLiteral("trash"), Color::Destructive(), tr("Delete this save"),
                      tr("Lichii makes a backup first"), remove, scale);
}

void SaveDetails::ShowMenu(const Version version, QWidget* button) {
    enum class Pick { None, Rename, Pin, Remove };
    // The rows can be made again while the menu is open, so it must not belong to one of them, and
    // it is gone before anything else opens.
    const auto pick = [&] {
        Spotlight::Menu menu(window());
        const auto add = [&menu](QStringView icon, const QString& text, Pick value) {
            menu.addAction(Spotlight::Icon(icon, Color::MenuInk(), 16), text)
                ->setData(static_cast<int>(value));
        };
        if (!version.damaged) {
            add(u"pencil-simple", version.name.empty() ? tr("Give it a name") : tr("Rename"),
                Pick::Rename);
            add(u"push-pin",
                version.pinned ? tr("Don't keep it for good") : tr("Keep until I delete it"),
                Pick::Pin);
            menu.addSeparator();
        }
        add(u"trash", tr("Delete this backup"), Pick::Remove);
        const auto* const picked = menu.exec(button->mapToGlobal(
            QPoint(button->width() - menu.sizeHint().width(), button->height() + 5)));
        return picked ? static_cast<Pick>(picked->data().toInt()) : Pick::None;
    }();
    switch (pick) {
    case Pick::None:
        break;
    case Pick::Rename:
        Rename(version);
        break;
    case Pick::Pin:
        SetPinned(version, !version.pinned);
        break;
    case Pick::Remove:
        DeleteVersion(version);
        break;
    }
}

void SaveDetails::OpenFolder() {
    if (state.exists) {
        OpenInFiles(state.save.path);
    } else if (open_new_folder) {
        open_new_folder();
    }
}

void SaveDetails::Change(const QString& text, std::function<Outcome()> work,
                         std::function<void(const Outcome&)> done) {
    if (!progress.isEmpty()) {
        return;
    }
    progress = text;
    Rebuild();
    const auto outcome = std::make_shared<Outcome>();
    SaveManager::Instance()->Run([outcome, work] { *outcome = work(); },
                                 [self = QPointer<SaveDetails>{this}, outcome, text, work, done] {
                                     if (self) {
                                         self->progress.clear();
                                     }
                                     emit SaveManager::Instance() -> Changed();
                                     if (!self) {
                                         return;
                                     }
                                     if (!self->isVisible()) {
                                         self->loaded = false;
                                     }
                                     if (outcome->error) {
                                         self->ShowProblem(outcome->error,
                                                           [self, text, work, done] {
                                                               if (self) {
                                                                   self->Change(text, work, done);
                                                               }
                                                           });
                                     } else if (done) {
                                         done(*outcome);
                                     }
                                 });
}

void SaveDetails::BackUp() {
    QString label;
    if (Ask(this, {.title = tr("Name this backup"),
                   .text = tr("Optional. Backups you make yourself stay until you delete them."),
                   .choices = {tr("Back up"), tr("Cancel")},
                   .field = &label,
                   .width = 400}) != 0) {
        return;
    }
    Change(tr("Backing up…"),
           [folders = SaveManager::Folders(), save = state.save, text = label.toStdString()] {
               return Backups::BackUp(folders, save, text);
           },
           {});
}

void SaveDetails::Restore(const Version& version) {
    auto* const compare = MakeComparison(
        window(), state.exists ? std::optional{WhatIsThereNow(state)} : std::nullopt,
        {.title = tr("Goes back to"),
         .time = version.saved,
         .size = version.size,
         .files = version.files,
         .icon = QStringLiteral("clock"),
         .tint = Color::Text(),
         .note = state.exists ? Difference(version.saved, state.saved) : KindName(version)});
    QString text = tr("Lichii can't look inside a save, so it can't say how far you were.");
    if (state.exists) {
        text += QLatin1Char(' ') + tr("If this is the wrong one, restore the backup it makes now.");
    }
    const auto owner = ProfileName(key.owner);
    if (Ask(this, {.picture = SaveManager::Instance()->FindGame(key.title_id).icon,
                   .title = tr("Go back to this version?"),
                   .text = owner.isEmpty() ? name : QStringLiteral("%1 · %2").arg(name, owner),
                   .choices = {tr("Restore this version"), tr("Cancel")},
                   .content = compare,
                   .note = text,
                   .width = 640}) == 0) {
        RestoreNow(version, false);
    }
}

void SaveDetails::RestoreNow(const Version& version, bool undo) {
    Change(
        undo ? tr("Undoing…") : tr("Restoring…"),
        [folders = SaveManager::Folders(), save = state.save, id = version.id,
         keep = SaveManager::VersionsToKeep()] {
            return Backups::Restore(folders, save, id, keep);
        },
        [this, version, undo](const Outcome& outcome) {
            if (undo) {
                return;
            }
            // The game starts with the current profile, which must be the one of this save.
            const bool can_play = (key.IsShared() || key.owner == CurrentSaveOwner()) &&
                                  SaveManager::Instance()->FindGame(key.title_id).in_library &&
                                  !SaveManager::Instance()->IsPlaying();
            QStringList choices{can_play ? tr("Play") : tr("Done")};
            QString text;
            if (outcome.version) {
                choices << tr("Undo");
                text =
                    tr("The one from %1 is in the list as “%2”.")
                        .arg(SaveText::Within(outcome.version->saved), KindName(*outcome.version));
            }
            if (can_play) {
                choices << tr("Close");
            }
            const int picked =
                Ask(this,
                    {.icon = QStringLiteral("check-circle"),
                     .tint = Color::Success(),
                     .title = tr("Your save from %1 is back").arg(SaveText::Within(version.saved)),
                     .text = text,
                     .choices = choices});
            if (picked >= 0 && choices[picked] == tr("Undo")) {
                RestoreNow(*outcome.version, true);
            } else if (picked == 0 && can_play) {
                emit PlayRequested(key.title_id);
            }
        });
}

void SaveDetails::DeleteSave() {
    if (Ask(this, {.title = tr("Delete this save?"),
                   .text = tr("The game starts from the beginning."),
                   .safe = tr("Lichii makes a backup first. It stays on this PC, so you can go "
                              "back."),
                   .choices = {tr("Delete save"), tr("Keep it")},
                   .destructive = true,
                   .width = 420}) != 0) {
        return;
    }
    Change(tr("Deleting…"),
           [folders = SaveManager::Folders(), save = state.save,
            keep = SaveManager::VersionsToKeep()] { return Backups::Delete(folders, save, keep); },
           {});
}

void SaveDetails::CopyToSwitch() {
    if (Ask(this,
            {.icon = QStringLiteral("export"),
             .tint = Color::Accent(),
             .title = tr("Copy to a modified Switch"),
             .text = tr("Lichii makes a ZIP that JKSV can restore. Choose the SD card, and it "
                        "goes where JKSV looks for it. Any other folder works too."),
             .safe = tr("Your save in Lichii stays as it is."),
             .choices = {tr("Choose the SD card or a folder"), tr("Cancel")},
             .note = IsSwitch2(key.title_id)
                         ? tr("A Switch 2 that isn't modified can't load it. Moving Switch 2 "
                              "saves is experimental and may not work.")
                         : tr("A Switch that isn't modified can't load it."),
             .width = 480}) == 0) {
        ChooseCopyFolder();
    }
}

void SaveDetails::ChooseCopyFolder() {
    const auto place = QtCommon::FilePicker::GetExistingDirectory(
        this, tr("Choose the SD card or a folder for the ZIP"));
    if (place.isEmpty()) {
        return;
    }
    struct Copy {
        Console::Target target;
        Console::Exported made;
        Backups::Error error;
    };
    const auto copy = std::make_shared<Copy>();
    const auto date = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH.mm"));
    // Only what every card and PC can have in a name.
    static const QRegularExpression forbidden(QStringLiteral(R"([\\/:*?"<>|\x00-\x1f]+)"));
    const auto file = QString(name).replace(forbidden, QStringLiteral(" ")).left(80).simplified();
    Change(
        tr("Copying…"),
        [copy, path = Files::FromUtf8(place.toStdString()), game = name.toStdString(),
         on_card = QStringLiteral("Lichii %1").arg(date).toStdString(),
         elsewhere = QStringLiteral("%1 %2").arg(file, date).toStdString(), save = state.save,
         folders = SaveManager::Folders()] {
            copy->target = Console::FindTarget(path, save.key.title_id, game);
            if (!copy->target.folder.empty()) {
                copy->error =
                    Console::Export(folders, save, copy->target.folder,
                                    copy->target.on_card ? on_card : elsewhere, copy->made);
            }
            return Outcome{};
        },
        [this, copy](const Outcome&) {
            const auto& error = copy->error;
            if (copy->target.folder.empty()) {
                if (Ask(this, {.icon = QStringLiteral("info"),
                               .tint = Color::Info(),
                               .title = tr("Make a backup in JKSV first"),
                               .text = tr("JKSV has no folder for %1 on this card yet. Put the "
                                          "card in your Switch, open JKSV and back up the save of "
                                          "this game. Then try again. With that backup you can "
                                          "also go back to the save that is on your Switch now.")
                                           .arg(name),
                               .choices = {tr("Choose again"), tr("Cancel")},
                               .width = 480}) == 0) {
                    ChooseCopyFolder();
                }
                return;
            }
            if (error) {
                const auto text =
                    error.code == ErrorCode::NoRoom
                        ? tr("The ZIP needs %1, and there is %2 left.")
                              .arg(SaveText::Size(error.first), SaveText::Size(error.second))
                    : error.code == ErrorCode::Damaged
                        ? tr("The ZIP had errors when Lichii read it back. Try another card or "
                             "folder.")
                        : SaveManager::Explain(error);
                if (Ask(this, {.icon = QStringLiteral("warning-circle"),
                               .tint = Color::Warning(),
                               .title = tr("The save wasn't copied"),
                               .text = text,
                               .safe = tr("Your save in Lichii stays as it is."),
                               .choices = {tr("Choose again"), tr("Cancel")}}) == 0) {
                    ChooseCopyFolder();
                }
                return;
            }
            const auto& made = copy->made;
            const auto zip =
                QString::fromStdString(Common::FS::PathToUTF8String(made.path.filename()));
            std::vector<std::pair<QString, QString>> steps{
                {tr("Back up the save that is on your Switch now"),
                 tr("Use JKSV for that. Restoring replaces it, and Lichii can't bring it back.")}};
            if (!copy->target.on_card) {
                steps.emplace_back(tr("Put the ZIP next to that backup"),
                                   tr("JKSV made a folder for the game in “JKSV” on the SD card."));
            }
            steps.emplace_back(tr("Restore the ZIP in JKSV"),
                               key.IsShared()
                                   ? tr("Choose Device, then the game, then “%1”.").arg(zip)
                                   : tr("Choose your user, then the game, then “%1”.").arg(zip));
            steps.emplace_back(tr("Start the game and look at your progress"),
                               tr("If something is wrong, restore the backup from step 1."));
            QString note = tr("We haven't tested this restore on a console.");
            if (IsSwitch2(key.title_id)) {
                note += QLatin1Char(' ') + tr("For Switch 2 it is experimental.");
            }
            if (made.larger) {
                note +=
                    QLatin1Char(' ') +
                    tr("This save is larger than the game asks for at first, so it may not fit.");
            }
            if (Ask(this, {.icon = QStringLiteral("check-circle"),
                           .tint = Color::Success(),
                           .title = copy->target.on_card ? tr("The save is on the card")
                                                         : tr("The ZIP is ready"),
                           .text = PathText(made.path),
                           .choices = {tr("Done"), tr("Show in folder")},
                           .content = MakeSteps(steps),
                           .note = note,
                           .width = 560}) == 1) {
                OpenInFiles(made.path.parent_path());
            }
        });
}

void SaveDetails::Rename(const Version& version) {
    QString label = QString::fromStdString(version.name);
    if (Ask(this, {.title = tr("Name this backup"),
                   .choices = {tr("Save"), tr("Cancel")},
                   .field = &label,
                   .width = 400}) != 0) {
        return;
    }
    Change(tr("Saving…"),
           [folders = SaveManager::Folders(), key = key, version, text = label.toStdString()] {
               return Outcome{Backups::Change(folders, key, version.id, text, version.pinned), {}};
           },
           {});
}

void SaveDetails::SetPinned(const Version& version, bool pinned) {
    Change(tr("Saving…"),
           [folders = SaveManager::Folders(), key = key, version, pinned] {
               return Outcome{Backups::Change(folders, key, version.id, version.name, pinned), {}};
           },
           {});
}

void SaveDetails::DeleteVersion(const Version& version) {
    if (Ask(this, {.title = tr("Delete this backup?"),
                   .text = tr("“%1”, %2. You can't get it back.")
                               .arg(KindName(version), SaveText::Within(version.created)),
                   .safe = state.exists ? tr("Your save stays as it is.") : QString{},
                   .choices = {tr("Delete backup"), tr("Keep it")},
                   .destructive = true,
                   .width = 420}) != 0) {
        return;
    }
    Change(tr("Deleting…"),
           [folders = SaveManager::Folders(), save = state.save, id = version.id] {
               return Outcome{Backups::Remove(folders, save, id), {}};
           },
           {});
}

void SaveDetails::ShowProblem(const Backups::Error& error, std::function<void()> again) {
    Question question{.icon = QStringLiteral("warning-circle"),
                      .tint = Color::Warning(),
                      .title = tr("That didn't work"),
                      .text = SaveManager::Explain(error),
                      .safe = tr("Your save wasn't touched."),
                      .choices = {tr("OK")}};
    std::vector<std::function<void()>> actions;
    const auto offer = [&](const QString& text, std::function<void()> action) {
        question.choices.insert(static_cast<qsizetype>(actions.size()), text);
        actions.push_back(std::move(action));
    };
    const auto folders = [this] { emit FoldersRequested(); };
    switch (error.code) {
    case ErrorCode::GameRunning:
        question.icon = QStringLiteral("game-controller");
        question.tint = Color::Info();
        question.title = tr("%1 is running").arg(name);
        break;
    case ErrorCode::Busy:
        question.icon = QStringLiteral("lock-simple");
        question.tint = Color::Info();
        question.title = tr("Another Lichii window is open");
        offer(tr("Check again"), again);
        break;
    case ErrorCode::NoRoom:
        question.icon = QStringLiteral("hard-drives");
        question.title = tr("Not enough room");
        question.safe =
            tr("Your save wasn't touched. Lichii never replaces a save it can't back up first.");
        offer(tr("Free up space"), [this, again] { FreeUpSpace(this, again); });
        offer(tr("Choose another folder"), folders);
        break;
    case ErrorCode::BackupFolderMissing:
        question.icon = QStringLiteral("hard-drives");
        question.title = tr("The backup folder is gone");
        offer(tr("Look again"), again);
        offer(tr("Choose another folder"), folders);
        break;
    case ErrorCode::Damaged:
        question.icon = QStringLiteral("shield");
        question.tint = Color::Destructive();
        question.title = tr("This backup is damaged");
        damaged.insert(Common::FS::PathToUTF8String(error.path.stem()));
        if (const auto other =
                std::ranges::find_if(versions,
                                     [this](const Version& version) {
                                         return !version.damaged && !damaged.contains(version.id) &&
                                                (contents.empty() || version.contents != contents);
                                     });
            other != versions.end()) {
            offer(tr("Use the one from %1", "a day and time").arg(SaveText::Within(other->saved)),
                  [this, version = *other] { Restore(version); });
        }
        break;
    case ErrorCode::LastCopy:
        question.icon = QStringLiteral("shield-check");
        question.tint = Color::Info();
        question.title = tr("Lichii keeps this one");
        question.safe.clear();
        break;
    case ErrorCode::Unfinished:
        question.safe = tr("Nothing is lost. Lichii tries again at the next start.");
        break;
    case ErrorCode::SaveChanged:
    case ErrorCode::SaveInUse:
        offer(tr("Try again"), again);
        break;
    default:
        break;
    }
    if (!actions.empty()) {
        question.choices.back() = tr("Cancel");
    }
    const int picked = Ask(this, question);
    if (picked >= 0 && picked < static_cast<int>(actions.size())) {
        actions[static_cast<std::size_t>(picked)]();
    }
}

GameSaves::GameSaves(u64 title_id, QString name_, std::function<void()> open_new_folder_,
                     QWidget* parent)
    : QWidget(parent), name{std::move(name_)}, open_new_folder{std::move(open_new_folder_)} {
    Plain(this);
    column = new QVBoxLayout(this);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(28);
    const auto read = std::make_shared<std::vector<SaveState>>();
    const auto owner = CurrentSaveOwner();
    SaveManager::Instance()->Run(
        [read, title_id, owner, root = SaveRoot(), folders = SaveManager::Folders()] {
            *read = ReadSaves(folders, root, owner, title_id);
        },
        [self = QPointer<GameSaves>{this}, read, title_id, owner] {
            if (!self) {
                return;
            }
            std::ranges::stable_partition(
                *read, [](const SaveState& state) { return !state.save.key.IsShared(); });
            for (const auto& state : *read) {
                self->Add(state.save.key);
            }
            if (read->empty()) {
                self->Add({title_id, owner});
            }
        });
}

void GameSaves::Add(const Backups::SaveKey& key) {
    auto* const details = new SaveDetails(key, name);
    details->open_new_folder = open_new_folder;
    connect(details, &SaveDetails::FoldersRequested, this, &GameSaves::FoldersRequested);
    connect(details, &SaveDetails::PlayRequested, this, &GameSaves::PlayRequested);
    column->addWidget(details);
}

SaveFolders::SaveFolders(QAbstractButton* move_saves_, QWidget* parent)
    : QWidget(parent), move_saves{move_saves_} {
    Plain(this);
    scale = PictureScale(QApplication::activeWindow() ? QApplication::activeWindow() : this);
    auto* const column = new QVBoxLayout(this);
    column->setContentsMargins(0, 0, 0, 0);
    column->setSpacing(16);
    auto* const manager = SaveManager::Instance();
    using Spotlight::SettingsPage;
    namespace Tints = Spotlight::SettingsColor;

    free_up = MakeButton(tr("Free up space"), {}, PillButton::Kind::Control, 32, scale);
    connect(free_up, &QAbstractButton::clicked, this, [this] { FreeUpSpace(this, {}); });
    used = new QLabel;
    column->addWidget(MakeHeading(tr("Backups"), QStringLiteral(" "), free_up, scale, used));

    auto* const automatic = new Spotlight::ToggleSwitch;
    automatic->setChecked(UISettings::values.save_backups.GetValue());
    connect(automatic, &QAbstractButton::toggled, this,
            [](bool on) { UISettings::values.save_backups = on; });
    auto* const keep = new ChoicePill({}, tr("Versions to keep"), 34, scale);
    QList<u32> limits{5, 10, 20, 50};
    const u32 limit = static_cast<u32>(SaveManager::VersionsToKeep());
    if (!limits.contains(limit)) {
        limits.append(limit);
        std::ranges::sort(limits);
    }
    QStringList names;
    for (const u32 count : limits) {
        names << tr("Last %1").arg(count);
    }
    keep->SetChoices(names, static_cast<int>(limits.indexOf(limit)));
    keep->chosen = [limits](int index) { UISettings::values.save_backups_kept = limits[index]; };
    auto* const options = MakeGroup();
    auto* const option_rows = RowsOf(options);
    SettingsPage::AddRow(option_rows, tr("Back up before and after you play"),
                         tr("Only when the save changed"), QStringLiteral("floppy-disk"),
                         Tints::Green(), automatic);
    SettingsPage::AddRow(option_rows, tr("Versions to keep"),
                         tr("For each save. The ones you pin don't count."),
                         QStringLiteral("stack"), Tints::Blue(), keep);
    column->addWidget(options);

    column->addWidget(MakeHeading(tr("Where they are"), {}, nullptr, scale));
    auto* const places = MakeGroup();
    auto* const place_rows = RowsOf(places);
    const auto open = [this](const QString& what, std::function<fs::path()> path) {
        auto* const button = MakeButton(tr("Open"), {}, PillButton::Kind::Control, 34, scale);
        button->setAccessibleName(what);
        connect(button, &QAbstractButton::clicked, this,
                [path = std::move(path)] { OpenInFiles(path()); });
        return button;
    };
    const auto buttons = [](std::initializer_list<QWidget*> widgets) {
        auto* const bar = Plain(new QWidget);
        auto* const line = new QHBoxLayout(bar);
        line->setContentsMargins(0, 0, 0, 0);
        line->setSpacing(8);
        for (auto* const widget : widgets) {
            if (widget) {
                line->addWidget(widget);
            }
        }
        return bar;
    };
    if (move_saves) {
        move_saves->setAccessibleName(tr("Move the saves"));
    }
    saves_detail = SettingsPage::AddRow(
        place_rows, tr("Saves"), QStringLiteral(" "), QStringLiteral("folder-open"), Tints::Green(),
        buttons({open(tr("Open the save folder"), &SaveRoot), move_saves}));
    move_backups = MakeButton(tr("Move"), {}, PillButton::Kind::Control, 34, scale);
    move_backups->setAccessibleName(tr("Move the backups"));
    connect(move_backups, &QAbstractButton::clicked, this, &SaveFolders::MoveBackups);
    backups_detail = SettingsPage::AddRow(
        place_rows, tr("Backups"), QStringLiteral(" "), QStringLiteral("folder-open"),
        Tints::Blue(),
        buttons({open(tr("Open the backup folder"), [] { return SaveManager::Folders().backups; }),
                 move_backups}));
    column->addWidget(places);
    drives = new QVBoxLayout;
    column->addLayout(drives);

    orphans = Plain(new QWidget);
    auto* const lost = new QVBoxLayout(orphans);
    lost->setContentsMargins(0, 0, 0, 0);
    lost->setSpacing(16);
    lost->addWidget(MakeHeading(tr("Saves without a profile"), {}, nullptr, scale));
    auto* const lost_group = MakeGroup();
    auto* const look = MakeButton(tr("Look at them"), {}, PillButton::Kind::Control, 34, scale);
    connect(look, &QAbstractButton::clicked, this, [this] {
        SaveRecoveryDialog::Run(this);
        emit SaveManager::Instance() -> Changed();
    });
    orphans_detail =
        SettingsPage::AddRow(RowsOf(lost_group), tr("Their profile is gone"), QStringLiteral(" "),
                             QStringLiteral("user-circle"), Tints::Gold(), look);
    lost->addWidget(lost_group);
    orphans->hide();
    column->addWidget(orphans);
    connect(manager, &SaveManager::Changed, this, [this] {
        if (isVisible()) {
            Refresh();
        }
    });
}

QString SaveFolders::SearchText() {
    return QStringList{tr("Back up before and after you play"),
                       tr("Versions to keep"),
                       tr("Free up space"),
                       tr("Backup folder"),
                       tr("Move the backups"),
                       tr("Move the saves"),
                       tr("Saves without a profile")}
        .join(QLatin1Char('\n'));
}

void SaveFolders::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    Refresh();
}

void SaveFolders::Refresh() {
    struct Read {
        Backups::Usage usage;
        u64 bytes = 0;
        std::vector<u64> lost;
        bool saves_there = false;
        bool backups_there = false;
        bool same_drive = false;
    };
    const int now = ++request;
    const auto read = std::make_shared<Read>();
    const auto root = SaveRoot();
    const auto folders = SaveManager::Folders();
    std::vector<std::string> owners;
    for (const auto uuid : QtCommon::system->GetProfileManager().FindExistingProfileUUIDs()) {
        owners.push_back(Files::OwnerOf(uuid.AsU128()));
    }
    const bool playing = SaveManager::Instance()->IsPlaying();
    move_backups->setEnabled(!playing);
    if (move_saves) {
        move_saves->setEnabled(!playing);
    }
    SaveManager::Instance()->Run(
        [read, root, folders, owners] {
            std::error_code ec;
            read->saves_there = fs::is_directory(root, ec);
            read->backups_there = fs::is_directory(folders.backups, ec);
            read->usage = Backups::Measure(folders);
            for (const auto& save : Files::FindSaves(root)) {
                Backups::Tree tree;
                if (Files::Scan(save.path, tree) || tree.IsEmpty()) {
                    continue;
                }
                read->bytes += tree.size;
                if (!save.key.IsShared() && Files::IsGame(save.key.title_id) &&
                    std::ranges::find(owners, save.key.owner) == owners.end()) {
                    read->lost.push_back(save.key.title_id);
                }
            }
            read->same_drive = QStorageInfo(PathText(root)).rootPath() ==
                               QStorageInfo(PathText(folders.backups)).rootPath();
        },
        [self = QPointer<SaveFolders>{this}, read, root, folders, now] {
            if (!self || now != self->request) {
                return;
            }
            const auto& usage = read->usage;
            self->used->setText(
                usage.versions == 0
                    ? tr("None yet")
                    : QStringLiteral("%1, %2").arg(
                          SaveText::Size(usage.bytes),
                          tr("%1 of %2", "41 versions of 6 saves")
                              .arg(tr("%n version(s)", nullptr, static_cast<int>(usage.versions)),
                                   tr("%n save(s)", nullptr, static_cast<int>(usage.saves)))));
            self->free_up->setEnabled(usage.removable_versions > 0);
            const auto place = [](const fs::path& path, bool there, u64 bytes) {
                return there ? QStringLiteral("%1 · %2").arg(PathText(path), SaveText::Size(bytes))
                             : tr("%1 can't be found").arg(PathText(path));
            };
            const auto& missing = Config::MissingSaveDirectory();
            self->saves_detail->setText(
                missing.empty()
                    ? place(root, read->saves_there, read->bytes)
                    : tr("%1 can't be found. Lichii uses %2 until it is back.")
                          .arg(QDir::toNativeSeparators(QString::fromStdString(missing)),
                               PathText(root)));
            self->backups_detail->setText(place(folders.backups, read->backups_there, usage.bytes));
            Clear(self->drives);
            if (read->saves_there && read->backups_there) {
                self->drives->addWidget(
                    read->same_drive
                        ? MakeMessage(QStringLiteral("info"), Color::Info(),
                                      tr("Your saves and backups are on the same drive"),
                                      tr("If that drive breaks, both are gone. Move the backups to "
                                         "another drive to be safer."),
                                      self->scale)
                        : MakeMessage(QStringLiteral("shield-check"), Color::Success(),
                                      tr("Your saves and backups are on different drives"),
                                      tr("If one drive breaks, you still have the other."),
                                      self->scale));
            }
            self->orphans->setVisible(!read->lost.empty());
            QStringList names;
            for (const u64 title : read->lost) {
                const auto name = SaveManager::Instance()->FindGame(title).name;
                if (!names.contains(name)) {
                    names << name;
                }
            }
            self->orphans_detail->setText(QLocale().createSeparatedList(names));
            self->orphans_detail->show();
        });
}

void SaveFolders::MoveBackups() {
    const auto folders = SaveManager::Folders();
    const auto picked = QtCommon::FilePicker::GetExistingDirectory(
        this, tr("Choose a folder for the backups"), PathText(folders.backups));
    if (picked.isEmpty()) {
        return;
    }
    auto to = Files::FromUtf8(picked.toStdString());
    std::error_code ec;
    const auto inside = [&ec](const fs::path& path, const fs::path& parent) {
        const auto relative =
            fs::weakly_canonical(path, ec).lexically_relative(fs::weakly_canonical(parent, ec));
        return !relative.empty() && *relative.begin() != "..";
    };
    if (inside(to, SaveRoot() / "user")) {
        Ask(this, {.icon = QStringLiteral("warning-circle"),
                   .tint = Color::Warning(),
                   .title = tr("Choose another folder"),
                   .text = tr("Backups can't go into the folder with the saves."),
                   .choices = {tr("OK")}});
        return;
    }
    // Backups must not end up between the player's other files, such as on the root of a drive.
    if (!fs::equivalent(to, folders.backups, ec) && !fs::is_empty(to, ec) &&
        Backups::Measure({folders.state, to}).versions == 0) {
        to /= "Lichii save backups";
        fs::create_directories(to, ec);
    }
    move_backups->setEnabled(false);
    move_backups->setText(tr("Moving…"));
    const auto error = std::make_shared<Backups::Error>();
    SaveManager::Instance()->Run(
        [folders, to, error] {
            *error = Backups::Move(folders, to, [&to] {
                // Remembered before the old backups go, so a crash leaves nothing lost.
                Backups::Error stored;
                QMetaObject::invokeMethod(
                    SaveManager::Instance(),
                    [&to, &stored] { stored = SaveManager::Instance()->SetBackupFolder(to); },
                    Qt::BlockingQueuedConnection);
                return stored;
            });
        },
        [self = QPointer<SaveFolders>{this}, error] {
            emit SaveManager::Instance() -> Changed();
            if (!self) {
                return;
            }
            self->move_backups->setText(tr("Move"));
            self->Refresh();
            if (*error) {
                Ask(self, {.icon = QStringLiteral("warning-circle"),
                           .tint = Color::Warning(),
                           .title = tr("The backups didn't move"),
                           .text = error->code == ErrorCode::Busy
                                       ? tr("A backup is being made. Try again when it is done.")
                                       : SaveManager::Explain(*error),
                           .safe = tr("They are all still in the old folder."),
                           .choices = {tr("OK")}});
            }
        });
}

MissingSaves AskAboutMissingSaves(QWidget* parent, const QString& folder) {
    const int picked =
        Ask(parent, {.icon = QStringLiteral("hard-drives"),
                     .tint = Color::Warning(),
                     .title = SavesList::tr("The save folder is gone"),
                     .text = SavesList::tr("%1 can't be found. Is a drive unplugged?").arg(folder),
                     .choices = {SavesList::tr("Look again"), SavesList::tr("Choose the folder"),
                                 SavesList::tr("Play anyway")},
                     .note = SavesList::tr("Without it the game doesn't have your progress. If you "
                                           "play anyway, Lichii uses the default save folder."),
                     .width = 500});
    switch (picked) {
    case 0:
        return MissingSaves::LookAgain;
    case 1:
        return MissingSaves::ChooseFolder;
    case 2:
        return MissingSaves::PlayAnyway;
    default:
        return MissingSaves::Cancel;
    }
}

void TellFolderNotStored(QWidget* parent) {
    const auto file = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir) / "qt-config.ini";
    Ask(parent,
        {.icon = QStringLiteral("warning-circle"),
         .tint = Color::Warning(),
         .title = SavesList::tr("Lichii can't remember this folder"),
         .text = SavesList::tr("%1 can't be written. Lichii uses the folder until you close "
                               "it, and then you have to choose it again.")
                     .arg(PathText(file)),
         .choices = {SavesList::tr("OK")}});
}
