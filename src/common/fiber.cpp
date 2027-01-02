// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <mutex>
#include <new>
#include <optional>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif

#include "common/assert.h"
#include "common/fiber.h"
#include "common/logging.h"

#include <boost/context/detail/fcontext.hpp>

namespace Common {

#ifdef __OPENORBIS__
constexpr size_t DEFAULT_STACK_SIZE = 128 * 4096;
#else
constexpr size_t DEFAULT_STACK_SIZE = 512 * 4096;
#endif
/// Inaccessible memory under each stack. A whole number of pages with any page size in use, up to
/// 64 KiB; functions whose frame is no larger can't step over it.
constexpr size_t GUARD_SIZE = 64 * 1024;
constexpr u32 CANARY_VALUE = 0xDEADBEEF;

namespace {

/// A stack with a guard under it, so that using more than it has faults there instead of writing to
/// whatever memory is next, such as the stack of another fiber.
///
/// Its memory is not touched here: the host gives a stack's pages memory only as they are used.
/// Zero-filled std::arrays (and a second stack nothing switched to) made every fiber, one per guest
/// thread, hold 4 MiB: ~750 MiB for title 1's ~190 threads.
class GuardedStack {
public:
    GuardedStack() {
#ifdef _WIN32
        // The guard is only reserved, which leaves it without access.
        base = static_cast<u8*>(
            VirtualAlloc(nullptr, GUARD_SIZE + DEFAULT_STACK_SIZE, MEM_RESERVE, PAGE_NOACCESS));
        if (base == nullptr) {
            throw std::bad_alloc{};
        }
        if (VirtualAlloc(Limit(), DEFAULT_STACK_SIZE, MEM_COMMIT, PAGE_READWRITE) == nullptr) {
            VirtualFree(base, 0, MEM_RELEASE);
            throw std::bad_alloc{};
        }
#else
        int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#if defined(__linux__) || defined(__OpenBSD__)
        flags |= MAP_STACK; // Has other effects on FreeBSD
#endif
        void* const map =
            mmap(nullptr, GUARD_SIZE + DEFAULT_STACK_SIZE, PROT_READ | PROT_WRITE, flags, -1, 0);
        if (map == MAP_FAILED) {
            throw std::bad_alloc{};
        }
        base = static_cast<u8*>(map);
        if (mprotect(base, GUARD_SIZE, PROT_NONE) != 0) {
            // The stack works without it.
            LOG_WARNING(Common, "Could not protect the memory under a fiber's stack");
        }
#endif
    }

    ~GuardedStack() {
#ifdef _WIN32
        VirtualFree(base, 0, MEM_RELEASE);
#else
        munmap(base, GUARD_SIZE + DEFAULT_STACK_SIZE);
#endif
    }

    GuardedStack(const GuardedStack&) = delete;
    GuardedStack& operator=(const GuardedStack&) = delete;

    /// The lowest byte of the stack, right after the guard
    [[nodiscard]] u8* Limit() const noexcept {
        return base + GUARD_SIZE;
    }

private:
    u8* base{};
};

} // Anonymous namespace

struct Fiber::FiberImpl {
    FiberImpl() {}

    u32 canary_1 = CANARY_VALUE;
    // Empty for the fiber of a host thread, which has the thread's own stack
    std::optional<GuardedStack> stack;
    u32 canary_2 = CANARY_VALUE;

    boost::context::detail::fcontext_t context{};

    std::mutex guard;
    std::function<void()> entry_point;
    std::shared_ptr<Fiber> previous_fiber;

    u8* stack_limit = nullptr;
    bool is_thread_fiber = false;
    bool released = false;
};

Fiber::Fiber(std::function<void()>&& entry_point_func) : impl{std::make_unique<FiberImpl>()} {
    impl->entry_point = std::move(entry_point_func);
    impl->stack_limit = impl->stack.emplace().Limit();
    u8* stack_base = impl->stack_limit + DEFAULT_STACK_SIZE;
    impl->context = boost::context::detail::make_fcontext(stack_base, DEFAULT_STACK_SIZE, [](boost::context::detail::transfer_t transfer) -> void {
        auto* fiber = static_cast<Fiber*>(transfer.data);
        ASSERT(fiber && fiber->impl && fiber->impl->previous_fiber && fiber->impl->previous_fiber->impl);
        ASSERT(fiber->impl->canary_1 == CANARY_VALUE);
        ASSERT(fiber->impl->canary_2 == CANARY_VALUE);
        fiber->impl->previous_fiber->impl->context = transfer.fctx;
        fiber->impl->previous_fiber->impl->guard.unlock();
        fiber->impl->previous_fiber.reset();
        fiber->impl->entry_point();
        UNREACHABLE();
    });
}

Fiber::Fiber() : impl{std::make_unique<FiberImpl>()} {}

Fiber::~Fiber() {
    if (!impl->released) {
        // Make sure the Fiber is not being used
        const bool locked = impl->guard.try_lock();
        ASSERT_MSG(locked, "Destroying a fiber that's still running");
        if (locked) {
            impl->guard.unlock();
        }
    }
}

void Fiber::Exit() {
    ASSERT_MSG(impl->is_thread_fiber, "Exiting non main thread fiber");
    if (impl->is_thread_fiber) {
        impl->guard.unlock();
        impl->released = true;
    }
}

void Fiber::YieldTo(std::weak_ptr<Fiber> weak_from, Fiber& to) {
    to.impl->guard.lock();
    to.impl->previous_fiber = weak_from.lock();

    auto transfer = boost::context::detail::jump_fcontext(to.impl->context, &to);
    // "from" might no longer be valid if the thread was killed
    if (auto from = weak_from.lock()) {
        if (from->impl->previous_fiber == nullptr) {
            ASSERT(false && "previous_fiber is nullptr!");
        } else {
            from->impl->previous_fiber->impl->context = transfer.fctx;
            from->impl->previous_fiber->impl->guard.unlock();
            from->impl->previous_fiber.reset();
        }
    }
}

std::shared_ptr<Fiber> Fiber::ThreadToFiber() {
    std::shared_ptr<Fiber> fiber = std::shared_ptr<Fiber>{new Fiber()};
    fiber->impl->guard.lock();
    fiber->impl->is_thread_fiber = true;
    return fiber;
}

} // namespace Common
