// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/spotlight/ingame_bar.h"

#include <algorithm>
#include <cmath>
#include <QAbstractButton>
#include <QCoreApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QRegularExpression>

#include "lichii/spotlight/nextendo_live.h"
#include "lichii/spotlight/shader_chip.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {

/// A pill in the bar that acts on a click. It never takes focus from the game by mouse, and while
/// disabled it is a plain readout.
class BarButton : public QAbstractButton {
public:
    explicit BarButton(QWidget* parent) : QAbstractButton(parent) {
        setFixedHeight(26);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::TabFocus);
        setAttribute(Qt::WA_Hover);
    }

    QSize sizeHint() const override {
        return size();
    }

protected:
    static constexpr int Padding = 11;

    void changeEvent(QEvent* event) override {
        if (event->type() == QEvent::EnabledChange) {
            setCursor(isEnabled() ? Qt::PointingHandCursor : Qt::ArrowCursor);
        }
        QAbstractButton::changeEvent(event);
    }

    void PaintPill(QPainter& painter) const {
        if (!isEnabled()) {
            return;
        }
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(HasKeyboardFocus(this) || isChecked() ? QPen(Color::Accent()) : Qt::NoPen);
        painter.setBrush(isDown()       ? Color::Control()
                         : underMouse() ? Color::ControlHover()
                         : isChecked()  ? Color::AccentSoft()
                                        : Color::Fill());
        const qreal radius = Radius::Pill(height() - 1);
        painter.drawRoundedRect(QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
    }
};

class ModeButton final : public BarButton {
public:
    explicit ModeButton(QWidget* parent) : BarButton(parent) {
        setFont(Font(12, 600));
    }

    void SetMode(const QString& mode) {
        setText(mode);
        // Both modes take the same width, so the button stays under the pointer.
        int widest = fontMetrics().horizontalAdvance(mode);
        for (const char* name : {"Docked", "Handheld"}) {
            widest = std::max(widest, fontMetrics().horizontalAdvance(
                                          QCoreApplication::translate("MainWindow", name)));
        }
        setFixedWidth(widest + 2 * Padding);
        setAccessibleName(InGameBar::tr("Console mode: %1").arg(mode));
        UpdateToolTip();
        update();
    }

protected:
    void changeEvent(QEvent* event) override {
        if (event->type() == QEvent::EnabledChange) {
            UpdateToolTip();
        }
        BarButton::changeEvent(event);
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        PaintPill(painter);
        painter.setPen(Color::Text());
        painter.drawText(rect(), Qt::AlignCenter, text());
    }

private:
    void UpdateToolTip() {
        setToolTip(isEnabled() ? accessibleName() + QLatin1Char('\n') +
                                     InGameBar::tr("Click to switch between Docked and Handheld")
                               : accessibleName());
    }
};

/// "Vulkan [Docked] Emulated GPU". Only the console mode is a button.
class ConfigurationStatus final : public QWidget {
public:
    explicit ConfigurationStatus(QWidget* parent) : QWidget(parent), mode(new ModeButton(this)) {
        setFixedHeight(26);
        setFont(Font(12, 600));
    }

    ModeButton* Mode() const {
        return mode;
    }

    QSize sizeHint() const override {
        return {PathLeft() + fontMetrics().horizontalAdvance(path), height()};
    }

    void Set(const QString& renderer_, const QString& mode_, const QString& path_,
             const QString& tooltip) {
        renderer = renderer_;
        path = path_;
        mode->SetMode(mode_);
        mode->move(TextLeft + fontMetrics().horizontalAdvance(renderer) + Gap, 0);
        const QString summary = path.isEmpty()
                                    ? InGameBar::tr("%1 · %2").arg(renderer, mode_)
                                    : InGameBar::tr("%1 · %2 · %3").arg(renderer, mode_, path);
        setToolTip(tooltip.isEmpty() ? summary : summary + QLatin1Char('\n') + tooltip);
        updateGeometry();
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(Color::Success());
        painter.drawEllipse(QRect{8, 9, 8, 8});
        painter.setPen(Color::Text());
        painter.drawText(QRect{TextLeft, 0, mode->x() - TextLeft, height()}, Qt::AlignVCenter,
                         renderer);
        const QRect bounds{PathLeft(), 0, width() - PathLeft(), height()};
        painter.drawText(bounds, Qt::AlignVCenter,
                         fontMetrics().elidedText(path, Qt::ElideRight, bounds.width()));
    }

private:
    static constexpr int TextLeft = 22;
    static constexpr int Gap = 8;

    int PathLeft() const {
        return mode->geometry().right() + 1 + Gap;
    }

    ModeButton* mode;
    QString renderer;
    QString path;
};

class BarChip final : public QWidget {
public:
    BarChip(QString icon, const QColor& ink_, QWidget* parent)
        : QWidget(parent), icon_name(std::move(icon)), ink(ink_) {
        setFixedHeight(26);
    }

    QString Text() const {
        return text;
    }

