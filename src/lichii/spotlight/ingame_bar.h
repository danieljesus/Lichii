// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QStatusBar>

class QLabel;

namespace Spotlight {

class BarChip;
class BarMetrics;
class ConfigurationStatus;
class ShaderChip;

/// The bottom bar of a windowed game (Paper 14YT-0); it replaces the status bar while a game runs.
/// It reports status, and its console mode and FPS readouts toggle what they show. The running
/// title bar's menus hold the other controls.
class InGameBar final : public QStatusBar {
    Q_OBJECT

public:
    static constexpr int Height = 36;
    static constexpr int CollapsedHeight = 16;

    explicit InGameBar(QWidget* parent);
    void SetConfiguration(const QString& renderer, const QString& mode, const QString& path,
                          const QString& tooltip);
    static QString FrameTimeDetail(double frame_ms);
    void SetStats(double game_fps, double generated_fps, double frame_ms, bool at_target,
                  const QString& details);
    void SetSpeedStatus(const QString& description);
    void SetConsoleModeEnabled(bool enabled);
    void SetSpeedLimit(bool limited, bool can_change);
    /// Collapsed, the bar is a 6 px strip with a handle (bar-states 15AJ-0); a click expands it.
    void SetCollapsed(bool collapsed);
    /// Grows the expanded bar past its base height, with its row centred, to take up letterboxing.
    void SetExtraHeight(int extra);
    ShaderChip* Shaders() const {
        return shaders;
    }

signals:
    void ExpandRequested();
    void ConsoleModeToggleRequested();
    void SpeedLimitToggleRequested();

protected:
    void paintEvent(QPaintEvent*) override;
    void resizeEvent(QResizeEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;

private:
    QWidget* contents;
    ConfigurationStatus* configuration;
    ShaderChip* shaders;
    BarChip* speed;
    QLabel* notice;
    BarMetrics* metrics;
    bool collapsed = false;
    int extra_height = 0;
};

} // namespace Spotlight
