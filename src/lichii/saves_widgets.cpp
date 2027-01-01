// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QShortcut>
#include <QStyle>
#include <QVBoxLayout>

#include "lichii/configuration/settings_dialog.h"
#include "lichii/saves_widgets.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/settings_page.h"

namespace SaveWidgets {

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

QLabel* MakeText(const QString& text, const QFont& font, const QColor& color, bool wrap) {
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

QWidget* MakeMessage(const QString& icon, const QColor& tint, const QString& title,
                     const QString& text, qreal scale, QWidget* action) {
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
        const auto kind = i > 0 || question.start ? ButtonKind::Control
                          : question.destructive  ? ButtonKind::SoftDestructive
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
    } else if (question.start) {
        question.start->setFocus(Qt::OtherFocusReason);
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

void Clear(QVBoxLayout* column) {
    while (QLayoutItem* const item = column->takeAt(0)) {
        if (QWidget* const widget = item->widget()) {
            widget->hide();
            widget->deleteLater();
        }
        delete item;
    }
}

QWidget* MakeHeading(const QString& title, const QString& hint, QWidget* action, qreal scale,
                     QLabel* hint_label) {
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

QWidget* MakeAction(const QString& icon, const QColor& tint, const QString& title,
                    const QString& text, QWidget* button, qreal scale) {
    const auto px = [scale](int size) { return qRound(size * scale); };
    auto* const group = MakeGroup();
    auto* const row = new QHBoxLayout(group);
    row->setContentsMargins(px(18), px(12), px(14), px(12));
    row->setSpacing(px(14));
    row->addWidget(MakeIcon(icon, px(17), tint));
    auto* const words = new QVBoxLayout;
    words->setSpacing(px(2));
    words->addWidget(MakeText(title, Spotlight::Font(px(15), 500), Color::Text(), true));
    words->addWidget(MakeText(text, Spotlight::Font(px(13), 400), Color::TextSoft(), true));
    row->addLayout(words, 1);
    row->addWidget(button);
    return group;
}

} // namespace SaveWidgets
