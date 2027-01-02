// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <utility>
#include <QCoreApplication>
#include <QProgressDialog>

#include "lichii/unpack_progress.h"

namespace {
constexpr qint64 ShowAfterMs = 400;
constexpr qint64 UpdateEveryMs = 30;
} // namespace

UnpackProgress::UnpackProgress(QWidget* parent_, std::function<bool()> closing_)
    : parent{parent_}, closing{std::move(closing_)},
      progress{[this](u64 decoded, u64 needed) { return Update(decoded, needed); }} {}

UnpackProgress::~UnpackProgress() = default;

bool UnpackProgress::Update(u64 decoded, u64 needed) {
    if (!waiting.isValid()) {
        waiting.start();
    }
    if (waiting.elapsed() < ShowAfterMs || (dialog && shown.elapsed() < UpdateEveryMs)) {
        return true;
    }
    if (!dialog) {
        dialog = std::make_unique<QProgressDialog>(
            QCoreApplication::translate("UnpackProgress", "Unpacking the game…"),
            QCoreApplication::translate("UnpackProgress", "Cancel"), 0, 100, parent);
        dialog->setWindowModality(Qt::ApplicationModal);
        dialog->setAutoClose(false);
        dialog->setAutoReset(false);
        dialog->show();
    }
    // It handles events itself when the value changes.
    dialog->setValue(static_cast<int>(decoded * 100 / needed));
    QCoreApplication::processEvents();
    shown.start();
    cancelled = dialog->wasCanceled() || (closing && closing());
    if (cancelled) {
        dialog.reset();
    }
    return !cancelled;
}
