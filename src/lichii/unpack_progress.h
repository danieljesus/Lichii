// SPDX-FileCopyrightText: Copyright 2027 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <QElapsedTimer>

#include "common/common_types.h"
#include "core/crypto/ncz_decompressor.h"

class QProgressDialog;
class QWidget;

/// While it lives, the window thread answers the desktop and shows how far it is whenever it waits
/// for a solid NSZ or XCZ. Reaching a game's program there can take minutes, and desktops offer to
/// end a program whose window doesn't answer for a few seconds.
class UnpackProgress {
public:
    /// `closing` tells whether Lichii is being closed, which cancels too.
    explicit UnpackProgress(QWidget* parent, std::function<bool()> closing = {});
    ~UnpackProgress();

    bool Cancelled() const {
        return cancelled;
    }

private:
    bool Update(u64 decoded, u64 needed);

    QWidget* const parent;
    const std::function<bool()> closing;
    std::unique_ptr<QProgressDialog> dialog;
    QElapsedTimer waiting;
    QElapsedTimer shown;
    bool cancelled{};
    const Core::Crypto::SolidDecodeProgress progress;
};
