// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include "common/container/unordered_map.h"
#include <vector>

#include <catch2/catch_test_macros.hpp>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "common/common_types.h"
#include "common/fiber.h"

namespace Common {

class ThreadIds {
public:
    void Register(u32 id) {
        const auto thread_id = std::this_thread::get_id();
        std::scoped_lock lock{mutex};
        if (ids.contains(thread_id)) {
            throw std::logic_error{"Registering the same thread twice"};
        }
        ids.emplace(thread_id, id);
    }

    [[nodiscard]] u32 Get() const {
        std::scoped_lock lock{mutex};
        return ids.at(std::this_thread::get_id());
    }

private:
    mutable std::mutex mutex;
    ::Common::unordered_map<std::thread::id, u32> ids;
};

class TestControl1 {
public:
    TestControl1() = default;

    void DoWork() {
        const u32 id = thread_ids.Get();
        u32 value = items[id];
        for (u32 i = 0; i < id; i++) {
            value++;
        }
        results[id] = value;
        Fiber::YieldTo(work_fibers[id], *thread_fibers[id]);
    }

    void ExecuteThread(u32 id);

    ThreadIds thread_ids;
    std::vector<std::shared_ptr<Common::Fiber>> thread_fibers;
    std::vector<std::shared_ptr<Common::Fiber>> work_fibers;
    std::vector<u32> items;
    std::vector<u32> results;
};

void TestControl1::ExecuteThread(u32 id) {
    thread_ids.Register(id);
    auto thread_fiber = Fiber::ThreadToFiber();
    thread_fibers[id] = thread_fiber;
    work_fibers[id] = std::make_shared<Fiber>([this] { DoWork(); });
    items[id] = rand() % 256;
    Fiber::YieldTo(thread_fibers[id], *work_fibers[id]);
    thread_fibers[id]->Exit();
}

/** This test checks for fiber setup configuration and validates that fibers are
 *  doing all the work required.
 */
TEST_CASE("Fibers::Setup", "[common]") {
    constexpr std::size_t num_threads = 7;
    TestControl1 test_control{};
    test_control.thread_fibers.resize(num_threads);
    test_control.work_fibers.resize(num_threads);
    test_control.items.resize(num_threads, 0);
    test_control.results.resize(num_threads, 0);
    std::vector<std::thread> threads;
    for (u32 i = 0; i < num_threads; i++) {
        threads.emplace_back([&test_control, i] { test_control.ExecuteThread(i); });
    }
    for (u32 i = 0; i < num_threads; i++) {
        threads[i].join();
    }
    for (u32 i = 0; i < num_threads; i++) {
        REQUIRE(test_control.items[i] + i == test_control.results[i]);
    }
}

class TestControl2 {
public:
    TestControl2() = default;

    void DoWork1() {
        trap2 = false;
        while (trap.load())
            ;
        for (u32 i = 0; i < 12000; i++) {
            value1 += i;
        }
        Fiber::YieldTo(fiber1, *fiber3);
        const u32 id = thread_ids.Get();
        assert1 = id == 1;
        value2 += 5000;
        Fiber::YieldTo(fiber1, *thread_fibers[id]);
    }

    void DoWork2() {
        while (trap2.load())
            ;
        value2 = 2000;
        trap = false;
        Fiber::YieldTo(fiber2, *fiber1);
        assert3 = false;
    }

    void DoWork3() {
        const u32 id = thread_ids.Get();
        assert2 = id == 0;
        value1 += 1000;
        Fiber::YieldTo(fiber3, *thread_fibers[id]);
    }

    void ExecuteThread(u32 id);

    void CallFiber1() {
        const u32 id = thread_ids.Get();
        Fiber::YieldTo(thread_fibers[id], *fiber1);
    }

    void CallFiber2() {
        const u32 id = thread_ids.Get();
        Fiber::YieldTo(thread_fibers[id], *fiber2);
    }

    void Exit();

