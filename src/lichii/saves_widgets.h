// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <functional>
#include <utility>

#include <QAbstractButton>
#include <QColor>
#include <QPainter>
#include <QPixmap>
#include <QStringList>
#include <QWidget>

#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

class QLabel;
class QVBoxLayout;

/// The parts that the pages and dialogs for saves are made of.
namespace SaveWidgets {

namespace Color = Spotlight::Color;
using Spotlight::PillButton;

constexpr int GroupRadius = 15;

qreal PictureScale(const QWidget* window);
QWidget* Plain(QWidget* widget);
QLabel* MakeText(const QString& text, const QFont& font, const QColor& color, bool wrap = false);
QLabel* MakeIcon(QStringView name, int size, const QColor& color);
PillButton* MakeButton(const QString& text, const QString& icon, PillButton::Kind kind, int height,
                       qreal scale);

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

Panel* MakeGroup();
QVBoxLayout* RowsOf(Panel* group);

/// A tinted message with an icon and an optional button.
QWidget* MakeMessage(const QString& icon, const QColor& tint, const QString& title,
                     const QString& text, qreal scale, QWidget* action = nullptr);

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
    /// Has the focus first. No button stands out then.
    QWidget* start = nullptr;
    /// Below the content.
    QString note;
    int width = 440;
};

/// Returns the index of the button, or -1.
int Ask(QWidget* parent, const Question& question);

void Clear(QVBoxLayout* column);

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
                     QLabel* hint_label = nullptr);

/// The control that had the focus, so that it gets it back when the page is made again.
QString FocusKeyIn(const QWidget* page);
void RestoreFocus(QWidget* page, const QString& key);

/// A row with something to do with a save.
QWidget* MakeAction(const QString& icon, const QColor& tint, const QString& title,
                    const QString& text, QWidget* button, qreal scale);

} // namespace SaveWidgets
