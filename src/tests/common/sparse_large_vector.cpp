// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#if defined(__linux__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include "common/page_table.h"
#include "common/sparse_large_vector.h"

namespace {

using Entry = Common::PageTable::PageEntryData;

const std::size_t EntriesPerHostPage = Common::HostPageSize / sizeof(Entry);

} // namespace

TEST_CASE("SparseLargeVector zeroes every entry of a region", "[common]") {
    Common::SparseLargeVector<Entry> entries(EntriesPerHostPage * 4);
    const std::size_t begin = EntriesPerHostPage / 2;
    const std::size_t end = EntriesPerHostPage * 3 + EntriesPerHostPage / 2;

    entries.CommitRegion(0, entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        entries.GetUnchecked(i).Store(false, Common::PageType::Memory, 1, 0x1000);
    }

    entries.ZeroRegion(begin, end);

    for (std::size_t i = 0; i < entries.size(); ++i) {
        const bool zeroed = i >= begin && i < end;
        REQUIRE((entries[i].Type() == Common::PageType::Unmapped) == zeroed);
    }
}

// A thread that loaded an entry before an unmap may still store to it afterwards, as
// RasterizerMarkRegionCached does when the GPU uncaches memory the guest is unmapping.
// That store must land in memory the vector still tracks, so the page stays writable and
// the next unmap clears it.
TEST_CASE("SparseLargeVector keeps zeroed pages writable for in-flight stores", "[common]") {
    Common::SparseLargeVector<Entry> entries(EntriesPerHostPage * 2);
    const std::size_t index = EntriesPerHostPage + 3;

    entries.CommitRegion(index, index + 1);
    Entry& entry = entries.GetUnchecked(index);
    entry.Store(false, Common::PageType::RasterizerCachedMemory, 1, 0x1000);

    entries.ZeroRegion(EntriesPerHostPage, EntriesPerHostPage * 2);
    REQUIRE(entries[index].Type() == Common::PageType::Unmapped);

    entry.Store(false, Common::PageType::Memory, 1, 0x1000);
    REQUIRE(entries[index].Type() == Common::PageType::Memory);

    entries.ZeroRegion(EntriesPerHostPage, EntriesPerHostPage * 2);
    REQUIRE(entries[index].Type() == Common::PageType::Unmapped);
}

TEST_CASE("SparseLargeVector ignores a write to the entry after its last", "[common]") {
    // As many host pages as the committed-page flags have in one word
    Common::SparseLargeVector<u32> values(Common::HostPageSize / sizeof(u32) * 64);
    const std::size_t size = values.size();
    values.Set(size, 1);
    values.CommitRegion(size - 1, size + 1);
    values.Set(size - 1, 2);
    CHECK(values[size - 1] == 2);
}

#if defined(__linux__) || defined(__APPLE__)
namespace {

/// A vector with a read-only page right after its memory, where nothing may be made writable.
class VectorAndPage {
public:
    explicit VectorAndPage(std::size_t count) {
        // The kernel puts the vector in the hole left before the page, unless it finds another one
        // of that size first. The vectors that went elsewhere keep those holes taken.
        std::vector<std::unique_ptr<Common::SparseLargeVector<Entry>>> elsewhere;
        for (int attempt = 0; attempt < 64; ++attempt) {
            const std::size_t bytes = count * sizeof(Entry);
            void* const both = mmap(nullptr, bytes + Common::HostPageSize, PROT_READ,
                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            REQUIRE(both != MAP_FAILED);
            page = static_cast<char*>(both) + bytes;
            munmap(both, bytes);
            entries = std::make_unique<Common::SparseLargeVector<Entry>>(count);
            if (page == static_cast<const void*>(entries->data() + entries->size())) {
                return;
            }
            munmap(page, Common::HostPageSize);
            elsewhere.push_back(std::move(entries));
        }
        FAIL("No vector went right before the page");
    }
    ~VectorAndPage() {
        munmap(page, Common::HostPageSize);
    }
    VectorAndPage(const VectorAndPage&) = delete;
    VectorAndPage& operator=(const VectorAndPage&) = delete;

    Common::SparseLargeVector<Entry>& Entries() {
        return *entries;
    }
    /// The kernel can't read a file into a page that isn't writable.
    bool IsWritable() const {
        const int zeros = open("/dev/zero", O_RDONLY);
        REQUIRE(zeros >= 0);
        const bool writable = read(zeros, page, 1) == 1;
        close(zeros);
        return writable;
    }

private:
    void* page{};
    std::unique_ptr<Common::SparseLargeVector<Entry>> entries;
};

} // namespace

TEST_CASE("SparseLargeVector leaves the memory after its last entry alone", "[common]") {
    VectorAndPage both(EntriesPerHostPage * 2);
    auto& entries = both.Entries();
    const std::size_t size = entries.size();

    SECTION("Committing a region up to the end") {
        entries.CommitRegion(size - 1, size);
    }
    SECTION("Committing a region that goes past it") {
        entries.CommitRegion(size - 1, size + 1);
        entries.CommitRegion(size, size + 1);
    }
    CHECK_FALSE(both.IsWritable());

    // The last entry can be written, without GetAndFault, which would commit it.
    entries.GetUnchecked(size - 1).Store(false, Common::PageType::Memory, 1, 0x1000);
    CHECK(entries[size - 1].Type() == Common::PageType::Memory);
}
#endif

#ifdef _WIN32
// A guest read of an uncommitted page faults into the vector's handler, which commits the page.
// When another thread committed that page and stored an entry first, the handler must leave the
// page writable, or that thread's next store faults.
TEST_CASE("SparseLargeVector fault handler keeps a page another thread committed writable", "[common]") {
    Common::SparseLargeVector<Entry> entries(EntriesPerHostPage * 2);
    const std::size_t index = EntriesPerHostPage + 3;

    entries.CommitRegion(index, index + 1);
    entries.GetUnchecked(index).Store(false, Common::PageType::Memory, 1, 0x1000);

    const auto page = reinterpret_cast<uintptr_t>(entries.data() + index) & Common::HostPageMask;
    REQUIRE(Common::CommitVectorPage(page));

    entries.GetUnchecked(index).Store(false, Common::PageType::RasterizerCachedMemory, 1, 0x1000);
    REQUIRE(entries[index].Type() == Common::PageType::RasterizerCachedMemory);
}
#endif