    bool assert1{};
    bool assert2{};
    bool assert3{true};
    u32 value1{};
    u32 value2{};
    std::atomic<bool> trap{true};
    std::atomic<bool> trap2{true};
    ThreadIds thread_ids;
    std::vector<std::shared_ptr<Common::Fiber>> thread_fibers;
    std::shared_ptr<Common::Fiber> fiber1;
    std::shared_ptr<Common::Fiber> fiber2;
    std::shared_ptr<Common::Fiber> fiber3;
};

void TestControl2::ExecuteThread(u32 id) {
    thread_ids.Register(id);
    auto thread_fiber = Fiber::ThreadToFiber();
    thread_fibers[id] = thread_fiber;
}

void TestControl2::Exit() {
    const u32 id = thread_ids.Get();
    thread_fibers[id]->Exit();
}

/** This test checks for fiber thread exchange configuration and validates that fibers are
 *  that a fiber has been successfully transferred from one thread to another and that the TLS
 *  region of the thread is kept while changing fibers.
 */
TEST_CASE("Fibers::InterExchange", "[common]") {
    TestControl2 test_control{};
    test_control.thread_fibers.resize(2);
    test_control.fiber1 = std::make_shared<Fiber>([&test_control] { test_control.DoWork1(); });
    test_control.fiber2 = std::make_shared<Fiber>([&test_control] { test_control.DoWork2(); });
    test_control.fiber3 = std::make_shared<Fiber>([&test_control] { test_control.DoWork3(); });
    std::thread thread1{[&test_control] {
        test_control.ExecuteThread(0);
        test_control.CallFiber1();
        test_control.Exit();
    }};
    std::thread thread2{[&test_control] {
        test_control.ExecuteThread(1);
        test_control.CallFiber2();
        test_control.Exit();
    }};
    thread1.join();
    thread2.join();
    REQUIRE(test_control.assert1);
    REQUIRE(test_control.assert2);
    REQUIRE(test_control.assert3);
    REQUIRE(test_control.value2 == 7000);
    u32 cal_value = 0;
    for (u32 i = 0; i < 12000; i++) {
        cal_value += i;
    }
    cal_value += 1000;
    REQUIRE(test_control.value1 == cal_value);
}

class TestControl3 {
public:
    TestControl3() = default;

    void DoWork1() {
        value1 += 1;
        Fiber::YieldTo(fiber1, *fiber2);
        const u32 id = thread_ids.Get();
        value3 += 1;
        Fiber::YieldTo(fiber1, *thread_fibers[id]);
    }

    void DoWork2() {
        value2 += 1;
        const u32 id = thread_ids.Get();
        Fiber::YieldTo(fiber2, *thread_fibers[id]);
    }

    void ExecuteThread(u32 id);

    void CallFiber1() {
        const u32 id = thread_ids.Get();
        Fiber::YieldTo(thread_fibers[id], *fiber1);
    }

    void Exit();

