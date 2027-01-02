// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__OPENORBIS__)

#include <array>
#include <cerrno>
#include <memory>
#include <thread>

#include <pthread.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/common_types.h"
#include "common/signal_stack.h"

namespace {

stack_t Current() {
    stack_t current{};
    sigaltstack(nullptr, &current);
    return current;
}

bool IsInstalled(const stack_t& stack) {
    return (stack.ss_flags & SS_DISABLE) == 0;
}

/// Some C libraries and sanitizers give each thread a signal stack.
void RemoveSignalStack() {
    stack_t none{};
    none.ss_flags = SS_DISABLE;
    sigaltstack(&none, nullptr);
}

// What the child process ends with
constexpr int Handled = 42;
constexpr int NoThread = 43;
constexpr int NotUsedUp = 44;
constexpr size_t OtherSize = 64 * 1024; ///< Of a stack that is not Common's

/// Holds the thread_locals too, hundreds of KiB in this program.
constexpr size_t ThreadStackSize = 2 * 1024 * 1024;

int UseUpStack(size_t used);
/// Called through this, so that the compiler can't make a loop of the recursion.
int (*volatile use_up_stack)(size_t) = UseUpStack;

int UseUpStack(size_t used) {
    // An index the compiler doesn't know, so that it keeps all of the array
    volatile char frame[1024];
    volatile size_t index = used % sizeof(frame);
    frame[index] = 1;
    // Ends if the stack turns out larger than asked for
    return used > 8 * ThreadStackSize ? 0 : use_up_stack(used + sizeof(frame)) + frame[index];
}

/// Uses up the stack of a thread that is not the first, and ends the process.
[[noreturn]] void RunOutOfStack(bool install) {
    alarm(30); // SIGALRM ends the process if it hangs
    const rlimit no_core{};
    setrlimit(RLIMIT_CORE, &no_core);
    struct sigaction action{};
    action.sa_handler = [](int) { _exit(Handled); };
    action.sa_flags = SA_ONSTACK;
    sigaction(SIGSEGV, &action, nullptr);
    sigaction(SIGBUS, &action, nullptr);
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, ThreadStackSize);
    pthread_t thread;
    const int made = pthread_create(
        &thread, &attributes,
        [](void* installs) -> void* {
            RemoveSignalStack();
            if (installs != nullptr) {
                Common::InstallSignalStack();
            }
            use_up_stack(0);
            return nullptr;
        },
        install ? &thread : nullptr);
    if (made != 0) {
        _exit(NoThread);
    }
    pthread_join(thread, nullptr);
    _exit(NotUsedUp);
}

} // Anonymous namespace

TEST_CASE("A signal handler runs in a thread whose stack is used up", "[common][signal_stack]") {
    // Without a signal stack the process ends before the handler runs.
    const bool install = GENERATE(true, false);
    CAPTURE(install);
    const pid_t child = fork();
    if (child == 0) {
        RunOutOfStack(install);
    }
    REQUIRE(child > 0);
    int status{};
    pid_t reaped;
    do {
        reaped = waitpid(child, &status, 0);
    } while (reaped < 0 && errno == EINTR);
    REQUIRE(reaped == child);
    CAPTURE(status);
    if (install) {
        REQUIRE(WIFEXITED(status));
        CHECK(WEXITSTATUS(status) == Handled);
    } else {
        REQUIRE(WIFSIGNALED(status));
        CHECK(WTERMSIG(status) != SIGALRM);
#ifdef __linux__
        CHECK(WTERMSIG(status) == SIGSEGV);
#endif
    }
}

TEST_CASE("A signal stack is the thread's own and goes with it", "[common][signal_stack]") {
    /// Installs a stack over the one there, as ArmNce does.
    struct Nested {
        Nested() {
            stack_t stack{};
            stack.ss_sp = memory.get();
            stack.ss_size = OtherSize;
            sigaltstack(&stack, &previous);
        }
        ~Nested() {
            sigaltstack(&previous, nullptr);
        }
        std::unique_ptr<u8[]> memory{new u8[OtherSize]};
        stack_t previous{};
    };
    /// Sees what is left when the thread_locals made after it are gone.
    struct Last {
        ~Last() {
            *left = Current();
        }
        stack_t* left{};
    };
    const bool nested = GENERATE(true, false);
    CAPTURE(nested);
    stack_t before{}, installed{}, again{}, over{}, left{};
    const void* other_memory = nullptr;
    std::thread{[&] {
        thread_local Last last;
        last.left = &left;
        RemoveSignalStack();
        before = Current();
        Common::InstallSignalStack();
        installed = Current();
        Common::InstallSignalStack();
        again = Current();
        if (nested) {
            thread_local Nested other;
            other_memory = other.memory.get();
            over = Current();
        }
    }}.join();
    CHECK_FALSE(IsInstalled(before));
    CHECK(IsInstalled(installed));
    CHECK(again.ss_sp == installed.ss_sp);
    CHECK(over.ss_sp == other_memory);
    CHECK_FALSE(IsInstalled(left));
}

TEST_CASE("A signal stack that a thread already has is kept", "[common][signal_stack]") {
    // One installed before, and one installed over ours that is never taken away, as dynarmic's
    const bool before = GENERATE(true, false);
    CAPTURE(before);
    static std::array<u8, OtherSize> memory;
    struct Last {
        ~Last() {
            *left = Current();
            // AddressSanitizer unmaps the one that it finds when the thread ends.
            RemoveSignalStack();
        }
        stack_t* left{};
    };
    stack_t installed{}, left{};
    std::thread{[&] {
        thread_local Last last;
        last.left = &left;
        RemoveSignalStack();
        if (!before) {
            Common::InstallSignalStack();
        }
        stack_t stack{};
        stack.ss_sp = memory.data();
        stack.ss_size = memory.size();
        sigaltstack(&stack, nullptr);
        if (before) {
            Common::InstallSignalStack();
        }
        installed = Current();
    }}.join();
    CHECK(installed.ss_sp == memory.data());
    CHECK(left.ss_sp == memory.data());
}

#endif
