// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <optional>
#include <vector>

#ifndef _WIN32
#    include <signal.h>
#    include <sys/mman.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <oaknut/oaknut.hpp>

#include "dynarmic/tests/A64/testenv.h"

using namespace Dynarmic;

namespace {

struct LongBlockEnv final : A64TestEnv {
    A64::Jit* jit{};
    u32 memory_reads{};

    u64 MemoryRead(u64, std::size_t) override {
        ++memory_reads;
        return 7;
    }

    void CallSVC(u32) override {
        jit->HaltExecution();
    }
};

#ifndef _WIN32

// dynarmic installs its SIGSEGV handler only once, when the first Jit of the process is made.
// Catch2 installs its handlers for each test case and restores the previous actions after it, so a
// handler that dynarmic installed inside a test case would go away with it for good. Make the first
// Jit before main, and put its handler over Catch2's in the tests that fault.
// On macOS dynarmic catches faults through a Mach port, which none of this touches.
const struct sigaction jit_fault_handler = [] {
    A64TestEnv env;
    A64::UserConfig config{};
    config.callbacks = &env;
    config.code_cache_size = 8u << 20;
    const A64::Jit jit{config};
    struct sigaction action{};
    sigaction(SIGSEGV, nullptr, &action);
    return action;
}();

struct JitFaultHandler {
    JitFaultHandler() {
        REQUIRE(sigaction(SIGSEGV, &jit_fault_handler, &previous) == 0);
    }
    ~JitFaultHandler() {
        sigaction(SIGSEGV, &previous, nullptr);
    }
    JitFaultHandler(const JitFaultHandler&) = delete;
    JitFaultHandler& operator=(const JitFaultHandler&) = delete;

    struct sigaction previous{};
};

// Two 64 KiB halves: the first one can be read, the second one faults.
constexpr std::size_t arena_half = 64 * 1024;
constexpr u32 arena_bits = 17;
static_assert(arena_half * 2 == std::size_t{1} << arena_bits);

struct Arena {
    Arena()
            : base{mmap(nullptr, arena_half * 2, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)} {
        REQUIRE(base != MAP_FAILED);
        REQUIRE(mprotect(static_cast<char*>(base) + arena_half, arena_half, PROT_NONE) == 0);
    }
    ~Arena() {
        if (base != MAP_FAILED) {
            munmap(base, arena_half * 2);
        }
    }
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;

    void* base;
};

struct FastmemEnv final : A64TestEnv {
    A64::Jit* jit{};
    std::vector<u64> fallback_reads;
    std::optional<u64> abort_address;

    u64 MemoryRead(u64 vaddr, std::size_t) override {
        fallback_reads.push_back(vaddr);
        if (vaddr == abort_address) {
            jit->HaltExecution(HaltReason::MemoryAbort);
        }
        return 1000;
    }

    void CallSVC(u32) override {
        jit->HaltExecution();
    }
};

#endif

}  // namespace

TEST_CASE("A64: a long block can branch to its page-table fallbacks", "[a64][long_block]") {
    constexpr u32 loads = 70'000;
    LongBlockEnv env;
    using namespace oaknut::util;
    oaknut::VectorCodeGenerator code{env.code_mem, nullptr};
    for (u32 i = 0; i < loads; ++i) {
        code.LDR(X1, X2, 0);
        code.ADD(X3, X3, X1);
    }
    code.SVC(0);
    const auto other_pc = env.code_mem.size() * sizeof(u32);
    for (u32 i = 0; i < loads; ++i) {
        code.LDR(X1, X2, 0);
        code.ADD(X3, X3, X1);
    }
    code.SVC(0);

    std::array<void*, 16> page_table{};
    A64::UserConfig::Counters counters{};
    A64::UserConfig config{};
    config.callbacks = &env;
    config.page_table = page_table.data();
    config.page_table_address_space_bits = 16;
    config.enable_cycle_counting = false;
    config.counters = &counters;
    const auto run = [&](A64::Jit& jit, u64 pc) {
        env.jit = &jit;
        env.memory_reads = 0;
        jit.SetPC(pc);
        jit.SetRegister(2, 0x1000);
        jit.SetRegister(3, 0);
        jit.Run();
        REQUIRE(env.memory_reads == loads);
        REQUIRE(jit.GetRegister(3) == u64{loads} * 7);
    };
    {
        A64::Jit jit{config};
        run(jit, 0);
        REQUIRE(counters.full_clears == 0);
    }

    config.code_cache_size = static_cast<u32>(counters.code_bytes) + (1280u << 10);
    counters = {};
    A64::Jit jit{config};
    run(jit, 0);
    REQUIRE(counters.full_clears == 0);
    run(jit, other_pc);
    REQUIRE(counters.full_clears == 1);
}

