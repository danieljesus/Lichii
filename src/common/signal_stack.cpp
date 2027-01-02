// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/signal_stack.h"

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__OPENORBIS__)
#define HAS_SIGNAL_STACK
#include <cerrno>
#include <cstring>
#include <memory>

#include <signal.h>

#include "common/common_types.h"
#include "common/logging.h"
#endif

namespace Common {

#ifdef HAS_SIGNAL_STACK
namespace {

constexpr size_t StackSize = 128 * 1024;

class SignalStack {
public:
    SignalStack() {
        stack_t current{};
        if (sigaltstack(nullptr, &current) != 0 || (current.ss_flags & SS_DISABLE) == 0) {
            return;
        }
        // Left uninitialized: only a handler uses it.
        memory = std::make_unique_for_overwrite<u8[]>(StackSize);
        stack_t stack{};
        stack.ss_sp = memory.get();
        stack.ss_size = StackSize;
        if (sigaltstack(&stack, nullptr) != 0) {
            LOG_ERROR(Common, "Could not install a signal stack: {}", std::strerror(errno));
            memory.reset();
        }
    }

    ~SignalStack() {
        stack_t current{};
        // One installed over it since then, and not taken away, is not ours to remove.
        if (!memory || sigaltstack(nullptr, &current) != 0 || current.ss_sp != memory.get()) {
            return;
        }
        stack_t none{};
        none.ss_flags = SS_DISABLE;
        sigaltstack(&none, nullptr);
    }

    SignalStack(const SignalStack&) = delete;
    SignalStack& operator=(const SignalStack&) = delete;

private:
    std::unique_ptr<u8[]> memory;
};

} // Anonymous namespace
#endif

void InstallSignalStack() {
#ifdef HAS_SIGNAL_STACK
    // Made first and so destroyed last: one that a thread_local installs over it later, and puts
    // back when the thread ends (ArmNce's), is gone by then.
    thread_local const SignalStack stack;
#endif
}

} // namespace Common