    void SetText(QString value) {
        text = std::move(value);
        setFixedWidth(10 + 16 + 6 + QFontMetrics(Font(12, 700)).horizontalAdvance(text) + 10);
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(Color::Fill());
        painter.drawRoundedRect(QRectF(rect()), 13, 13);
        painter.drawPixmap(10, 5, IconPixmap(icon_name, 16, ink, devicePixelRatioF()));
        painter.setFont(Font(12, 700));
        painter.setPen(ink);
        painter.drawText(QRect{32, 0, width() - 32, height()}, Qt::AlignVCenter, text);
    }

private:
    QString icon_name;
    QColor ink;
    QString text;
};

/// "60 → 120 FPS · 16.6 ms", painted so that a stats update only repaints. A click toggles the
/// speed limit; it is checked while the limit is off.
class BarMetrics final : public BarButton {
public:
    explicit BarMetrics(QWidget* parent) : BarButton(parent) {
        setCheckable(true);
        UpdateToolTip();
    }

    void SetDetails(const QString& details_) {
        details = details_;
        UpdateToolTip();
    }

    void SetUnlocked(bool unlocked) {
        setChecked(unlocked);
        UpdateToolTip();
    }

    void Set(QString game, QString shown, QString time, bool at_target) {
        if (game == game_text && shown == shown_text && time == time_text &&
            at_target == on_target) {
            return;
        }
        game_text = std::move(game);
        shown_text = std::move(shown);
        time_text = std::move(time);
        on_target = at_target;
        const int width = Width();
        if (width != this->width()) {
            setFixedWidth(width);
        }
        update();
    }

protected:
    // The caller reports the real state, which a click alone does not decide.
    void nextCheckState() override {}

    void changeEvent(QEvent* event) override {
        BarButton::changeEvent(event);
        if (event->type() == QEvent::EnabledChange) {
            UpdateToolTip();
        }
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        PaintPill(painter);
        int x = (width() - TextWidth(game_text, shown_text, time_text)) / 2;
        const auto span = [&](const QString& text, const QFont& font, const QColor& ink) {
            painter.setFont(font);
            painter.setPen(ink);
            const int advance = QFontMetrics(font).horizontalAdvance(text);
            painter.drawText(QRect{x, 0, advance + 1, height()}, Qt::AlignVCenter, text);
            x += advance + 5;
        };
        span(shown_text.isEmpty() ? InGameBar::tr("%1 FPS").arg(game_text) : game_text,
             Font(13, 700), on_target ? Color::Success() : Color::Text());
        if (!shown_text.isEmpty()) {
            span(QStringLiteral("→"), Font(12, 600), Color::TextSecondary());
            span(InGameBar::tr("%1 FPS").arg(shown_text), Font(13, 700), Color::Text());
        }
        span(QStringLiteral("·"), Font(12, 600), Color::TextSecondary());
        span(time_text, Font(13, 600), Color::TextSecondary());
    }

private:
    void UpdateToolTip() {
        const QString action = isChecked() ? InGameBar::tr("Click to limit the FPS again")
                                           : InGameBar::tr("Click to unlock the FPS");
        setAccessibleName(isChecked() ? InGameBar::tr("FPS unlocked")
                                      : InGameBar::tr("FPS limited"));
        setToolTip(!isEnabled()        ? details
                   : details.isEmpty() ? action
                                       : action + QLatin1Char('\n') + details);
    }

    /// Digits all count as a wide one, so that the button does not resize with every sample.
    int Width() const {
        const auto wide = [](QString text) {
            return text.replace(QRegularExpression(QStringLiteral("[0-9]")), QStringLiteral("0"));
        };
        return std::max(TextWidth(game_text, shown_text, time_text),
                        TextWidth(wide(game_text), wide(shown_text), wide(time_text))) +
               2 * Padding;
    }

    static int TextWidth(const QString& game, const QString& shown, const QString& time) {
        const QFontMetrics bold(Font(13, 700));
        const QFontMetrics small(Font(12, 600));
        const int tail = 5 + small.horizontalAdvance(QStringLiteral("·")) + 5 +
                         QFontMetrics(Font(13, 600)).horizontalAdvance(time);
        if (shown.isEmpty()) {
            return bold.horizontalAdvance(InGameBar::tr("%1 FPS").arg(game)) + tail;
        }
        return bold.horizontalAdvance(game) + 5 + small.horizontalAdvance(QStringLiteral("→")) + 5 +
               bold.horizontalAdvance(InGameBar::tr("%1 FPS").arg(shown)) + tail;
    }

    QString game_text;
    QString shown_text;
    QString time_text;
    QString details;
    bool on_target = false;
};

