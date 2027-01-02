// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <set>

namespace Kernel {
class KernelCore;
}

namespace Service {
class Event;
}

namespace Service::VI {

class DisplayList;

class VsyncManager {
public:
    explicit VsyncManager();
    ~VsyncManager();

    void SignalVsync(Kernel::KernelCore& kernel);
    bool LinkVsyncEvent(Event* event) {
        std::scoped_lock lk{m_lock};
        return m_vsync_events.insert(event).second;
    }
    /// The event isn't signalled any more once this returns, and may be destroyed.
    bool UnlinkVsyncEvent(Event* event) {
        std::scoped_lock lk{m_lock};
        return m_vsync_events.erase(event) != 0;
    }

private:
    /// Held while the events are signalled. Linking and unlinking do not use the kernel under it.
    std::mutex m_lock;
    std::set<Event*> m_vsync_events;
};

} // namespace Service::VI
