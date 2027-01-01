// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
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
#include <QScrollArea>
#include <QShortcut>
#include <QStorageInfo>
#include <QStyle>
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
#include "lichii/saves_page.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"
#include "qt_common/abstract/file_picker.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"

namespace Backups = QtCommon::SaveBackups;
namespace Color = Spotlight::Color;
namespace Files = FrontendCommon::SaveFiles;
namespace fs = std::filesystem;
using Backups::ErrorCode;
using Backups::Kind;
using Spotlight::PillButton;

namespace {

constexpr int GroupRadius = 15;
constexpr int RowHeight = 62;
/// Below this, a row has its last backup under the game.
constexpr int NarrowRow = 640;
constexpr int NarrowTools = 760;
constexpr int FirstVersions = 10;

qreal PictureScale(const QWidget* window) {
    if (!Spotlight::IsBigPictureActive()) {
        return 1.0;
    }
    const QSize size = window->size();
    return Spotlight::FormFactorForSize(size) == Spotlight::BigPictureFormFactor::TV
               ? 1.4 * Spotlight::BigPictureTvScale(size)
               : 1.0;
}

QWidget* Plain(QWidget* widget) {
    widget->setProperty("spotlightTransparent", true);
    widget->setAutoFillBackground(false);
    return widget;
}

QLabel* MakeText(const QString& text, const QFont& font, const QColor& color, bool wrap = false) {
    auto* const label = new QLabel(text);
    label->setTextFormat(Qt::PlainText);
    label->setFont(font);
    label->setWordWrap(wrap);
    Spotlight::SetTextColor(label, color);
    return label;
}

QLabel* MakeIcon(QStringView name, int size, const QColor& color) {
    auto* const icon = new QLabel;
    icon->setFixedSize(size, size);
    icon->setPixmap(Spotlight::IconPixmap(name, size, color, icon->devicePixelRatioF()));
    return icon;
}

PillButton* MakeButton(const QString& text, const QString& icon, PillButton::Kind kind, int height,
                       qreal scale) {
    auto* const button = new PillButton(text, icon, kind, height);
    if (scale > 1.0) {
        button->SetButtonHeight(qRound(height * scale), qRound(14 * scale));
    }
    return button;
}

/// A rounded surface behind other widgets.
class Panel final : public QWidget {
public:
    explicit Panel(const QColor& fill_, const QColor& border_ = Qt::transparent,
                   int radius_ = GroupRadius)
        : fill{fill_}, border{border_}, radius{radius_} {
        Plain(this);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(border.alpha() ? QPen(border, 1) : QPen(Qt::NoPen));
        painter.setBrush(fill);
        const qreal inset = border.alpha() ? 0.5 : 0;
        painter.drawRoundedRect(QRectF(rect()).adjusted(inset, inset, -inset, -inset), radius,
                                radius);
    }

private:
    QColor fill;
    QColor border;
    int radius;
};

Panel* MakeGroup() {
    return new Panel(Color::FillFaint(), Spotlight::IsBigPictureActive() ? Color::StrokeSubtle()
                                                                         : QColor(Qt::transparent));
}

QVBoxLayout* RowsOf(Panel* group) {
    auto* const rows = new QVBoxLayout(group);
    rows->setContentsMargins(0, 0, 0, 0);
    rows->setSpacing(0);
    return rows;
}

/// A tinted message with an icon and an optional button.
QWidget* MakeMessage(const QString& icon, const QColor& tint, const QString& title,
                     const QString& text, qreal scale, QWidget* action = nullptr) {
    const auto px = [scale](int size) { return qRound(size * scale); };
    auto* const box = new Panel(Color::WithAlpha(tint, 0x14), Color::WithAlpha(tint, 0x4d),
                                Spotlight::Radius::Panel);
    auto* const row = new QHBoxLayout(box);
    row->setContentsMargins(px(20), px(14), px(18), px(14));
    row->setSpacing(px(14));
    row->addWidget(MakeIcon(icon, px(18), tint));
    auto* const words = new QVBoxLayout;
    words->setSpacing(px(3));
    words->addWidget(MakeText(title, Spotlight::Font(px(15), 600), Color::Text(), true));
    if (!text.isEmpty()) {
        words->addWidget(MakeText(text, Spotlight::Font(px(13), 400), Color::TextSoft(), true));
    }
    row->addLayout(words, 1);
    if (action) {
        row->addWidget(action);
    }
    return box;
}

/// A pill that opens a menu of choices, with the chosen one on it.
class ChoicePill final : public QAbstractButton {
public:
    ChoicePill(QString icon_, QString name_, int height_, qreal scale_)
        : icon{std::move(icon_)}, name{std::move(name_)}, height{qRound(height_ * scale_)},
          scale{scale_} {
        Plain(this);
        setFont(Spotlight::Font(qRound(14 * scale), 600));
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setAttribute(Qt::WA_Hover);
        setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Fixed);
        connect(this, &QAbstractButton::clicked, this, [this] { Open(); });
    }