InGameBar::InGameBar(QWidget* parent) : QStatusBar(parent), contents(new QWidget(this)) {
    setStyleSheet(QStringLiteral("QWidget { background: transparent; }"));
    setFixedHeight(Height);
    setSizeGripEnabled(false);
    auto* layout = new QHBoxLayout(contents);
    layout->setContentsMargins(6, 1, 6, 0);
    layout->setSpacing(8);

    configuration = new ConfigurationStatus(contents);
    connect(configuration->Mode(), &QAbstractButton::clicked, this,
            &InGameBar::ConsoleModeToggleRequested);
    layout->addWidget(configuration);

    shaders = new ShaderChip(contents);
    layout->addWidget(shaders);

    speed = new BarChip(QStringLiteral("lightning"), Color::Info(), contents);
    speed->hide();
    layout->addWidget(speed);

    layout->addWidget(new NextendoGameChip(this));

    notice = new QLabel(contents);
    notice->setFont(Font(12));
    notice->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    notice->setTextFormat(Qt::PlainText);
    notice->setProperty("spotlightInk", QStringLiteral("secondary"));
    layout->addWidget(notice, 1);
    connect(this, &QStatusBar::messageChanged, this, [this](const QString& message) {
        notice->setToolTip(message);
        notice->setText(notice->fontMetrics().elidedText(message, Qt::ElideRight, notice->width()));
    });

    metrics = new BarMetrics(contents);
    connect(metrics, &QAbstractButton::clicked, this, &InGameBar::SpeedLimitToggleRequested);
    layout->addWidget(metrics);
    layout->addSpacing(4);
}

void InGameBar::SetConfiguration(const QString& renderer, const QString& mode, const QString& path,
                                 const QString& tooltip) {
    configuration->Set(renderer, mode, path, tooltip);
}

void InGameBar::SetConsoleModeEnabled(bool enabled) {
    configuration->Mode()->setEnabled(enabled);
}

void InGameBar::SetSpeedLimit(bool limited, bool can_change) {
    metrics->setEnabled(can_change);
    metrics->SetUnlocked(!limited);
}

static bool HasFrameTime(double frame_ms) {
    return std::isfinite(frame_ms) && frame_ms > 0;
}

QString InGameBar::FrameTimeDetail(double frame_ms) {
    if (!HasFrameTime(frame_ms)) {
        return {};
    }
    return QCoreApplication::translate("MainWindow", "Frame: %1 ms").arg(frame_ms, 0, 'f', 2);
}

void InGameBar::SetStats(double fps, double generated, double frame_ms, bool at_target,
                         const QString& details) {
    const bool fg = std::isfinite(fps) && std::isfinite(generated) && generated >= 0.5;
    metrics->Set(std::isfinite(fps) ? QString::number(fps, 'f', 0) : QStringLiteral("—"),
                 fg ? QString::number(fps + generated, 'f', 0) : QString{},
                 HasFrameTime(frame_ms) ? tr("%1 ms").arg(frame_ms, 0, 'f', 1)
                                        : QStringLiteral("—"),
                 at_target);
    metrics->SetDetails(details);
}

void InGameBar::SetSpeedStatus(const QString& description) {
    if (speed->Text() != description) {
        speed->SetText(description);
    }
    speed->setVisible(!description.isEmpty());
}

void InGameBar::SetCollapsed(bool collapsed_) {
    if (collapsed == collapsed_) {
        return;
    }
    collapsed = collapsed_;
    contents->setVisible(!collapsed);
    setFixedHeight(collapsed ? CollapsedHeight : Height + extra_height);
    setCursor(collapsed ? Qt::PointingHandCursor : Qt::ArrowCursor);
    setToolTip(collapsed ? tr("Show the bar") : QString{});
    update();
}

void InGameBar::SetExtraHeight(int extra) {
    extra_height = extra;
    if (!collapsed) {
        setFixedHeight(Height + extra_height);
    }
}

void InGameBar::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    const QColor border = Color::Divider();
    if (!collapsed) {
        painter.fillRect(rect(), Color::Panel());
        painter.fillRect(QRect{0, 0, width(), 1}, border);
        return;
    }
    painter.fillRect(rect(), Color::Window());
    painter.fillRect(QRect{0, 10, width(), 6}, Color::Panel());
    painter.fillRect(QRect{0, 10, width(), 1}, border);
    painter.setRenderHint(QPainter::Antialiasing);
    const QRectF handle{(width() - 48) / 2 + 0.5, 0.5, 47, 20};
    QPainterPath tab;
    tab.addRoundedRect(handle, 6, 6);
    painter.setClipRect(QRect{0, 0, width(), 11});
    painter.setPen(QPen(border, 1));
    painter.setBrush(Color::Panel());
    painter.drawPath(tab);
}

void InGameBar::mousePressEvent(QMouseEvent* event) {
    if (collapsed && event->button() == Qt::LeftButton) {
        emit ExpandRequested();
        return;
    }
    QStatusBar::mousePressEvent(event);
}

void InGameBar::resizeEvent(QResizeEvent* event) {
    QStatusBar::resizeEvent(event);
    contents->setGeometry(rect());
    notice->setText(
        notice->fontMetrics().elidedText(currentMessage(), Qt::ElideRight, notice->width()));
}

} // namespace Spotlight
