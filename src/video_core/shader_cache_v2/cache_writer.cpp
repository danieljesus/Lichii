// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <new>
#include <thread>
#include <utility>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/thread.h"
#include "video_core/shader_cache_v2/cache_file.h"
#include "video_core/shader_cache_v2/cache_writer.h"

namespace VideoCommon::ShaderCacheV2 {
namespace {
constexpr u64 BatchBytes = 4 * 1024 * 1024;
}

CacheWriter::CacheWriter(std::filesystem::path file_, WriterOptions options_, OnWritten on_written_)
    : file{std::move(file_)}, options{options_}, on_written{std::move(on_written_)},
      thread{[this](std::stop_token stop) { Run(stop); }} {}

CacheWriter::~CacheWriter() {
    if (!Drain(ShutdownDrain)) {
        std::scoped_lock lock{mutex};
        LOG_WARNING(Common_Filesystem, "{} shader cache records were not written to {}",
                    queued.size(), Common::FS::PathToUTF8String(file));
    }
    thread.request_stop();
}

void CacheWriter::Append(RecordKind kind, u64 key, std::span<const u8> payload) {
    LogAppend record{kind, key, {payload.begin(), payload.end()}};
    Append(std::make_shared<const LogAppend>(std::move(record)));
}

void CacheWriter::Append(std::shared_ptr<const LogAppend> record) {
    std::scoped_lock lock{mutex};
    const auto now = Clock::now();
    if (queued.empty()) {
        first_queued = now;
    }
    last_queued = now;
    queued.push_back(std::move(record));
    queued_bytes += RecordSize(queued.back()->payload.size());
    ++events;
    work_cv.notify_one();
}

void CacheWriter::Compact(CompactLimit limit) {
    std::scoped_lock lock{mutex};
    compact = true;
    compact_limit = std::move(limit);
    ++events;
    work_cv.notify_one();
}

bool CacheWriter::Drain(std::chrono::milliseconds deadline) {
    std::unique_lock lock{mutex};
    ++draining;
    ++events;
    work_cv.notify_one();
    const bool drained = drained_cv.wait_for(
        lock, deadline, [this] { return queued.empty() && !writing && !compact; });
    --draining;
    return drained;
}

WriterStats CacheWriter::Stats() const {
    std::scoped_lock lock{mutex};
    return stats;
}

void CacheWriter::Run(std::stop_token stop) {
    Common::SetCurrentThreadName("ShaderCacheWriter");
    std::unique_lock lock{mutex};
    while (!stop.stop_requested()) {
        const auto now = Clock::now();
        if (!queued.empty()) {
            const bool flush = draining != 0 || queued_bytes >= BatchBytes;
            const auto deadline =
                std::min(last_queued + options.idle, first_queued + options.interval);
            const auto due = std::max(retry_at, flush ? now : deadline);
            if (now >= due) {
                WriteQueued(lock);
                continue;
            }
            const u64 seen = events;
            work_cv.wait_until(lock, stop, due, [&] { return events != seen; });
            continue;
        }
        if (compact) {
            compact = false;
            writing = true;
            const CompactLimit limit = std::exchange(compact_limit, {});
            lock.unlock();
            const WriteResult result = CompactLog(file, limit);
            lock.lock();
            writing = false;
            if (result == WriteResult::Written) {
                ++stats.compactions;
            }
            drained_cv.notify_all();
            continue;
        }
        const u64 seen = events;
        work_cv.wait(lock, stop, [&] { return events != seen; });
    }
}

void CacheWriter::WriteQueued(std::unique_lock<std::mutex>& lock) {
    decltype(queued) batch;
    u64 bytes{};
    while (!queued.empty()) {
        const u64 size = RecordSize(queued.front()->payload.size());
        if (!batch.empty() && bytes + size > BatchBytes) {
            break;
        }
        bytes += size;
        batch.splice(batch.end(), queued, queued.begin());
    }
    queued_bytes -= bytes;
    const auto first = first_queued;
    writing = true;
    lock.unlock();

    const size_t count = batch.size();
    WriteResult result;
    u64 batch_offset{};
    std::vector<WrittenRecord> batch_index;
    try {
        std::vector<u8> encoded;
        encoded.reserve(bytes);
        if (on_written) {
            batch_index.reserve(count);
        }
        for (const auto& record : batch) {
            if (on_written) {
                batch_index.push_back({record->kind, record->key, encoded.size()});
            }
            EncodeRecord(encoded, record->kind, record->key, record->payload);
        }
        const auto give_up = Clock::now() + options.lock_wait;
        while ((result = AppendToLog(file, encoded, &batch_offset)) == WriteResult::Busy &&
               Clock::now() < give_up) {
            std::this_thread::sleep_for(std::chrono::milliseconds{2});
        }
    } catch (const std::bad_alloc&) {
        result = WriteResult::Failed;
    }
    if (result == WriteResult::Written && on_written) {
        // Without the lock: the callback may take its owner's lock, which is held around Append.
        for (WrittenRecord& record : batch_index) {
            record.offset += batch_offset;
        }
        on_written(batch_index);
    }
    if (result == WriteResult::Written || result == WriteResult::OtherVersion) {
        batch.clear();
    }

    lock.lock();
    writing = false;
    switch (result) {
    case WriteResult::Written:
        stats.written_records += count;
        stats.written_bytes += bytes;
        break;
    case WriteResult::Busy:
    case WriteResult::Failed:
    case WriteResult::Exists:
        // Ahead of the records queued meanwhile, so that later records stay later
        ++(result == WriteResult::Busy ? stats.busy : stats.failed);
        queued.splice(queued.begin(), batch);
        queued_bytes += bytes;
        first_queued = first;
        retry_at = Clock::now() + options.retry;
        break;
    case WriteResult::OtherVersion:
        if (stats.dropped == 0) {
            LOG_ERROR(Common_Filesystem,
                      "Not writing to shader cache {}: another format version made it",
                      Common::FS::PathToUTF8String(file));
        }
        stats.dropped += count;
        break;
    }
    drained_cv.notify_all();
}

} // namespace VideoCommon::ShaderCacheV2
