// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <QColor>
#include <QImage>
#include <QPixmap>
#include <QPointer>
#include <QTimer>
#include <QVariantAnimation>
#include <QWidget>

#include "common/common_types.h"

namespace Loader {
class AppLoader;
}
namespace VideoCore {
enum class LoadCallbackStage;
}
class QAbstractButton;
class QAction;
class QMessageBox;

class LoadingScreen : public QWidget {
    Q_OBJECT

public:
    explicit LoadingScreen(QWidget* parent = nullptr);
    ~LoadingScreen() override;

    void Prepare(Loader::AppLoader& loader, QString game_title = {}, QString game_version = {});
    void SetCancelAction(QAction* action);
    void SetBigPictureMode(bool enabled);
    void Clear();
    void OnLoadProgress(VideoCore::LoadCallbackStage stage, std::size_t value, std::size_t total);
    void OnLoadComplete();

signals:
    void Hidden();

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

private:
    QRect ContentRect() const;
    void LayoutButtons();
    void StartFinishing();
    QString FinishingText() const;
    void UpdateBackdrop();
    /// Precompiled shader preparation: asks how to go on before skipping it (three choices).
    void ConfirmSkipPreparation();

    VideoCore::LoadCallbackStage stage;
    std::size_t current = 0;
    std::size_t total = 0;
    QPixmap icon;
    QPixmap art;
    QImage hero_art;
    QColor tint;
    u64 program_id = 0;
    QPixmap backdrop;
    // The Scrim colour the backdrop was painted with.
    QColor backdrop_scrim;
    QString title;
    QString version;
    QString estimate;
    /// Set once a Skip waits for the shaders already being prepared, or the core reports such a
    /// wait (LoadCallbackStage::PrecompiledFinishing, also after Cancel): from then until the
    /// stage changes, the count of those still running takes the estimate's place
    /// (FinishingText), once the wait has lasted LoadingFinishing::ShowAfter.
    bool finishing = false;
    std::chrono::steady_clock::time_point finishing_since;
    std::size_t finishing_running = 0;
    /// Shows the count when the wait reaches LoadingFinishing::ShowAfter
    QTimer finishing_reveal;
    bool switch2 = false;
    bool precompile_requested = false;
    QAbstractButton* skip_button = nullptr;
    QPointer<QMessageBox> skip_confirm;
    QAbstractButton* cancel_button = nullptr;
    QAction* cancel_action = nullptr;
    QTimer repaint;
    // Paints the backdrop again once a resize has settled; until then the old one is stretched.
    QTimer backdrop_settle;
    QVariantAnimation fade;
    std::chrono::steady_clock::time_point slow_shader_start{};
    std::chrono::steady_clock::time_point previous_time{};
    std::size_t slow_shader_first_value = 0;
};
