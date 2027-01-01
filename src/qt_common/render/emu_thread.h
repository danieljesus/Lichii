// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <optional>

#include <QThread>
#include "common/common_types.h"
#include "common/logging.h"
#include "common/thread.h"
#include "qt_common/render/ncz_cache_notice.h"

namespace Core {
class System;
} // namespace Core

namespace VideoCore {
enum class LoadCallbackStage;
} // namespace VideoCore

class EmuThread final : public QThread {
    Q_OBJECT

public:
    explicit EmuThread();
    ~EmuThread() override;

    NczCacheNotice ncz_cache_notice;

    /**
     * Start emulation (on new thread)
     * @warning Only call when not running!
     */
    void run() override;

    std::stop_token StopToken() const {
        return m_stop_source.get_token();
    }

    /**
     * Sets what has to finish before the first instruction of the game. Call this before start().
     */
    void SetBeforeGame(std::function<void(std::stop_token)> callback) {
        before_game = std::move(callback);
    }

    /**
     * Sets whether the emulation thread should run or not
     * @param should_run Boolean value, set the emulation thread to running if true
     * @return False if stopping prevented the transition
     */
    bool SetRunning(bool should_run) {
        std::unique_lock lk{m_should_run_mutex};
        if (m_stop_source.stop_requested()) {
            return false;
        }
        m_should_run = should_run;
        m_should_run_cv.notify_all();
        return should_run || m_should_run_cv.wait(lk, m_stop_source.get_token(),
                                                 [&] { return m_paused; });
    }

    /**
     * Check if the emulation thread is running or not
     * @return True if the emulation thread is running, otherwise false
     */
    bool IsRunning() const {
        return m_should_run;
    }

    /**
     * Requests for the emulation thread to immediately stop running
     */
    void ForceStop() {
        LOG_WARNING(Frontend, "Force stopping EmuThread");
        m_stop_source.request_stop();
    }

    /**
     * Requests that the disk shader cache be reloaded for a different title.
     */
    void RequestDiskShaderCacheReload(u64 program_id) {
        std::unique_lock run_lk{m_should_run_mutex};
        m_pending_shader_cache_title = program_id;
        m_should_run_cv.notify_one();
    }

private:
    void EmulationPaused(std::unique_lock<std::mutex>& lk);
    void EmulationResumed(std::unique_lock<std::mutex>& lk);
    void ReloadDiskShaderCache(u64 program_id);

private:
    std::stop_source m_stop_source;
    std::mutex m_should_run_mutex;
    std::condition_variable_any m_should_run_cv;
    bool m_should_run{true};
    bool m_paused{};
    std::optional<u64> m_pending_shader_cache_title;
    std::function<void(std::stop_token)> before_game;

signals:
    /**
     * Emitted when the CPU has halted execution
     *
     * @warning When connecting to this signal from other threads, make sure to specify either
     * Qt::QueuedConnection (invoke slot within the destination object's message thread) or even
     * Qt::BlockingQueuedConnection (additionally block source thread until slot returns)
     */
    void DebugModeEntered();

    /**
     * Emitted right before the CPU continues execution
     *
     * @warning When connecting to this signal from other threads, make sure to specify either
     * Qt::QueuedConnection (invoke slot within the destination object's message thread) or even
     * Qt::BlockingQueuedConnection (additionally block source thread until slot returns)
     */
    void DebugModeLeft();

    void LoadProgress(VideoCore::LoadCallbackStage stage, std::size_t value, std::size_t total);

    void ShaderCacheReloadStarted();
    void ShaderCacheReloadFinished();
};
