// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <utility>
#include <QFutureWatcher>
#include <QtConcurrentRun>

namespace Multiplayer {

class RoomJoin {
public:
    bool Busy() const {
        return closing || future.isRunning();
    }

    [[nodiscard]] bool Start(auto work, QFutureWatcher<void>* watcher = nullptr) {
        if (Busy()) {
            return false;
        }
        future = QtConcurrent::run(std::move(work));
        if (watcher) {
            watcher->setFuture(future);
        }
        return true;
    }

    void Close() {
        closing = true;
        future.cancel();
        future.waitForFinished();
    }

private:
    QFuture<void> future;
    bool closing = false;
};

} // namespace Multiplayer
