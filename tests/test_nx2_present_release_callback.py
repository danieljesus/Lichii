#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""Game-free allocation failure test for the nx2:vi2 present release callback handoff.

Compiles the production release-queue and present handoff code with minimal timing and
syncpoint doubles. Runs in a separate process to avoid overriding allocation in the Catch2
suite. Requires Python 3 and a Linux GCC/Clang C++20 compiler with UBSan.
"""
from pathlib import Path
import argparse
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

STUBS = {
    "common/common_types.h": r"""#pragma once
#include <cstdint>
using u32 = std::uint32_t;
using s32 = std::int32_t;
using s64 = std::int64_t;
using u64 = std::uint64_t;
""",
    "common/logging.h": r"""#pragma once
#define LOG_WARNING(...) ((void)0)
""",
    "core/core_timing.h": r"""#pragma once
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include "common/common_types.h"
namespace Core::Timing {
using ns = std::chrono::nanoseconds;
using EventType = std::function<std::optional<ns>(s64, ns)>;
inline auto CreateEvent(const char*, EventType f) {
    return std::make_shared<EventType>(std::move(f));
}
struct CoreTiming {
    ns now{}, due{};
    std::shared_ptr<EventType> event;
    ns GetGlobalTimeNs() const { return now; }
    void ScheduleEvent(ns n, const std::shared_ptr<EventType>& e, bool) {
        due = n;
        event = e;
    }
    void UnscheduleEvent(const std::shared_ptr<EventType>& e) {
        if (event == e) {
            event.reset();
        }
    }
    void AdvanceTo(ns target) {
        if (target < now) {
            target = now;
        }
        now = target;
        while (event && now >= due) {
            auto e = std::move(event);
            (*e)(0, now - due);
        }
    }
};
} // namespace Core::Timing
""",
    "video_core/host1x/syncpoint_manager.h": r"""#pragma once
#include "common/common_types.h"
namespace Tegra::Host1x {
struct SyncpointManager {
    u32 v{};
    u32 GetGuestSyncpointValue(u32) const { return v; }
    void IncrementGuest(u32) { ++v; }
};
} // namespace Tegra::Host1x
""",
}

CPP = r"""#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <initializer_list>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "core/core_timing.h"
#include "nx2_present_pacer.h"
#include "nx2_present_queue.h"

namespace Common {
struct DkbFrameTrace {
    static bool Enabled() { return false; }
};
} // namespace Common

thread_local bool fail_next_alloc = false;
thread_local bool fault_armed = false;