    u32 value1{};
    u32 value2{};
    u32 value3{};
    ThreadIds thread_ids;
    std::vector<std::shared_ptr<Common::Fiber>> thread_fibers;
    std::shared_ptr<Common::Fiber> fiber1;
    std::shared_ptr<Common::Fiber> fiber2;
};

void TestControl3::ExecuteThread(u32 id) {
    thread_ids.Register(id);
    auto thread_fiber = Fiber::ThreadToFiber();
    thread_fibers[id] = thread_fiber;
}

void TestControl3::Exit() {
    const u32 id = thread_ids.Get();
    thread_fibers[id]->Exit();
}

/** This test checks for one two threads racing for starting the same fiber.
 *  It checks execution occurred in an ordered manner and by no time there were
 *  two contexts at the same time.
 */
TEST_CASE("Fibers::StartRace", "[common]") {
    TestControl3 test_control{};
    test_control.thread_fibers.resize(2);
    test_control.fiber1 = std::make_shared<Fiber>([&test_control] { test_control.DoWork1(); });
    test_control.fiber2 = std::make_shared<Fiber>([&test_control] { test_control.DoWork2(); });
    const auto race_function{[&test_control](u32 id) {
        test_control.ExecuteThread(id);
        test_control.CallFiber1();
        test_control.Exit();
    }};
    std::thread thread1([&] { race_function(0); });
    std::thread thread2([&] { race_function(1); });
    thread1.join();
    thread2.join();
    REQUIRE(test_control.value1 == 1);
    REQUIRE(test_control.value2 == 1);
    REQUIRE(test_control.value3 == 1);
}

namespace {

/// As in fiber.cpp
#ifdef __OPENORBIS__
constexpr size_t StackSize = 128 * 4096;
#else
constexpr size_t StackSize = 512 * 4096;
#endif

/// Whether the byte can be read, asked to the system so that nothing faults here
bool IsReadable(const volatile u8* address) {
#ifdef _WIN32
    u8 byte{};
    return ReadProcessMemory(GetCurrentProcess(), const_cast<const u8*>(address), &byte, 1,
                             nullptr) != 0;
#else
    int ends[2];
    if (pipe(ends) != 0) {
        throw std::runtime_error{"No pipe"};
    }
    const bool readable = write(ends[1], const_cast<const u8*>(address), 1) == 1;
    close(ends[0]);
    close(ends[1]);
    return readable;
#endif
}

} // Anonymous namespace

TEST_CASE("Fibers::StackGuard", "[common]") {
    // Several, so that the stacks can be next to each other
    constexpr size_t count = 8;
    std::array<std::shared_ptr<Fiber>, count> fibers;
    std::array<size_t, count> readable{};
    std::array<bool, count> guarded{};
    const auto thread_fiber = Fiber::ThreadToFiber();
    for (size_t i = 0; i < count; ++i) {
        fibers[i] = std::make_shared<Fiber>([&, i] {
            constexpr size_t step = 4096;
            volatile u8 here{};
            const volatile u8* const page = reinterpret_cast<const volatile u8*>(
                reinterpret_cast<uintptr_t>(&here) & ~uintptr_t{step - 1});
            size_t below = 0;
            while (below <= StackSize && IsReadable(page - below)) {
                below += step;
            }
            readable[i] = below;
            // All of the 64 KiB under the stack
            guarded[i] = true;
            for (size_t offset = 0; offset < 64 * 1024; offset += step) {
                guarded[i] = guarded[i] && !IsReadable(page - below - offset);
            }
            Fiber::YieldTo(fibers[i], *thread_fiber);
        });
    }
    for (size_t i = 0; i < count; ++i) {
        CAPTURE(i);
        Fiber::YieldTo(thread_fiber, *fibers[i]);
        // The whole stack but what is in use above the page
        CHECK(readable[i] <= StackSize);
        CHECK(readable[i] >= StackSize - 64 * 1024);
        CHECK(guarded[i]);
    }
    thread_fiber->Exit();
}

#ifndef _WIN32
namespace {

enum OverflowExit : int { NoFault = 10, FaultInGuard, FaultElsewhere };

/// What the overflowing fiber writes to, for the handler
volatile uintptr_t overflow_top{};
volatile uintptr_t overflow_address{};

void OnOverflow(int, siginfo_t* info, void*) {
    constexpr uintptr_t step = 4096;
    constexpr uintptr_t in_use = 64 * 1024; // At most, above the first variable of the fiber
    const uintptr_t address = reinterpret_cast<uintptr_t>(info->si_addr);
    const uintptr_t top = overflow_top;
    // That very write, and as far down as the stack goes
    const bool in_guard = top != 0 && address / step == overflow_address / step &&
                          address <= top - (StackSize - in_use) && address >= top - StackSize;
    _exit(in_guard ? FaultInGuard : FaultElsewhere);
}

} // Anonymous namespace

TEST_CASE("Fibers::StackOverflow", "[common]") {
    const pid_t child = fork();
    REQUIRE(child >= 0);
    if (child == 0) {
        alarm(30); // SIGALRM ends the process if it hangs
        const rlimit no_core{};
        setrlimit(RLIMIT_CORE, &no_core);
        // The stack in use is the one that ends, so the handler needs its own
        static std::array<u8, 64 * 1024> handler_stack;
        stack_t alternate{};
        alternate.ss_sp = handler_stack.data();
        alternate.ss_size = handler_stack.size();
        struct sigaction action{};
        action.sa_sigaction = OnOverflow;
        action.sa_flags = SA_SIGINFO | SA_ONSTACK;
        if (sigaltstack(&alternate, nullptr) != 0 || sigaction(SIGSEGV, &action, nullptr) != 0 ||
            sigaction(SIGBUS, &action, nullptr) != 0) {
            _exit(1);
        }
        std::array<std::shared_ptr<Fiber>, 8> fibers;
        const auto thread_fiber = Fiber::ThreadToFiber();
        for (auto& fiber : fibers) {
            fiber = std::make_shared<Fiber>([&] {
                // Writes down to the end of the stack, and on to the memory under it
                volatile u8 here{};
                const uintptr_t top = reinterpret_cast<uintptr_t>(&here);
                overflow_top = top;
                for (size_t below = 0; below <= StackSize; below += 1024) {
                    overflow_address = top - below;
                    *reinterpret_cast<volatile u8*>(top - below) = 0;
                }
                Fiber::YieldTo(fiber, *thread_fiber);
            });
        }
        Fiber::YieldTo(thread_fiber, *fibers[0]);
        _exit(NoFault);
    }
    int status{};
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited == -1 && errno == EINTR);
    REQUIRE(waited == child);
    CAPTURE(status);
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == FaultInGuard);
}
#endif

} // namespace Common
