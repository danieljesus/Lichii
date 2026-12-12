// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <optional>

#include "common/logging.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/fssystem/fssystem_indirect_storage.h"

namespace FileSys {

Result IndirectStorage::Initialize(VirtualFile table_storage) {
    // Read and verify the bucket tree header.
    BucketTree::Header header;
    table_storage->ReadObject(std::addressof(header));
    R_TRY(header.Verify());

    // Determine extents.
    const auto node_storage_size = QueryNodeStorageSize(header.entry_count);
    const auto entry_storage_size = QueryEntryStorageSize(header.entry_count);
    const auto node_storage_offset = QueryHeaderStorageSize();
    const auto entry_storage_offset = node_storage_offset + node_storage_size;

    // Initialize.
    R_RETURN(this->Initialize(
        std::make_shared<OffsetVfsFile>(table_storage, node_storage_size, node_storage_offset),
        std::make_shared<OffsetVfsFile>(table_storage, entry_storage_size, entry_storage_offset),
        header.entry_count));
}

void IndirectStorage::Finalize() {
    if (this->IsInitialized()) {
        m_table.Finalize();
        for (auto i = 0; i < StorageCount; i++) {
            m_data_storage[i] = VirtualFile();
        }
    }
}

Result IndirectStorage::GetEntryList(Entry* out_entries, s32* out_entry_count, s32 entry_count,
                                     s64 offset, s64 size) {
    // Validate pre-conditions.
    ASSERT(offset >= 0);
    ASSERT(size >= 0);
    ASSERT(this->IsInitialized());

    // Clear the out count.
    R_UNLESS(out_entry_count != nullptr, ResultNullptrArgument);
    *out_entry_count = 0;

    // Succeed if there's no range.
    R_SUCCEED_IF(size == 0);

    // If we have an output array, we need it to be non-null.
    R_UNLESS(out_entries != nullptr || entry_count == 0, ResultNullptrArgument);

    // Check that our range is valid.
    BucketTree::Offsets table_offsets{};
    R_TRY(m_table.GetOffsets(std::addressof(table_offsets)));

    R_UNLESS(table_offsets.IsInclude(offset, size), ResultOutOfRange);

    // Find the offset in our tree.
    BucketTree::Visitor visitor;
    R_TRY(m_table.Find(std::addressof(visitor), offset));
    {
        const auto entry_offset = visitor.Get<Entry>()->GetVirtualOffset();
        R_UNLESS(0 <= entry_offset && table_offsets.IsInclude(entry_offset),
                 ResultInvalidIndirectEntryOffset);
    }

    // Prepare to loop over entries.
    const auto end_offset = offset + static_cast<s64>(size);
    s32 count = 0;

    auto cur_entry = *visitor.Get<Entry>();
    while (cur_entry.GetVirtualOffset() < end_offset) {
        // Try to write the entry to the out list.
        if (entry_count != 0) {
            if (count >= entry_count) {
                break;
            }
            std::memcpy(out_entries + count, std::addressof(cur_entry), sizeof(Entry));
        }

        count++;

        // Advance.
        if (visitor.CanMoveNext()) {
            R_TRY(visitor.MoveNext());
            cur_entry = *visitor.Get<Entry>();
        } else {
            break;
        }
    }

    // Write the output count.
    *out_entry_count = count;
    R_SUCCEED();
}

void IndirectStorage::ReportMissingOriginal(s64 offset, s64 size) {
    if (m_reported_missing_original) {
        return;
    }
    m_reported_missing_original = true;

    LOG_ERROR(Common_Filesystem,
              "Patch storage requests {:#x} bytes at {:#x} from a base storage that is not "
              "present; this data will read as garbage",
              size, offset);
}

namespace {
// How many bytes of a missing base one read counts as read without reading them. A patch opened
// without its base reads its base ranges as unwritten bytes, counted in full, as it always did;
// but the section's size is a claim from the patch's header, and a reader in steps
// (ReadDeliveredBytes) doubling its reads would count a claim of gigabytes in full and allocate
// it. 64 MiB is far above what a title reads through its RomFS in one call, so reads up to it
// behave as before, and past it a reader in steps stops after its next step instead of at the
// claim. Each step counts at most this much missing base, so that reader's buffer reaches about
// twice what it read before its last step: some 256 MiB for a table entirely over the missing
// base, more for one that also reads patch data (about 512 MiB after 192 MiB of it).
constexpr s64 MissingOriginalReadAllowance = s64{64} << 20;
} // namespace

size_t IndirectStorage::Read(u8* buffer, size_t size, size_t offset) const {
    // Validate pre-conditions.
    ASSERT(this->IsInitialized());
    ASSERT(buffer != nullptr);

    // Succeed if there's nothing to read.
    if (size == 0) {
        return 0;
    }

    // The read returns what arrived, up to where it stopped:
    // - A sub-read that comes back short ends it there, after the bytes that sub-read delivered.
    //   For the continuous reading of base entries the count ends where that read started, since
    //   what it delivered may hold base bytes where a patch fragment belongs; the fragments inside
    //   its span are still written over them, as before, and the read stops at the span's end.
    // - An entry OperatePerEntry refuses (one past the end of its storage, a bad storage index or
    //   offset) ends it where that entry starts: it was not read. A table whose size claims more
    //   than its storages hold then reads as far as they hold, and a reader in steps
    //   (ReadDeliveredBytes) stops there instead of reading the claim in full.
    // - A base entry past the end of a missing base (a patch opened without its base) is skipped,
    //   as before: left unwritten, reported once (ReportMissingOriginal), and counted as read,
    //   while the skipped base entries cover up to MissingOriginalReadAllowance bytes of one read;
    //   the read stops where that ends.
    std::optional<size_t> delivered;
    s64 reached = static_cast<s64>(offset);
    bool in_continuous_reading = false;
    // Where the span of a continuous read that came back short ends: the patch fragments inside it
    // are written, then the read stops.
    std::optional<s64> short_span_end;
    const Result result = const_cast<IndirectStorage*>(this)->OperatePerEntry<true, true>(
        offset, size,
        [&](VirtualFile storage, s64 data_offset, s64 cur_offset, s64 cur_size) -> Result {
            R_UNLESS(!short_span_end || cur_offset < *short_span_end, ResultOutOfRange);
            const size_t read = storage->Read(reinterpret_cast<u8*>(buffer) + (cur_offset - offset),
                                              static_cast<size_t>(cur_size), data_offset);
            if (read < static_cast<size_t>(cur_size)) {
                // A fragment inside a short span keeps the count at the span's start, and the
                // walk goes on to the fragments after it.
                R_SUCCEED_IF(delivered.has_value());
                delivered =
                    static_cast<size_t>(cur_offset - offset) + (in_continuous_reading ? 0 : read);
                if (in_continuous_reading) {
                    // The base entries of the span are not walked again: only its fragments are.
                    short_span_end = cur_offset + cur_size;
                    R_SUCCEED();
                }
                R_THROW(ResultOutOfRange);
            }
            R_SUCCEED();
        },
        {.reached = std::addressof(reached),
         .skip_missing_original = true,
         .missing_original_allowance = MissingOriginalReadAllowance,
         .in_continuous_reading = std::addressof(in_continuous_reading)});

    if (delivered) {
        return *delivered;
    }
    if (R_FAILED(result)) {
        return static_cast<size_t>(reached - static_cast<s64>(offset));
    }
    return size;
}
} // namespace FileSys
