// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QMessageBox>

namespace PlayBuildOffer {

/// Shows the offer to build precompiled shaders without blocking the window under it: the library
/// stays usable and the main window can close. QDialog::open() would not do: it makes the box
/// window-modal whatever modality was set before.
inline void ShowWithoutBlocking(QMessageBox* box) {
    box->setWindowModality(Qt::NonModal);
    box->show();
}

} // namespace PlayBuildOffer