    void SetChoices(const QStringList& next, int now) {
        choices = next;
        Choose(now);
    }

    std::function<void(int)> chosen;

    QSize sizeHint() const override {
        return {std::min(fontMetrics().horizontalAdvance(text()) + 2, Px(200)) + Chrome(), height};
    }
    QSize minimumSizeHint() const override {
        return {Px(48) + Chrome(), height};
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Spotlight::HasKeyboardFocus(this) ? QPen(Color::Accent(), 2)
                                                         : QPen(Qt::NoPen));
        painter.setBrush(underMouse() && isEnabled() ? Color::ControlHover() : Color::Control());
        const qreal radius = Spotlight::Radius::Pill(height);
        painter.drawRoundedRect(QRectF(rect()).adjusted(1, 0.5, -1, -0.5), radius, radius);
        const qreal ratio = devicePixelRatioF();
        const auto ink = isEnabled() ? Color::Text() : Color::TextDisabled();
        int left = Px(16);
        if (!icon.isEmpty()) {
            painter.drawPixmap(left, (height - Px(16)) / 2,
                               Spotlight::IconPixmap(icon, Px(16), Color::TextSoft(), ratio));
            left += Px(24);
        }
        const int caret = width() - Px(14) - Px(14);
        painter.setPen(ink);
        painter.setFont(font());
        const QRect area(left, 0, caret - Px(6) - left, height);
        painter.drawText(area, Qt::AlignLeft | Qt::AlignVCenter,
                         fontMetrics().elidedText(text(), Qt::ElideRight, area.width()));
        painter.drawPixmap(
            caret, (height - Px(14)) / 2,
            Spotlight::IconPixmap(u"caret-down", Px(14), Color::TextSecondary(), ratio));
    }

private:
    int Px(int size) const {
        return qRound(size * scale);
    }
    int Chrome() const {
        return Px(16 + (icon.isEmpty() ? 0 : 24) + 6 + 14 + 14);
    }

    void Choose(int now) {
        current = now;
        setText(choices.value(now));
        setAccessibleName(QStringLiteral("%1: %2").arg(name, text()));
        updateGeometry();
        update();
    }

    void Open() {
        Spotlight::Menu menu(this);
        menu.AddHeading(name, Spotlight::Menu::Heading::Label);
        for (int i = 0; i < choices.size(); ++i) {
            auto* const action = menu.addAction(
                i == current ? Spotlight::Icon(u"check", Color::Accent(), 16) : QIcon{},
                QString(choices[i]).replace(QLatin1Char('&'), QStringLiteral("&&")));
            action->setData(i);
        }
        const auto* const picked = menu.exec(mapToGlobal(QPoint(0, QWidget::height() + 5)));
        if (picked && picked->data().toInt() != current) {
            const int next = picked->data().toInt();
            Choose(next);
            if (chosen) {
                chosen(next);
            }
        }
    }

    const QString icon;
    const QString name;
    const int height;
    const qreal scale;
    QStringList choices;
    int current = -1;
};

struct Question {
    QString icon;
    QColor tint;
    /// Shown instead of the icon.
    QPixmap picture;
    QString title;
    QString text;
    /// What stays safe.
    QString safe;
    QStringList choices;
    bool destructive = false;
    /// Asks for a line of text.
    QString* field = nullptr;
    QWidget* content = nullptr;
    /// Below the content.
    QString note;
    int width = 440;
};