void* operator new(std::size_t size) {
    if (fail_next_alloc) {
        fail_next_alloc = false;
        fault_armed = false;
        throw std::bad_alloc{};
    }
    void* p = std::malloc(size == 0 ? 1 : size);
    if (!p) {
        throw std::bad_alloc{};
    }
    return p;
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

using namespace std::chrono_literals;
using Service::Nx2PresentPacer;
using Service::Nx2PresentReleases;

class ProbeSession {
public:
    struct FakeSystem {
        Core::Timing::CoreTiming* timing{};
        Core::Timing::CoreTiming& CoreTiming() { return *timing; }
    };
    struct FrameTrace {
        bool deadline_reset{};
    };
    <PACING>

    explicit ProbeSession() {
        system.timing = &timing;
        m_releases.emplace(
            timing, syncpoints,
            [this]() -> std::optional<u32> {
                ++allocations;
                return allocatable ? std::optional<u32>{ReleaseId} : std::nullopt;
            },
            [this](u32 id) {
                freed.push_back(id);
                released_when_freed = Released();
            });
    }
    ~ProbeSession() { m_releases.reset(); }

    u32 Released() const { return syncpoints.GetGuestSyncpointValue(ReleaseId); }

    void ArmFault() {
        fault_armed = true;
        fail_next_alloc = true;
    }

    void DisarmFault() {
        fault_armed = false;
        fail_next_alloc = false;
    }

    void AdvanceTo(std::chrono::nanoseconds target) { timing.AdvanceTo(target); }

    // Production present handoff, with only the surrounding waits and bookkeeping supplied.
    bool Present(bool composite_true, bool release_paced = true, bool queueable = true,
                 bool arm_fault = false,
                 std::optional<PresentPacing> pacing = PresentPacing{100ms, false}) {
        composite_returns_true = composite_true;
        arm_fault_on_queue = arm_fault;
        std::array<u32, 25> w{};
        w[22] = ~0u;
        int ctx{};
        <CALLER>
        <REPLY>
        return true;
    }

    template <typename Callback>
    bool Composite(u32, u32, u32, u32, u32, Callback&& on_composited) {
        composite_entered_armed = fault_armed;
        if (fault_armed) {
            fail_next_alloc = false;
            fault_armed = false;
        }
        ++composite_calls;
        if (!composite_returns_true) {
            return false;
        }
        if constexpr (std::is_pointer_v<std::remove_reference_t<Callback>>) {
            if (on_composited != nullptr && *on_composited) {
                deferred = std::move(*on_composited);
            }
        } else if (on_composited) {
            deferred = std::move(on_composited);
        }
        return true;
    }

    void RunDeferred() {
        if (deferred) {
            auto callback = std::move(deferred);
            callback();
        }
    }

    void TipcReplyWords(int&, std::initializer_list<u32> words) {
        reply_words.assign(words);
        replies.push_back(reply_words);
    }

    void SleepFor(std::chrono::nanoseconds wait) { sleeps.push_back(wait); }

    <QUEUE>
    <PACE>

    static constexpr u32 ReleaseId = 5;

    Core::Timing::CoreTiming timing;
    Tegra::Host1x::SyncpointManager syncpoints;
    FakeSystem system;
    std::optional<Nx2PresentReleases> m_releases;
    Nx2PresentPacer m_present_pacer;
    FrameTrace m_frame_trace;
    bool allocatable = true;
    int allocations = 0;
    std::vector<u32> freed;
    u32 released_when_freed = 0;
    bool composite_returns_true = false;
    bool arm_fault_on_queue = false;
    int composite_calls = 0;
    bool composite_entered_armed = false;
    std::function<void()> deferred;
    std::vector<std::chrono::nanoseconds> sleeps;
    std::vector<u32> reply_words;
    std::vector<std::vector<u32>> replies;
    std::chrono::nanoseconds queued_deadline{};
    u32 queued_value{};
};

int main() {
    // The callback copy that used to happen before Composite must not allocate. When the renderer
    // rejects the composite, the release still completes and the next present releases on time.
    {
        ProbeSession s;
        bool threw = false;
        try {
            s.Present(false, true, true, true);
        } catch (const std::bad_alloc&) {
            threw = true;
        }
        s.DisarmFault();
        if (threw) {
            std::printf("FAIL: release callback copy threw before Composite\n");
            return 1;
        }
        if (s.composite_calls != 1 || !s.composite_entered_armed || s.queued_value != 1 ||
            s.Released() != 1) {
            std::printf("FAIL: first release did not reach the composite/fallback path\n");
            return 2;
        }
        if (s.replies.size() != 1 || s.replies.back().size() != 6 ||
            s.replies.back()[2] != ~ProbeSession::ReleaseId || s.replies.back()[4] != 1) {
            std::printf("FAIL: first present reply lost its release fence\n");
            return 3;
        }
        s.Present(false, true, true, false);
        const auto second_deadline = s.queued_deadline;
        if (s.queued_value != 2 || s.Released() != 1) {
            std::printf("FAIL: second release did not queue behind the first\n");
            return 4;
        }
        s.AdvanceTo(second_deadline - 1ms);
        if (s.Released() != 1) {
            std::printf("FAIL: second release signalled before its deadline\n");
            return 5;
        }
        s.AdvanceTo(second_deadline + 1ms);
        if (s.Released() != 2 || s.replies.back()[4] != 2) {
            std::printf("FAIL: second release did not signal at its deadline\n");
            return 6;
        }
        s.m_releases.reset();
        if (s.freed != std::vector<u32>{ProbeSession::ReleaseId} || s.released_when_freed != 2) {
            std::printf("FAIL: release syncpoint freed with pending releases\n");
            return 7;
        }
    }

    // A successful composite owns the callback after Present returns.
    {
        ProbeSession s;
        s.Present(true, true, true, false);
        if (s.queued_value != 1 || s.composite_calls != 1 || s.Released() != 0) {
            std::printf("FAIL: successful composite did not hold the release\n");
            return 8;
        }
        s.RunDeferred();
        if (s.Released() != 1) {
            std::printf("FAIL: deferred composite did not complete the first release\n");
            return 9;
        }
        s.Present(true, true, true, false);
        const auto second_deadline = s.queued_deadline;
        s.RunDeferred();
        s.AdvanceTo(second_deadline - 1ms);
        if (s.Released() != 1) {
            std::printf("FAIL: deferred second release signalled early\n");
            return 10;
        }
        s.AdvanceTo(second_deadline + 1ms);
        if (s.Released() != 2) {
            std::printf("FAIL: deferred second release missed its deadline\n");
            return 11;
        }
    }

    // No release is queued: Composite receives no callback and the blocking path still replies.
    {
        ProbeSession s;
        s.Present(false, true, false, false, std::nullopt);
        if (s.composite_calls != 1 || s.Released() != 0 || s.replies.size() != 1 ||
            s.replies.back()[2] != 0 || s.replies.back()[4] != 0) {
            std::printf("FAIL: present without a queued release changed its reply\n");
            return 12;
        }
        s.Present(true, true, false, false, std::nullopt);
        s.RunDeferred();
        if (s.composite_calls != 2 || s.Released() != 0) {
            std::printf("FAIL: present without a queued release ran a callback\n");
            return 13;
        }
        ProbeSession unavailable;
        unavailable.allocatable = false;
        unavailable.Present(false, true, true, false, std::nullopt);
        if (unavailable.allocations != 1 || unavailable.composite_calls != 1 ||
            unavailable.Released() != 0) {
            std::printf("FAIL: unavailable release syncpoint did not fall back\n");
            return 14;
        }
    }

    std::puts("runtime scenarios passed");
    return 0;
}
"""


def brace_block(text, start):
    i = text.index("{", start)
    depth = 0
    for j in range(i, len(text)):
        if text[j] == "{":
            depth += 1
        elif text[j] == "}":
            depth -= 1
            if depth == 0:
                return text[start : j + 1]
    raise ValueError("unbalanced braces")


def method(text, signature):
    return brace_block(text, text.index(signature))


def extract(gsv_path, queue_path):
    gsv = Path(gsv_path).read_text(encoding="utf-8")
    start = gsv.index("        std::optional<Nx2PresentReleases::Release> release;")
    end = gsv.index("        const auto paced = std::chrono::steady_clock::now();", start)
    caller = gsv[start:end]
    reply_start = gsv.index("        constexpr u64 AvailableSlots = 0x7fff;", end)
    reply_end = gsv.index("\n", gsv.index("release ? release->value : 0U, 0});", reply_start)) + 1
    reply = gsv[reply_start:reply_end]
    pacing = method(gsv, "    struct PresentPacing {") + ";"
    queue = method(gsv, "    std::optional<Nx2PresentReleases::Release> QueueRelease(")
    # The probe supplies an already allocated release queue, as in the reported case.
    alloc = queue.index("        if (!m_releases) {")
    alloc_end = queue.index("\n        }\n", alloc) + len("\n        }\n")
    queue = queue[:alloc] + queue[alloc_end:]
    # Instrument only after the production enqueue has succeeded, before the caller's callback copy.
    hook = (
        "        if (release) {\n"
        "            queued_deadline = release->deadline;\n"
        "            queued_value = release->value;\n"
        "            if (arm_fault_on_queue) ArmFault();\n"
        "        }\n"
        "        return release;"
    )
    assert queue.count("        return release;") == 1, queue
    queue = queue.replace("        return release;", hook)
    pace = method(gsv, "    void PaceToVblank(")
    return caller, reply, pacing, queue, pace


def check_composite_handoff(gsv_text, caller):
    composite = method(gsv_text, "    bool Composite(")
    checks = (
        ("Composite takes a callback pointer",
         "std::function<void()>* on_composited" in composite),
        ("caller passes the release callback by address",
         re.search(r"release\s*\?\s*&release->on_composited\s*:\s*nullptr", caller)),
        ("Composite moves the provided callback",
         re.search(r"if\s*\(on_composited\s*!=\s*nullptr\)\s*\{\s*"
                   r"callback\s*=\s*std::move\(\*on_composited\);\s*\}", composite)),
        ("RequestComposite receives the moved callback",
         re.search(r"RequestComposite\([^;]*std::move\(callback\)\)", composite)),
    )
    for label, ok in checks:
        if not ok:
            print(f"FAIL: production handoff assertion: {label}")
            return False
    if re.search(r"callback\s*=\s*\*on_composited\s*;", composite):
        print("FAIL: production handoff assertion: callback copied instead of moved")
        return False
    return True


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--gsv", default=str(ROOT / "src/core/hle/service/nx2_gsv.h"))
    parser.add_argument("--queue", default=str(ROOT / "src/core/hle/service/nx2_present_queue.h"))
    args = parser.parse_args()
    caller, reply, pacing, queue, pace = extract(args.gsv, args.queue)
    source = (
        CPP.replace("<CALLER>", caller)
        .replace("<REPLY>", reply)
        .replace("<PACING>", pacing)
        .replace("<QUEUE>", queue)
        .replace("<PACE>", pace)
    )
    compilers = [path for name in ("g++", "clang++") if (path := shutil.which(name))]
    if not compilers:
        raise SystemExit("No GCC or Clang C++ driver available")
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        for name, body in STUBS.items():
            target = work / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(body, encoding="utf-8")
        shutil.copyfile(ROOT / "src/core/hle/service/nx2_present_pacer.h",
                        work / "nx2_present_pacer.h")
        shutil.copyfile(args.queue, work / "nx2_present_queue.h")
        cpp = work / "test.cpp"
        cpp.write_text(source, encoding="utf-8")
        for compiler in compilers:
            output = work / Path(compiler).name
            subprocess.run(
                [compiler, "-std=c++20", "-O1", "-g", "-fsanitize=undefined", "-pthread",
                 "-I", str(work), str(cpp), "-o", str(output)],
                check=True,
            )
            subprocess.run([str(output)], check=True)
    if not check_composite_handoff(Path(args.gsv).read_text(encoding="utf-8"), caller):
        raise SystemExit(1)
    print("PASS: release callback handoff, fallback, deferred composite and timing")


if __name__ == "__main__":
    main()
