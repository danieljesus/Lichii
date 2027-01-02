// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <iterator>
#include <utility>

#include <fmt/format.h>

#include "core/arm/debug.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/nx2_memory_trace.h"

namespace Kernel {

namespace {

constexpr size_t RangesShown = 48;

const char* Name(Nx2MemoryTrace::Request request) {
    switch (request) {
    case Nx2MemoryTrace::Request::SetHeapSize:
        return "SetHeapSize";
    case Nx2MemoryTrace::Request::MapPhysicalMemory:
        return "MapPhysicalMemory";
    case Nx2MemoryTrace::Request::UnmapPhysicalMemory:
        return "UnmapPhysicalMemory";
    }
    return "?";
}

void DescribeAliasRegion(std::string& out, KProcess& process) {
    const auto& page_table = process.GetPageTable();
    const u64 start = GetInteger(page_table.GetAliasRegionStart());
    const u64 end = start + page_table.GetAliasRegionSize();

    std::vector<std::pair<u64, u64>> ranges;
    u64 mapped = 0;
    for (u64 address = start; address < end;) {
        KMemoryInfo info{};
        Svc::PageInfo page_info{};
        if (page_table.QueryInfo(&info, &page_info, address).IsError()) {
            break;
        }
        const u64 block_end = (std::min<u64>)(end, info.GetEndAddress());
        if (block_end <= address) {
            break;
        }
        if (info.GetState() != KMemoryState::Free) {
            mapped += block_end - address;
            if (!ranges.empty() && ranges.back().second == address) {
                ranges.back().second = block_end;
            } else {
                ranges.emplace_back(address, block_end);
            }
        }
        address = block_end;
    }

    fmt::format_to(std::back_inserter(out),
                   "Alias region {:#x}, size {:#x}: {:#x} mapped in {} ranges\n", start,
                   end - start, mapped, ranges.size());
    for (size_t i = 0; i < (std::min)(ranges.size(), RangesShown); ++i) {
        fmt::format_to(std::back_inserter(out), "  +{:#x} size {:#x}\n", ranges[i].first - start,
                       ranges[i].second - ranges[i].first);
    }
}

} // Anonymous namespace

Nx2MemoryTrace::Nx2MemoryTrace(bool enabled_) : enabled{enabled_} {}

void Nx2MemoryTrace::AddRequest(Request request, u64 address, u64 size, Result result) {
    if (!enabled) {
        return;
    }
    std::scoped_lock lock{mutex};
    requests[requests_made++ % RequestsKept] = {request, address, size, result.raw};
}

void Nx2MemoryTrace::KeepNullWrite(KProcess& process, u64 address, size_t size,
                                   const Svc::ThreadContext& context) {
    null_write = {
        .address = address,
        .size = size,
        .context = context,
        .frames = Core::WalkBacktrace(&process, context),
        .requests = LastRequests(),
        .requests_made = requests_made,
    };
}

std::vector<Nx2MemoryTrace::Entry> Nx2MemoryTrace::LastRequests() const {
    std::vector<Entry> out;
    for (u64 i = requests_made - (std::min<u64>)(requests_made, RequestsKept); i < requests_made;
         ++i) {
        out.push_back(requests[i % RequestsKept]);
    }
    return out;
}

std::string Nx2MemoryTrace::Describe(KProcess& process) const {
    NullWrite kept;
    u64 writes{};
    {
        std::scoped_lock lock{mutex};
        if (null_writes == 0) {
            return {};
        }
        kept = null_write;
        writes = null_writes;
    }

    std::string out =
        fmt::format("{} writes through a null pointer, the first of {} bytes to {:#x}\n", writes,
                    kept.size, kept.address);
    if (const auto* limit = process.GetResourceLimit()) {
        constexpr auto physical = Svc::LimitableResource::PhysicalMemoryMax;
        fmt::format_to(std::back_inserter(out), "Physical memory {:#x} of {:#x} (peak {:#x})\n",
                       limit->GetCurrentValue(physical), limit->GetLimitValue(physical),
                       limit->GetPeakValue(physical));
    }
    const auto& page_table = process.GetPageTable();
    fmt::format_to(std::back_inserter(out), "Heap region {:#x}, size {:#x}\n",
                   GetInteger(page_table.GetHeapRegionStart()), page_table.GetHeapRegionSize());
    DescribeAliasRegion(out, process);

    fmt::format_to(std::back_inserter(out), "Last {} of {} memory requests before the write\n",
                   kept.requests.size(), kept.requests_made);
    for (const auto& entry : kept.requests) {
        fmt::format_to(std::back_inserter(out), "  {} {:#x} size {:#x} -> {:#x}\n",
                       Name(entry.request), entry.address, entry.size, entry.result);
    }

    out += "Registers at the start of the code block that wrote\n";
    for (size_t i = 0; i < kept.context.r.size(); ++i) {
        fmt::format_to(std::back_inserter(out), "  x{}={:#x}{}", i, kept.context.r[i],
                       i % 4 == 3 || i + 1 == kept.context.r.size() ? "\n" : "");
    }
    fmt::format_to(std::back_inserter(out), "  fp={:#x}  lr={:#x}  sp={:#x}  pc={:#x}\n",
                   kept.context.fp, kept.context.lr, kept.context.sp, kept.context.pc);
    out += "Backtrace of the write\n";
    for (const auto& frame : Core::SymbolicateBacktrace(&process, kept.frames)) {
        fmt::format_to(std::back_inserter(out), "  {}+{:#x} {}\n", frame.module, frame.offset,
                       frame.name);
    }
    return out;
}

} // namespace Kernel