/// Returns the index of the button, or -1.
int Ask(QWidget* parent, const Question& question) {
    using namespace SettingsCard;
    Dialog dialog(parent, Dialog::Chrome::Message);
    dialog.setWindowTitle(question.title);
    auto* const layout = SettingsCard::Layout(dialog, question.width, 16);
    auto* const header = new QHBoxLayout;
    header->setSpacing(14);
    if (!question.picture.isNull()) {
        auto* const picture = new QLabel;
        picture->setFixedSize(48, 48);
        picture->setPixmap(
            Spotlight::SettingsPage::WholeIcon(question.picture, 48, dialog.devicePixelRatioF()));
        header->addWidget(picture, 0, Qt::AlignTop);
    } else if (!question.icon.isEmpty()) {
        header->addWidget(IconTile(question.icon, 42, 20, Radius::Row, question.tint), 0,
                          Qt::AlignTop);
    }
    auto* const words = new QVBoxLayout;
    words->setSpacing(6);
    auto* const title = Text(question.title, 20, 400);
    title->setFont(DisplayFont(20));
    title->setWordWrap(true);
    words->addWidget(title);
    if (!question.text.isEmpty()) {
        auto* const text = Text(question.text, 14, 400, Color::TextSoft());
        text->setWordWrap(true);
        words->addWidget(text);
    }
    header->addLayout(words, 1);
    layout->addLayout(header);
    if (question.content) {
        layout->addWidget(question.content);
    }
    if (!question.note.isEmpty()) {
        auto* const note = Text(question.note, 14, 400, Color::TextSoft());
        note->setWordWrap(true);
        layout->addWidget(note);
    }
    if (!question.safe.isEmpty()) {
        auto* const line = new QHBoxLayout;
        line->setSpacing(10);
        line->addWidget(MakeIcon(u"shield-check", 16, Color::Success()), 0, Qt::AlignTop);
        auto* const safe = Text(question.safe, 14, 500);
        safe->setWordWrap(true);
        line->addWidget(safe, 1);
        layout->addLayout(line);
    }
    QLineEdit* field = nullptr;
    if (question.field) {
        field = new QLineEdit(*question.field);
        field->setMaxLength(60);
        field->setFont(Font(14, 500));
        field->setMinimumHeight(42);
        field->setAccessibleName(question.title);
        layout->addWidget(field);
    }
    int picked = -1;
    auto* const footer = new QHBoxLayout;
    footer->setSpacing(10);
    if (dialog.IsPhoneDialog()) {
        footer->setDirection(QBoxLayout::TopToBottom);
    }
    QAbstractButton* first = nullptr;
    QAbstractButton* last = nullptr;
    for (int i = 0; i < question.choices.size(); ++i) {
        const auto kind = i > 0                  ? ButtonKind::Control
                          : question.destructive ? ButtonKind::SoftDestructive
                                                 : ButtonKind::Accent;
        auto* const button = new Button(question.choices[i], kind, 36);
        QObject::connect(button, &QAbstractButton::clicked, &dialog, [&dialog, &picked, i] {
            picked = i;
            dialog.accept();
        });
        footer->addWidget(button);
        first = first ? first : button;
        last = button;
    }
    if (!dialog.IsPhoneDialog()) {
        footer->addStretch();
    }
    layout->addLayout(footer);
    for (const int key : {Qt::Key_Return, Qt::Key_Enter}) {
        auto* const enter = new QShortcut(QKeySequence(key), &dialog);
        QObject::connect(enter, &QShortcut::activated, &dialog, [&dialog, &question, first] {
            auto* const focused = qobject_cast<QAbstractButton*>(dialog.focusWidget());
            if (focused || !question.destructive) {
                (focused ? focused : first)->click();
            }
        });
    }
    if (field) {
        field->setFocus(Qt::OtherFocusReason);
        field->selectAll();
    } else {
        (question.destructive ? last : first)->setFocus(Qt::OtherFocusReason);
    }
    dialog.adjustSize();
    if (!Spotlight::IsBigPictureActive()) {
        dialog.resize(dialog.width(), layout->heightForWidth(dialog.width()));
    }
    dialog.exec();
    if (field && picked == 0) {
        *question.field = field->text().trimmed();
    }
    return picked;
}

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
    case Kind::Manual:
        break;
    }
    return SaveDetails::tr("Your backup");
}

