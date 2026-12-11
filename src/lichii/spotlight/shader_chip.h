// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QAbstractButton>

class QLabel;

namespace Spotlight {

class ToggleSwitch;

/// The bottom bar's "Shaders 12" chip and its popover.
class ShaderChip final : public QAbstractButton {
    Q_OBJECT

public:
    explicit ShaderChip(QWidget* parent);
    void SetProgress(int building, int remaining);
    /// Precompiled shaders prepared in the background: shown with `label` and `tooltip` while
    /// nothing builds. An empty label means none are being prepared.
    void SetPreparation(const QString& label, const QString& tooltip);
    void SetPrecompile(bool enabled, bool checked);
    QSize sizeHint() const override;

signals:
    void AboutToOpen();
    void PrecompileChanged(bool checked);
    void ShaderSettingsRequested();

protected:
    void paintEvent(QPaintEvent*) override;
    void enterEvent(QEnterEvent*) override;
    void leaveEvent(QEvent*) override;

private:
    void Open();
    void Refresh();
    int building_count = 0;
    int remaining_count = 0;
    QString preparation_label;
    QString preparation_tooltip;
    QWidget* popup;
    QLabel* summary;
    ToggleSwitch* precompile;
};

} // namespace Spotlight
