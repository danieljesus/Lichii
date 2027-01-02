// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QWidget>

#include "common/common_types.h"
#include "lichii/game/common.h"
#include "lichii/spotlight/big_picture.h"

class QHBoxLayout;
class QLabel;

namespace Spotlight {

class CircleButton;
class NextendoGameLine;
class PillButton;
class SaveLine;

class Hero final : public QWidget {
    Q_OBJECT

public:
    static constexpr int MinimumHeight = 164;
    static constexpr int MaximumHeight = 420;

    explicit Hero(QWidget* parent = nullptr);
    void SetGame(const QString& name, Lichii::LibraryPlatform platform, u64 seconds,
                 u64 program_id, const QString& game_version);
    void SetEmpty(bool has_library, bool filtered);
    /// The line next to Play about the save's last backup. An empty text hides it.
    void SetSave(const QString& text, const QString& icon, const QColor& tint);
    void SetFormFactor(BigPictureFormFactor factor, qreal tv_scale = 1.0);
    /// Keeps the title clear of the box art, which the launcher paints at BoxArtRect().
    void SetBoxArt(bool shown);
    /// Null where the hero is too narrow for it.
    QRectF BoxArtRect() const;

signals:
    void PlayRequested();
    void MenuRequested(const QPoint& position);
    void SavesRequested();
    void AddDirectoryRequested();
    /// The user dragged the bottom edge; height is the banner height the drag asks for.
    void HeightDragged(int height);
    void HeightReset();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

private:
    void SetTitle(const QString& text);
    void UpdateTitle();
    void UpdateDetails();

    QWidget* details;
    QLabel* platform;
    QLabel* playtime;
    QLabel* version;
    NextendoGameLine* online;
    QLabel* title;
    PillButton* play;
    CircleButton* menu;
    PillButton* add;
    SaveLine* save;
    QWidget* grip;
    QHBoxLayout* metadata_row = nullptr;
    QHBoxLayout* buttons_row = nullptr;
    QString title_text;
    bool has_game = false;
    bool compact = false;
    bool box_art = false;
    BigPictureFormFactor form_factor = BigPictureFormFactor::Desktop;
    qreal tv_scale = 1.0;
};

} // namespace Spotlight
