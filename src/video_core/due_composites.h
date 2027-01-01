// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include "video_core/framebuffer_config.h"

namespace VideoCommon {

/// Presents whose fences were all reached, composited one at a time in the order they were
/// reached, on the thread that owns the scheduler. The thread that increments a fence's syncpoint
/// reaches it: the back for GPU fences, but a service or host1x thread for others (the nx2 video
/// decoder, the CDMA pusher), which must not record Vulkan work.
class DueComposites {
public:
    using Layers = std::vector<Tegra::FramebufferConfig>;

    /// A composite or its completion that throws is contained: `on_failure` runs once, on the
    /// thread that ran it, with the exception's message, and later presents are dropped.
    explicit DueComposites(std::function<void(std::string_view)> on_failure_ = {})
        : on_failure{std::move(on_failure_)} {}

    /// On the thread that reached the present's last fence. The owner composites what is due at
    /// once; another thread queues it and calls `hand_off`, which must have the owner call Run
    /// without waiting for it. `done` runs on the owner once the present was composited.
    template <typename Composite, typename HandOff>
    void Reached(const Layers& layers, bool owner, Composite&& composite, HandOff&& hand_off,
                 std::function<void()> done = {}) {
        {
            std::scoped_lock lk{mutex};
            if (failed) {
                return;
            }
            due.push_back({layers, std::move(done)});
        }
        if (owner) {
            Run(composite);
        } else {
            hand_off();
        }
    }

    /// Owner only: composites everything due, in order.
    template <typename Composite>
    void Run(Composite&& composite) {
        std::unique_lock lk{mutex};
        while (!failed && !due.empty()) {
            const Present present = std::move(due.front());
            due.pop_front();
            lk.unlock();
            try {
                composite(present.layers);
                if (present.done) {
                    present.done();
                }
            } catch (const std::exception& e) {
                Fail(e.what());
                return;
            } catch (...) {
                Fail("unknown exception");
                return;
            }
            lk.lock();
        }
    }

private:
    /// Called without `mutex` held: the failure handler stops emulation and may take locks.
    void Fail(std::string_view reason) {
        {
            std::scoped_lock lk{mutex};
            failed = true;
        }
        if (on_failure) {
            on_failure(reason);
        }
    }

    struct Present {
        Layers layers;
        std::function<void()> done;
    };

    std::mutex mutex;
    std::deque<Present> due;
    std::function<void(std::string_view)> on_failure;
    bool failed{};
};

} // namespace VideoCommon