QString SizeAndFiles(u64 size, u32 files) {
    return SaveDetails::tr("%1, %n file(s)", nullptr, static_cast<int>(files))
        .arg(SaveText::Size(size));
}

/// A save in the list. The whole row opens it.
class SaveRow final : public QAbstractButton {
public:
    SaveRow(const SaveState& state, const SaveManager::Game& game, bool playing, bool first_,
            qreal scale_)
        : name{game.name}, size{state.exists ? SaveText::Size(state.size) : QString{}},
          first{first_}, scale{scale_}, picture{game.icon} {
        Plain(this);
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
        setText(name);
        setAccessibleName(QStringLiteral("%1. %2. %3. %4: %5")
                              .arg(name, about, size, SavesList::tr("Last backup"), backup));
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        QSizePolicy policy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        policy.setHeightForWidth(true);
        setSizePolicy(policy);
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
        return Px(width < Px(NarrowRow) ? RowHeight + 22 : RowHeight);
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
        const bool narrow = width() < Px(NarrowRow);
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

void Clear(QVBoxLayout* column) {
    while (QLayoutItem* const item = column->takeAt(0)) {
        if (QWidget* const widget = item->widget()) {
            widget->hide();
            widget->deleteLater();
        }
        delete item;
    }
}

/// A row with a line above it.
class DividedRow final : public QWidget {
public:
    explicit DividedRow(bool line_) : line{line_} {
        Plain(this);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        if (line) {
            QPainter(this).fillRect(QRect(0, 0, width(), 1), Color::Divider());
        }
    }

private:
    const bool line;
};

QWidget* MakeHeading(const QString& title, const QString& hint, QWidget* action, qreal scale,
                     QLabel* hint_label = nullptr) {
    const auto px = [scale](int size) { return qRound(size * scale); };
    auto* const box = Plain(new QWidget);
    auto* const row = new QHBoxLayout(box);
    row->setContentsMargins(0, px(4), 0, 0);
    row->setSpacing(px(12));
    row->addWidget(MakeText(title, Spotlight::Font(px(16), 600), Color::Text()));
    if (hint_label || !hint.isEmpty()) {
        auto* const label = hint_label ? hint_label : new QLabel;
        label->setText(hint);
        label->setTextFormat(Qt::PlainText);
        label->setFont(Spotlight::Font(px(13), 400));
        label->setWordWrap(true);
        Spotlight::SetTextColor(label, Color::TextSoft());
        row->addWidget(label, 1);
    } else {
        row->addStretch(1);
    }
    if (action) {
        row->addWidget(action);
    }
    return box;
}

/// The control that had the focus, so that it gets it back when the page is made again.
QString FocusKeyIn(const QWidget* page) {
    const auto* const widget = page->window()->focusWidget();
    return widget && page->isAncestorOf(widget) ? widget->property("focusKey").toString()
                                                : QString{};
}

void RestoreFocus(QWidget* page, const QString& key) {
    if (key.isEmpty()) {
        return;
    }
    QWidget* fallback = nullptr;
    // A widget that was just made counts as hidden until Qt has shown it.
    const auto hidden = [](const QWidget* widget) {
        return widget->isHidden() && widget->testAttribute(Qt::WA_WState_ExplicitShowHide);
    };
    for (auto* const button : page->findChildren<QAbstractButton*>()) {
        const auto found = button->property("focusKey").toString();
        if (hidden(button) || !button->isEnabled() || found.isEmpty()) {
            continue;
        }
        if (found == key) {
            button->setFocus(Qt::TabFocusReason);
            return;
        }
        fallback = fallback ? fallback : button;
    }
    if (fallback) {
        fallback->setFocus(Qt::TabFocusReason);
    }
}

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
    PlaceTools();
    connect(SaveManager::Instance(), &SaveManager::Changed, this, [this] {
        if (isVisible() && !working) {
            Load();
        }
    });
}

QString SavesList::SearchText() const {
    QStringList words{tr("Saves"), tr("Back up all"), tr("Restore"), tr("Backup")};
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
    tools_layout->addWidget(search, 0, 0, 1, narrow ? 4 : 1);
    tools_layout->addWidget(profile_choice, row, column);
    tools_layout->addWidget(order_choice, row, column + 1);
    for (int i = 0; i < 5; ++i) {
        tools_layout->setColumnStretch(i, i == column + 2 ? 1 : 0);
    }
    tools_layout->addWidget(back_up_all, row, column + 3);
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
    tools->setVisible(!loaded || !saves.empty() || profiles.size() > 1);
    search->setEnabled(!saves.empty());
    order_choice->setEnabled(!saves.empty());
    back_up_all->setEnabled(!saves.empty() && !working);
    if (loaded && saves.empty()) {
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

QWidget* SaveDetails::MakeDelete() {
    const auto px = [this](int size) { return qRound(size * scale); };
    auto* const group = MakeGroup();
    auto* const row = new QHBoxLayout(group);
    row->setContentsMargins(px(18), px(12), px(14), px(12));
    row->setSpacing(px(14));
    row->addWidget(MakeIcon(u"trash", px(17), Color::Destructive()));
    auto* const words = new QVBoxLayout;
    words->setSpacing(px(2));
    words->addWidget(
        MakeText(tr("Delete this save"), Spotlight::Font(px(15), 500), Color::Text(), true));
    words->addWidget(MakeText(tr("Lichii makes a backup first"), Spotlight::Font(px(13), 400),
                              Color::TextSoft(), true));
    row->addLayout(words, 1);
    auto* const remove = MakeButton(tr("Delete"), {}, PillButton::Kind::Control, 32, scale);
    remove->SetForegroundColor(Color::DestructiveText());
    remove->setAccessibleName(tr("Delete this save"));
    remove->setProperty("focusKey", QStringLiteral("delete"));
    remove->setEnabled(CanChange());
    connect(remove, &QAbstractButton::clicked, this, &SaveDetails::DeleteSave);
    row->addWidget(remove);
    return group;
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
    const auto px = [](int size) { return size; };
    auto* const compare = Plain(new QWidget);
    auto* const sides = new QHBoxLayout(compare);
    sides->setContentsMargins(0, 0, 0, 0);
    sides->setSpacing(px(16));
    if (Spotlight::IsBigPictureActive() &&
        Spotlight::FormFactorForSize(window()->size()) == Spotlight::BigPictureFormFactor::Phone) {
        sides->setDirection(QBoxLayout::TopToBottom);
    }
    const auto side = [&](const QString& title, s64 time, u64 size, u32 files, const QString& icon,
                          const QColor& tint, const QString& note, bool target) {
        auto* const box =
            new Panel(target ? Color::AccentSoft() : Color::FillFaint(),
                      target ? Color::WithAlpha(Color::Accent(), 0x80) : Color::Stroke(),
                      Spotlight::Radius::Panel);
        auto* const lines = new QVBoxLayout(box);
        lines->setContentsMargins(17, 15, 17, 15);
        lines->setSpacing(6);
        lines->addWidget(MakeText(title, Spotlight::Font(13, 500), Color::TextSoft(), true));
        lines->addWidget(
            MakeText(SaveText::When(time), Spotlight::Font(17, 600), Color::Text(), true));
        lines->addWidget(
            MakeText(SizeAndFiles(size, files), Spotlight::Font(13, 400), Color::TextSoft(), true));
        auto* const line = new QHBoxLayout;
        line->setSpacing(8);
        line->addWidget(MakeIcon(icon, 15, tint));
        line->addWidget(MakeText(note, Spotlight::Font(13, 600), tint, true), 1);
        lines->addLayout(line);
        sides->addWidget(box, 1);
    };
    if (state.exists) {
        side(tr("What you have now"), state.saved, state.size, state.files,
             QStringLiteral("floppy-disk"), Color::Success(), tr("Kept as a backup"), false);
        sides->addWidget(
            MakeIcon(sides->direction() == QBoxLayout::TopToBottom ? u"arrow-down" : u"arrow-right",
                     18, Color::Accent()),
            0, Qt::AlignCenter);
    }
    side(tr("Goes back to"), version.saved, version.size, version.files, QStringLiteral("clock"),
         Color::Text(), state.exists ? Difference(version.saved, state.saved) : KindName(version),
         true);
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