#ifndef _WIN32

TEST_CASE("A64: a long block resumes after fastmem faults", "[a64][long_block]") {
    constexpr u32 loads = 100'000;
    constexpr u64 good = 0x1000;
    constexpr u64 faulting = arena_half + 0x1000;
    constexpr u64 outside = arena_half * 2 + 0x1000;
    Arena arena;
    const u64 value = 7;
    std::memcpy(static_cast<char*>(arena.base) + good, &value, sizeof(value));

    FastmemEnv env;
    using namespace oaknut::util;
    oaknut::VectorCodeGenerator code{env.code_mem, nullptr};
    std::vector<u64> expected_reads;
    for (u32 i = 0; i < loads; ++i) {
        // The deferred code of the accesses near the start and the middle is emitted mid-block.
        if (i == 10 || i == loads / 2 || i == loads - 10) {
            code.LDR(X1, X4, 0);
            code.ADD(X3, X3, X1);
            code.LDR(X1, X5, 0);
            code.ADD(X3, X3, X1);
            expected_reads.push_back(faulting);
            expected_reads.push_back(outside);
        }
        code.LDR(X1, X2, 0);
        code.ADD(X3, X3, X1);
    }
    code.SVC(0);

    A64::UserConfig::Counters counters{};
    A64::UserConfig config{};
    config.callbacks = &env;
    config.fastmem_pointer = reinterpret_cast<std::uintptr_t>(arena.base);
    config.fastmem_address_space_bits = arena_bits;
    config.silently_mirror_fastmem = false;
    config.enable_cycle_counting = false;
    config.counters = &counters;
    A64::Jit jit{config};
    env.jit = &jit;
    const JitFaultHandler fault_handler;
    const auto run = [&] {
        env.fallback_reads.clear();
        jit.SetPC(0);
        jit.SetRegister(2, good);
        jit.SetRegister(3, 0);
        jit.SetRegister(4, faulting);
        jit.SetRegister(5, outside);
        jit.Run();
        REQUIRE(env.fallback_reads == expected_reads);
        REQUIRE(jit.GetRegister(3) == u64{loads} * value + expected_reads.size() * 1000);
    };
    run();
    REQUIRE(counters.fastmem_recompiles == 3);
    // The block is compiled again without fastmem for the accesses that faulted.
    run();
    REQUIRE(counters.fastmem_recompiles == 3);
}

TEST_CASE("A64: a long block stops at a fastmem access that aborts", "[a64][long_block]") {
    constexpr u32 loads = 70'000;
    constexpr u32 faulting_load = 10;
    constexpr u32 aborting_load = loads / 2;
    constexpr u64 good = 0x1000;
    constexpr u64 faulting = arena_half + 0x1000;
    constexpr u64 aborting = arena_half + 0x2000;
    Arena arena;
    const u64 value = 7;
    std::memcpy(static_cast<char*>(arena.base) + good, &value, sizeof(value));

    FastmemEnv env;
    using namespace oaknut::util;
    oaknut::VectorCodeGenerator code{env.code_mem, nullptr};
    for (u32 i = 0; i < loads; ++i) {
        code.LDR(X1, i == faulting_load ? X4 : i == aborting_load ? X5 : X2, 0);
        code.ADD(X3, X3, X1);
    }
    code.SVC(0);

    A64::UserConfig config{};
    config.callbacks = &env;
    config.fastmem_pointer = reinterpret_cast<std::uintptr_t>(arena.base);
    config.fastmem_address_space_bits = arena_bits;
    // No address check: the only short branch is the one back from the fallback.
    config.silently_mirror_fastmem = true;
    config.check_halt_on_memory_access = true;
    config.enable_cycle_counting = false;
    A64::Jit jit{config};
    env.jit = &jit;
    env.abort_address = aborting;
    const JitFaultHandler fault_handler;
    jit.SetPC(0);
    jit.SetRegister(2, good);
    jit.SetRegister(3, 0);
    jit.SetRegister(4, faulting);
    jit.SetRegister(5, aborting);

    REQUIRE(Has(jit.Run(), HaltReason::MemoryAbort));
    REQUIRE(env.fallback_reads == std::vector<u64>{faulting, aborting});
    REQUIRE(jit.GetPC() == u64{aborting_load} * 2 * sizeof(u32));
    REQUIRE(jit.GetRegister(3) == u64{aborting_load - 1} * value + 1000);

    env.abort_address.reset();
    REQUIRE(!Has(jit.Run(), HaltReason::MemoryAbort));
    REQUIRE(env.fallback_reads == std::vector<u64>{faulting, aborting, aborting});
    REQUIRE(jit.GetRegister(3) == u64{loads - 2} * value + 2000);
}

#endif
