// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "audio_core/common/audio_renderer_parameter.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/memory/memory_pool_info.h"
#include "audio_core/renderer/performance/performance_manager.h"

namespace AudioCore::Renderer {
namespace {

constexpr u32 HistoryFrames = 3;
constexpr u32 NodeId = 0x20000000;
constexpr u8 Canary = 0x5a;

/// Gives a new performance manager a few frames and checks what the game reads of them.
template <typename Header, typename Entry, typename Detail>
void CheckHistory(u32 revision, u32 voices, u32 detail_count) {
    BehaviorInfo behavior;
    behavior.SetUserLibRevision(revision);
    AudioRendererParameterInternal params{};
    params.voices = voices;
    params.sinks = 1;
    const u32 entry_count = voices + params.sinks + 1;

    const u64 frame_size =
        PerformanceManager::GetRequiredBufferSizeForPerformanceMetricsPerFrame(behavior, params);
    const u64 size = frame_size * (HistoryFrames + 1) + 0xC;
    // Filled past the end, so that reading there shows up in the output.
    std::vector<u64> storage((size + frame_size) / sizeof(u64) + 1);
    const std::span all{reinterpret_cast<u8*>(storage.data()), storage.size() * sizeof(u64)};
    std::memset(all.data() + size, Canary, all.size() - size);

    PerformanceManager manager;
    manager.Initialize(all.first(size), size, params, behavior, MemoryPoolInfo{});

    // What a performance command does when it runs.
    const auto finish = [&](const PerformanceEntryAddresses& address, u32 value) {
        const auto at = [&](u32 offset) { return reinterpret_cast<u32*>(all.data() + offset); };
        *at(static_cast<u32>(address.entry_start_time_offset)) = value;
        *at(static_cast<u32>(address.entry_processed_time_offset)) = value + 1;
        ++*at(static_cast<u32>(address.header_entry_count_offset));
    };

    std::vector<u64> output(frame_size * HistoryFrames / sizeof(u64) + 1);
    const std::span out{reinterpret_cast<u8*>(output.data()), output.size() * sizeof(u64)};

    // More than the history holds, two at a time, so that it wraps between and inside updates.
    u32 frame = 0;
    for (u32 update = 0; update < HistoryFrames + 1; ++update) {
        for (u32 i = 0; i < 2; ++i, ++frame) {
            PerformanceEntryAddresses address{};
            for (u32 entry = 0; entry < entry_count; ++entry) {
                REQUIRE(manager.GetNextEntry(address, PerformanceEntryType::Voice, entry));
                finish(address, frame * 1000 + entry + 1);
            }
            for (u32 detail = 0; detail < detail_count; ++detail) {
                REQUIRE(manager.GetNextEntry(address, PerformanceDetailType::Unk4,
                                             PerformanceEntryType::SubMix, NodeId + detail));
                finish(address, frame * 1000 + 500 + detail);
            }
            manager.TapFrame(false, 0, 0);
        }

        const u32 written = manager.CopyHistories(out.data(), out.size());
        u32 offset = 0;
        for (u32 i = frame - 2; i < frame; ++i) {
            INFO("frame " << i);
            Header header;
            REQUIRE(offset + sizeof(header) <= written);
            std::memcpy(&header, out.data() + offset, sizeof(header));
            CHECK(header.frame_index == i);
            REQUIRE(header.entry_count == entry_count);
            REQUIRE(header.detail_count == detail_count);
            REQUIRE(header.next_offset ==
                    sizeof(Header) + entry_count * sizeof(Entry) + detail_count * sizeof(Detail));

            std::vector<Entry> entries(entry_count);
            std::memcpy(entries.data(), out.data() + offset + sizeof(Header),
                        entry_count * sizeof(Entry));
            for (u32 entry = 0; entry < entry_count; ++entry) {
                CHECK(entries[entry].node_id == entry);
                CHECK(entries[entry].start_time == i * 1000 + entry + 1);
                CHECK(entries[entry].processed_time == i * 1000 + entry + 2);
                CHECK(entries[entry].entry_type == PerformanceEntryType::Voice);
            }
            std::vector<Detail> details(detail_count);
            if (detail_count > 0) {
                std::memcpy(details.data(),
                            out.data() + offset + sizeof(Header) + entry_count * sizeof(Entry),
                            detail_count * sizeof(Detail));
            }
            for (u32 detail = 0; detail < detail_count; ++detail) {
                CHECK(details[detail].node_id == NodeId + detail);
                CHECK(details[detail].start_time == i * 1000 + 500 + detail);
                CHECK(details[detail].processed_time == i * 1000 + 501 + detail);
                CHECK(details[detail].detail_type == PerformanceDetailType::Unk4);
                CHECK(details[detail].entry_type == PerformanceEntryType::SubMix);
            }
            offset += header.next_offset;
        }
        CHECK(offset == written);
        CHECK(manager.CopyHistories(out.data(), out.size()) == 0);
    }
}

/// Checks what the game reads when its buffer has room for one of the two frames that wait.
template <typename Header, typename Entry, typename Detail>
void CheckShortOutput(u32 revision) {
    BehaviorInfo behavior;
    behavior.SetUserLibRevision(revision);
    AudioRendererParameterInternal params{};
    params.voices = 2;
    const u64 size =
        PerformanceManager::GetRequiredBufferSizeForPerformanceMetricsPerFrame(behavior, params) *
        (HistoryFrames + 1);
    std::vector<u64> storage(size / sizeof(u64) + 1);
    const std::span workbuffer{reinterpret_cast<u8*>(storage.data()), size};

    // One entry and one detail in each frame, and the header that ends the list.
    constexpr u64 FrameSize = sizeof(Header) + sizeof(Entry) + sizeof(Detail);
    constexpr u64 Exact = FrameSize + sizeof(Header);
    for (const u64 room : {Exact - 1, Exact, Exact + 1, Exact + FrameSize - 1}) {
        INFO("room for " << room << " bytes, " << Exact << " used");
        PerformanceManager manager;
        manager.Initialize(workbuffer, size, params, behavior, MemoryPoolInfo{});
        for (u32 frame = 0; frame < 2; ++frame) {
            const auto finish = [&](const PerformanceEntryAddresses& address) {
                const auto at = [&](u32 offset) {
                    return reinterpret_cast<u32*>(workbuffer.data() + offset);
                };
                *at(static_cast<u32>(address.entry_start_time_offset)) = frame + 1;
                *at(static_cast<u32>(address.entry_processed_time_offset)) = frame + 1;
                ++*at(static_cast<u32>(address.header_entry_count_offset));
            };
            PerformanceEntryAddresses address{};
            REQUIRE(manager.GetNextEntry(address, PerformanceEntryType::Voice, 0));
            finish(address);
            REQUIRE(manager.GetNextEntry(address, PerformanceDetailType::Unk4,
                                         PerformanceEntryType::SubMix, NodeId));
            finish(address);
            manager.TapFrame(false, 0, 0);
        }

        std::vector<u64> output((Exact + FrameSize) / sizeof(u64) + 1);
        const std::span out{reinterpret_cast<u8*>(output.data()), output.size() * sizeof(u64)};
        const auto is = [](u8 value) { return [value](u8 byte) { return byte == value; }; };
        std::ranges::fill(out, Canary);
        if (room < Exact) {
            CHECK(manager.CopyHistories(out.data(), room) == 0);
            CHECK(std::ranges::all_of(out, is(Canary)));
            continue;
        }
        // The next frame waits for the next time.
        for (u32 frame = 0; frame < 2; ++frame) {
            INFO("frame " << frame);
            std::ranges::fill(out, Canary);
            REQUIRE(manager.CopyHistories(out.data(), room) == FrameSize);
            Header header;
            std::memcpy(&header, out.data(), sizeof(header));
            CHECK(header.frame_index == frame);
            CHECK(header.entry_count == 1);
            CHECK(header.detail_count == 1);
            CHECK(header.next_offset == FrameSize);
            CHECK(std::ranges::all_of(out.subspan(FrameSize, sizeof(Header)), is(0)));
            CHECK(std::ranges::all_of(out.subspan(Exact), is(Canary)));
        }
        CHECK(manager.CopyHistories(out.data(), room) == 0);
    }
}

} // namespace

TEST_CASE("The performance history gives the game the details of each frame",
          "[audio_core][performance_history]") {
    // Few and many entries before the details, and none, some and all of the details.
    const u32 voices = GENERATE(1u, 24u, 200u);
    const u32 details = GENERATE(0u, 1u, 7u, u32{PerformanceManager::MaxDetailEntries});
    INFO("voices " << voices << " details " << details);

    SECTION("version 1") {
        CheckHistory<PerformanceFrameHeaderVersion1, PerformanceEntryVersion1,
                     PerformanceDetailVersion1>(4, voices, details);
    }
    SECTION("version 2") {
        CheckHistory<PerformanceFrameHeaderVersion2, PerformanceEntryVersion2,
                     PerformanceDetailVersion2>(5, voices, details);
    }
}

TEST_CASE("The performance history gives the game whole frames and ends them with an empty header",
          "[audio_core][performance_history]") {
    SECTION("version 1") {
        CheckShortOutput<PerformanceFrameHeaderVersion1, PerformanceEntryVersion1,
                         PerformanceDetailVersion1>(4);
    }
    SECTION("version 2") {
        CheckShortOutput<PerformanceFrameHeaderVersion2, PerformanceEntryVersion2,
                         PerformanceDetailVersion2>(5);
    }
}

} // namespace AudioCore::Renderer
