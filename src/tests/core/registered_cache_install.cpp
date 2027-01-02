// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// An installed NCA can be a file or a folder of split files, in either case, flat or inside the
// two-digit directory. Replacing one must find every form and must keep the installed copy until
// the new copy is complete.

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <openssl/evp.h>

#include "common/fs/path_util.h"
#include "common/hex_util.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/decrypted_nca.h"
#include "core/file_sys/fssystem/fssystem_nca_header.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/vfs/vfs.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/loader/loader.h"
#include "frontend_common/content_manager.h"
#include "tests/common/temp_dir.h"

namespace {

using namespace FileSys;

template <typename T>
void Put(std::vector<u8>& out, std::size_t offset, const T& value) {
    if (out.size() < offset + sizeof(T)) {
        out.resize(offset + sizeof(T));
    }
    std::memcpy(out.data() + offset, &value, sizeof(T));
}

std::vector<u8> MakePfs0WithFiles(
    const std::vector<std::pair<std::string, std::vector<u8>>>& files) {
    std::string strtab;
    std::vector<u32> name_offsets;
    for (const auto& file : files) {
        name_offsets.push_back(static_cast<u32>(strtab.size()));
        strtab += file.first;
        strtab += '\0';
    }
    const u32 num_entries = static_cast<u32>(files.size());
    std::vector<u8> out;
    Put(out, 0, Common::MakeMagic('P', 'F', 'S', '0'));
    Put(out, 4, num_entries);
    Put(out, 8, static_cast<u32>(strtab.size()));
    out.resize(0x10 + num_entries * 0x18);
    for (u32 i = 0; i < num_entries; ++i) {
        Put(out, 0x10 + i * 0x18 + 0x10, name_offsets[i]);
    }
    out.insert(out.end(), strtab.begin(), strtab.end());
    u64 offset = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        Put(out, 0x10 + i * 0x18, offset);
        Put(out, 0x10 + i * 0x18 + 8, static_cast<u64>(files[i].second.size()));
        offset += files[i].second.size();
    }
    for (const auto& file : files) {
        out.insert(out.end(), file.second.begin(), file.second.end());
    }
    return out;
}

std::vector<u8> MakeDiscoveryNca(u64 title_id, NcaHeader::ContentType type,
                                 const std::vector<u8>& partition) {
    std::vector<u8> bytes(0xC00);
    NcaHeader header{};
    header.magic = NcaHeader::MagicDecrypted;
    header.content_type = type;
    header.program_id = title_id;
    header.sdk_addon_version = 0x000C0000;
    header.fs_info[0].start_sector = 6;
    header.fs_info[0].end_sector = 6 + static_cast<u32>((partition.size() + 0x1FF) / 0x200);
    NcaFsHeader fs{};
    fs.version = 2;
    fs.fs_type = NcaFsHeader::FsType::PartitionFs;
    fs.hash_type = NcaFsHeader::HashType::None;
    fs.encryption_type = NcaFsHeader::EncryptionType::None;
    Put(bytes, 0, header);
    Put(bytes, sizeof(header), fs);
    bytes.insert(bytes.end(), partition.begin(), partition.end());
    bytes.resize(size_t{header.fs_info[0].end_sector} * 0x200);
    return bytes;
}

struct SyntheticNca {
    std::vector<u8> bytes;
    NcaID id;
};

SyntheticNca MakeSyntheticNca(u64 title_id, u8 marker) {
    SyntheticNca out;
    out.bytes = MakeDiscoveryNca(title_id, NcaHeader::ContentType::Program,
                                 MakePfs0WithFiles({{"main", {marker}}}));
    std::array<u8, 32> hash{};
    u32 length = 0;
    const auto hash_size = std::min<std::size_t>(out.bytes.size(), 0x100000);
    EVP_Digest(out.bytes.data(), hash_size, hash.data(), &length, EVP_sha256(), nullptr);
    std::memcpy(out.id.data(), hash.data(), out.id.size());
    return out;
}

struct InstallTitle {
    std::string meta_name;
    std::string content_name;
    std::vector<u8> meta_bytes;
    std::vector<u8> content_bytes;
};

InstallTitle MakeInstallTitle(u64 title_id, TitleType type, u32 version, char meta_digit,
                              char content_digit) {
    CNMTHeader header{};
    header.title_id = title_id;
    header.title_version = version;
    header.type = type;
    header.table_offset = sizeof(OptionalHeader);
    header.number_content_entries = 1;
    ContentRecord record{};
    record.nca_id = Common::HexStringToArray<16>(std::string(32, content_digit));
    record.type = type == TitleType::AOC ? ContentRecordType::Data : ContentRecordType::Program;
    const CNMT cnmt{header, {}, {record}, {}};
    const auto content_type =
        type == TitleType::AOC ? NcaHeader::ContentType::Data : NcaHeader::ContentType::Program;
    return {
        std::string(32, meta_digit) + ".cnmt.nca",
        std::string(32, content_digit) + ".nca",
        MakeDiscoveryNca(title_id, NcaHeader::ContentType::Meta,
                         MakePfs0WithFiles({{"title.cnmt", cnmt.Serialize()}})),
        MakeDiscoveryNca(title_id, content_type, MakePfs0WithFiles({{"main", {0}}})),
    };
}

struct SubPatchUpdate {
    std::shared_ptr<VectorVfsFile> container;
    std::vector<u8> sub_nca;
    std::string record_name;
};

std::vector<u8> MakeSubPatchNca(u64 sub_title_id, NcaHeader::ContentType type, u8 marker) {
    auto sub_nca = MakeDiscoveryNca(sub_title_id, type, MakePfs0WithFiles({{"main", {marker}}}));
    NcaFsHeader fs{};
    std::memcpy(&fs, sub_nca.data() + NcaHeader::Size, sizeof(fs));
    fs.encryption_type = NcaFsHeader::EncryptionType::AesCtrEx;
    Put(sub_nca, NcaHeader::Size, fs);
    return sub_nca;
}

SubPatchUpdate MakeSubPatchUpdate(u64 update_id, u64 sub_title_id, u32 version, char meta_digit,
                                  char content_digit, u8 marker, char extra_digit = 0) {
    auto sub_nca = MakeSubPatchNca(sub_title_id, NcaHeader::ContentType::Program, marker);
    CNMTHeader header{};
    header.title_id = update_id;
    header.title_version = version;
    header.type = TitleType::Update;
    header.table_offset = sizeof(OptionalHeader);
    header.number_content_entries = extra_digit == 0 ? 1 : 2;
    ContentRecord record{};
    record.nca_id = Common::HexStringToArray<16>(std::string(32, content_digit));
    record.type = ContentRecordType::Program;
    std::vector<ContentRecord> records{record};
    std::vector<std::pair<std::string, std::vector<u8>>> files;
    if (extra_digit != 0) {
        ContentRecord extra{};
        extra.nca_id = Common::HexStringToArray<16>(std::string(32, extra_digit));
        extra.type = ContentRecordType::Data;
        records.push_back(extra);
    }
    const CNMT cnmt{header, {}, records, {}};
    const auto meta_bytes =
        MakeDiscoveryNca(update_id, NcaHeader::ContentType::Meta,
                         MakePfs0WithFiles({{"title.cnmt", cnmt.Serialize()}}));
    files.emplace_back(std::string(32, meta_digit) + ".cnmt.nca", meta_bytes);
    files.emplace_back(std::string(32, content_digit) + ".nca", sub_nca);
    if (extra_digit != 0) {
        files.emplace_back(std::string(32, extra_digit) + ".nca",
                           MakeDiscoveryNca(update_id, NcaHeader::ContentType::Data,
                                            MakePfs0WithFiles({{"main", {0x77}}})));
    }
    return {
        std::make_shared<VectorVfsFile>(MakePfs0WithFiles(files), "update.nsp"),
        sub_nca,
        fmt::format("Patch_{:016x}.cnmt", sub_title_id),
    };
}

struct DualSubPatchUpdate {
    std::shared_ptr<VectorVfsFile> container;
    std::vector<u8> program_nca;
    std::vector<u8> data_nca;
    std::vector<u8> extra_nca;
    std::string record_name;
    NcaID program_id;
    NcaID data_id;
    NcaID extra_id;
};

DualSubPatchUpdate MakeDualSubPatchUpdate(u64 update_id, u64 sub_title_id, u32 version,
                                           char meta_digit, char program_digit, u8 program_marker,
                                           char data_digit, u8 data_marker, char extra_digit = 0) {
    auto program_nca =
        MakeSubPatchNca(sub_title_id, NcaHeader::ContentType::Program, program_marker);
    auto data_nca = MakeSubPatchNca(sub_title_id, NcaHeader::ContentType::Data, data_marker);
    CNMTHeader header{};
    header.title_id = update_id;
    header.title_version = version;
    header.type = TitleType::Update;
    header.table_offset = sizeof(OptionalHeader);
    header.number_content_entries = extra_digit == 0 ? 2 : 3;
    ContentRecord program_record{};
    program_record.nca_id = Common::HexStringToArray<16>(std::string(32, program_digit));
    program_record.type = ContentRecordType::Program;
    ContentRecord data_record{};
    data_record.nca_id = Common::HexStringToArray<16>(std::string(32, data_digit));
    data_record.type = ContentRecordType::Data;
    std::vector<ContentRecord> records{program_record, data_record};
    std::vector<std::pair<std::string, std::vector<u8>>> files;
    std::vector<u8> extra_nca;
    NcaID extra_id{};
    if (extra_digit != 0) {
        extra_id = Common::HexStringToArray<16>(std::string(32, extra_digit));
        ContentRecord extra{};
        extra.nca_id = extra_id;
        extra.type = ContentRecordType::Data;
        records.push_back(extra);
        extra_nca = MakeDiscoveryNca(update_id, NcaHeader::ContentType::Data,
                                     MakePfs0WithFiles({{"main", {0x77}}}));
    }
    const CNMT cnmt{header, {}, records, {}};
    const auto meta_bytes =
        MakeDiscoveryNca(update_id, NcaHeader::ContentType::Meta,
                         MakePfs0WithFiles({{"title.cnmt", cnmt.Serialize()}}));
    files.emplace_back(std::string(32, meta_digit) + ".cnmt.nca", meta_bytes);
    files.emplace_back(std::string(32, program_digit) + ".nca", program_nca);
    files.emplace_back(std::string(32, data_digit) + ".nca", data_nca);
    if (extra_digit != 0) {
        files.emplace_back(std::string(32, extra_digit) + ".nca", extra_nca);
    }
    return {
        std::make_shared<VectorVfsFile>(MakePfs0WithFiles(files), "update.nsp"),
        program_nca,
        data_nca,
        extra_nca,
        fmt::format("Patch_{:016x}.cnmt", sub_title_id),
        Common::HexStringToArray<16>(std::string(32, program_digit)),
        Common::HexStringToArray<16>(std::string(32, data_digit)),
        extra_id,
    };
}

std::string NcaDirName(const NcaID& id) {
    std::array<u8, 32> hash{};
    u32 length = 0;
    EVP_Digest(id.data(), id.size(), hash.data(), &length, EVP_sha256(), nullptr);
    return fmt::format("000000{:02X}", hash[0]);
}

std::string NcaRelativePath(const NcaID& id, bool upper, bool two_digit, bool cnmt = false) {
    const auto hex = Common::HexToString(id, upper);
    if (!two_digit) {
        return cnmt ? fmt::format("/{}.cnmt.nca", hex) : fmt::format("/{}.nca", hex);
    }
    return fmt::format("/{}/{}.nca", NcaDirName(id), hex);
}

void WriteBytes(const VirtualFile& file, const std::vector<u8>& bytes) {
    REQUIRE(file != nullptr);
    REQUIRE(file->Resize(bytes.size()));
    REQUIRE(file->Write(bytes.data(), bytes.size(), 0) == bytes.size());
    REQUIRE(file->Flush());
}

void WriteFile(const VirtualDir& root, const std::string& relative_path,
               const std::vector<u8>& bytes) {
    WriteBytes(root->CreateFileRelative(relative_path), bytes);
}

void WriteFolder(const VirtualDir& root, const std::string& relative_path,
                 const std::vector<u8>& bytes, std::size_t parts) {
    const auto dir = root->CreateDirectoryRelative(relative_path);
    REQUIRE(dir != nullptr);
    const std::size_t chunk = (bytes.size() + parts - 1) / parts;
    for (std::size_t i = 0; i < parts; ++i) {
        const std::size_t begin = std::min(bytes.size(), i * chunk);
        const std::size_t end = std::min(bytes.size(), begin + chunk);
        if (begin == end) {
            break;
        }
        const std::vector<u8> part{bytes.begin() + static_cast<std::ptrdiff_t>(begin),
                                   bytes.begin() + static_cast<std::ptrdiff_t>(end)};
        WriteBytes(dir->CreateFile(fmt::format("{:02X}", i)), part);
    }
}

enum class Layout {
    CanonicalFile,
    UppercaseFile,
    FlatUpperFile,
    FlatLowerFile,
    CnmtFile,
    FolderSingle,
    FolderSplit,
    FlatFolderSplit,
};

std::string OldPathFor(const NcaID& id, Layout layout) {
    switch (layout) {
    case Layout::CanonicalFile:
    case Layout::FolderSingle:
    case Layout::FolderSplit:
        return NcaRelativePath(id, false, true, false);
    case Layout::UppercaseFile:
        return NcaRelativePath(id, true, true, false);
    case Layout::FlatUpperFile:
        return NcaRelativePath(id, true, false, false);
    case Layout::FlatLowerFile:
    case Layout::FlatFolderSplit:
        return NcaRelativePath(id, false, false, false);
    case Layout::CnmtFile:
        return NcaRelativePath(id, false, false, true);
    }
    return {};
}

void PlaceOldNca(const VirtualDir& root, const NcaID& id, Layout layout,
                 const std::vector<u8>& bytes) {
    const auto path = OldPathFor(id, layout);
    switch (layout) {
    case Layout::CanonicalFile:
    case Layout::UppercaseFile:
    case Layout::FlatUpperFile:
    case Layout::FlatLowerFile:
    case Layout::CnmtFile:
        WriteFile(root, path, bytes);
        break;
    case Layout::FolderSingle:
        WriteFolder(root, path, bytes, 1);
        break;
    case Layout::FolderSplit:
    case Layout::FlatFolderSplit:
        WriteFolder(root, path, bytes, 2);
        break;
    }
}

void CheckNoTemporaryEntries(const VirtualDir& dir) {
    for (const auto& file : dir->GetFiles()) {
        CHECK_FALSE(file->GetName().ends_with(".tmp"));
        CHECK_FALSE(file->GetName().ends_with(".bak"));
    }
    for (const auto& subdir : dir->GetSubdirectories()) {
        CHECK_FALSE(subdir->GetName().ends_with(".tmp"));
        CHECK_FALSE(subdir->GetName().ends_with(".bak"));
        CheckNoTemporaryEntries(subdir);
    }
}

std::vector<std::pair<std::string, std::vector<u8>>> SnapshotFiles(const VirtualDir& root) {
    std::vector<std::pair<std::string, std::vector<u8>>> out;
    std::function<void(const VirtualDir&, const std::string&)> walk =
        [&out, &walk](const VirtualDir& dir, const std::string& prefix) {
            for (const auto& file : dir->GetFiles()) {
                out.emplace_back(prefix + "/" + file->GetName(), file->ReadAllBytes());
            }
            for (const auto& subdir : dir->GetSubdirectories()) {
                walk(subdir, prefix + "/" + subdir->GetName());
            }
        };
    walk(root, "");
    std::sort(out.begin(), out.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
    return out;
}

std::vector<ContentProviderEntry> SnapshotEntries(const RegisteredCache& cache) {
    auto entries = cache.ListEntriesFilter();
    std::sort(entries.begin(), entries.end());
    return entries;
}

struct TestCache {
    explicit TestCache(const Tests::TempDir& temp) : root(real.CreateDirectory(
                                          Common::FS::PathToUTF8String(temp.Path()),
                                          OpenMode::ReadWrite)),
                                                    cache(root) {
        REQUIRE(root != nullptr);
    }

    RealVfsFilesystem real;
    VirtualDir root;
    RegisteredCache cache;
};

struct RenameFailures {
    bool fail_metadata_temp = false;
    bool fail_metadata_backup = false;
};

class RenameFailingFile final : public VfsFile {
public:
    RenameFailingFile(VirtualFile file_, std::shared_ptr<const RenameFailures> failures_)
        : file(std::move(file_)), failures(std::move(failures_)) {}

    std::string GetName() const override {
        return file->GetName();
    }
    std::size_t GetSize() const override {
        return file->GetSize();
    }
    bool Resize(std::size_t new_size) override {
        return file->Resize(new_size);
    }
    VirtualDir GetContainingDirectory() const override {
        return file->GetContainingDirectory();
    }
    bool IsWritable() const override {
        return file->IsWritable();
    }
    bool IsReadable() const override {
        return file->IsReadable();
    }
    std::size_t Read(u8* data, std::size_t length, std::size_t offset) const override {
        return file->Read(data, length, offset);
    }
    std::size_t Write(const u8* data, std::size_t length, std::size_t offset) override {
        return file->Write(data, length, offset);
    }
    bool Flush() override {
        return file->Flush();
    }
    bool Rename(std::string_view name) override {
        const auto current = file->GetName();
        if ((failures->fail_metadata_temp && current.ends_with(".cnmt.tmp")) ||
            (failures->fail_metadata_backup && current.ends_with(".cnmt.meta.bak"))) {
            return false;
        }
        return file->Rename(name);
    }

private:
    VirtualFile file;
    std::shared_ptr<const RenameFailures> failures;
};

class RenameFailingDirectory final : public VfsDirectory {
public:
    RenameFailingDirectory(VirtualDir dir_, std::shared_ptr<const RenameFailures> failures_)
        : dir(std::move(dir_)), failures(std::move(failures_)) {}

    std::vector<VirtualFile> GetFiles() const override {
        std::vector<VirtualFile> out;
        for (const auto& file : dir->GetFiles()) {
            out.push_back(std::make_shared<RenameFailingFile>(file, failures));
        }
        return out;
    }
    std::vector<VirtualDir> GetSubdirectories() const override {
        std::vector<VirtualDir> out;
        for (const auto& subdir : dir->GetSubdirectories()) {
            out.push_back(std::make_shared<RenameFailingDirectory>(subdir, failures));
        }
        return out;
    }
    bool IsWritable() const override {
        return dir->IsWritable();
    }
    bool IsReadable() const override {
        return dir->IsReadable();
    }
    std::string GetName() const override {
        return dir->GetName();
    }
    VirtualDir GetParentDirectory() const override {
        return dir->GetParentDirectory();
    }
    VirtualDir CreateSubdirectory(std::string_view name) override {
        const auto subdir = dir->CreateSubdirectory(name);
        return subdir ? std::make_shared<RenameFailingDirectory>(subdir, failures) : nullptr;
    }
    VirtualFile CreateFile(std::string_view name) override {
        const auto file = dir->CreateFile(name);
        return file ? std::make_shared<RenameFailingFile>(file, failures) : nullptr;
    }
    bool DeleteSubdirectory(std::string_view name) override {
        return dir->DeleteSubdirectory(name);
    }
    bool DeleteFile(std::string_view name) override {
        return dir->DeleteFile(name);
    }
    bool Rename(std::string_view name) override {
        return dir->Rename(name);
    }

private:
    VirtualDir dir;
    std::shared_ptr<const RenameFailures> failures;
};

constexpr std::array kLayouts{
    Layout::CanonicalFile,  Layout::UppercaseFile, Layout::FlatUpperFile,
    Layout::FlatLowerFile,  Layout::CnmtFile,     Layout::FolderSingle,
    Layout::FolderSplit,    Layout::FlatFolderSplit,
};

std::string LayoutName(Layout layout) {
    switch (layout) {
    case Layout::CanonicalFile:
        return "canonical file";
    case Layout::UppercaseFile:
        return "uppercase file";
    case Layout::FlatUpperFile:
        return "flat uppercase file";
    case Layout::FlatLowerFile:
        return "flat lowercase file";
    case Layout::CnmtFile:
        return "flat .cnmt.nca file";
    case Layout::FolderSingle:
        return "single-file folder";
    case Layout::FolderSplit:
        return "split-file folder";
    case Layout::FlatFolderSplit:
        return "flat split-file folder";
    }
    return {};
}

} // namespace

TEST_CASE("Installing over an installed NCA replaces every supported storage layout",
          "[core][file_sys][nand_install]") {
    constexpr u64 TitleId = 0x0100ABCD00010000ULL;
    const auto old_nca = MakeSyntheticNca(TitleId, 0x11);
    const auto new_nca = MakeSyntheticNca(TitleId, 0x33);
    REQUIRE(old_nca.id != new_nca.id);

    for (const auto layout : kLayouts) {
        DYNAMIC_SECTION("existing layout is " << LayoutName(layout)) {
            const Tests::TempDir temp{"lichii-registered-replace"};
            TestCache test{temp};
            const auto old_path = OldPathFor(new_nca.id, layout);
            const auto canonical_path = NcaRelativePath(new_nca.id, false, true, false);
            PlaceOldNca(test.root, new_nca.id, layout, old_nca.bytes);

            const NCA nca{std::make_shared<VectorVfsFile>(new_nca.bytes, "new.nca")};
            REQUIRE(nca.GetStatus() == Loader::ResultStatus::Success);
            CHECK(test.cache.InstallEntry(nca, TitleType::Application, true, &VfsRawCopy) ==
                  InstallResult::Success);

            {
                const auto installed = test.root->GetFileRelative(canonical_path);
                REQUIRE(installed != nullptr);
                CHECK(installed->ReadAllBytes() == new_nca.bytes);
            }
            const auto nca_dir = test.root->GetDirectoryRelative(NcaDirName(new_nca.id));
            REQUIRE(nca_dir != nullptr);
            {
                const auto files = nca_dir->GetFiles();
                REQUIRE(files.size() == 1);
                CHECK(files[0]->GetName() ==
                      fmt::format("{}.nca", Common::HexToString(new_nca.id, false)));
            }
            CHECK(test.root->GetFiles().empty());
            CHECK(test.root->GetDirectoryRelative(old_path) == nullptr);

            const auto entry = test.cache.GetEntryRaw(TitleId, ContentRecordType::Program);
            REQUIRE(entry != nullptr);
            CHECK(entry->ReadAllBytes() == new_nca.bytes);
            CheckNoTemporaryEntries(test.root);
        }
    }
}

TEST_CASE("Deleting an installed NCA removes every supported storage layout",
          "[core][file_sys][nand_install]") {
    constexpr u64 TitleId = 0x0100ABCD00010000ULL;
    const auto old_nca = MakeSyntheticNca(TitleId, 0x11);
    for (const auto layout : kLayouts) {
        DYNAMIC_SECTION("existing layout is " << LayoutName(layout)) {
            const Tests::TempDir temp{"lichii-registered-delete"};
            TestCache test{temp};
            const auto old_path = OldPathFor(old_nca.id, layout);
            PlaceOldNca(test.root, old_nca.id, layout, old_nca.bytes);
            CHECK(test.cache.Delete(old_nca.id));
            CHECK(test.root->GetFileRelative(old_path) == nullptr);
            CHECK(test.root->GetDirectoryRelative(old_path) == nullptr);
            CheckNoTemporaryEntries(test.root);
        }
    }
}

TEST_CASE("A failed NCA replace keeps the installed copy and reports failure",
          "[core][file_sys][nand_install]") {
    constexpr u64 TitleId = 0x0100ABCD00010000ULL;
    const auto old_nca = MakeSyntheticNca(TitleId, 0x11);
    const auto new_nca = MakeSyntheticNca(TitleId, 0x33);

    const auto failing_copy = [](const VirtualFile& src, const VirtualFile& dest, std::size_t) {
        if (!dest->Resize(src->GetSize())) {
            return false;
        }
        std::vector<u8> partial(std::min<std::size_t>(src->GetSize(), 32), 0xEE);
        dest->Write(partial.data(), partial.size(), 0);
        return false;
    };
    const auto short_copy = [](const VirtualFile& src, const VirtualFile& dest, std::size_t) {
        const auto half = src->GetSize() / 2;
        if (!dest->Resize(half)) {
            return false;
        }
        std::vector<u8> partial(half, 0xCC);
        return dest->Write(partial.data(), partial.size(), 0) == partial.size();
    };

    constexpr std::array layouts{Layout::CanonicalFile, Layout::FolderSingle,
                                 Layout::FolderSplit,    Layout::FlatFolderSplit,
                                 Layout::FlatUpperFile};
    for (const auto layout : layouts) {
        DYNAMIC_SECTION("existing layout is " << LayoutName(layout)) {
            for (const bool short_write : {false, true}) {
                const auto copy_name = short_write
                                           ? "copy writes a prefix and reports success"
                                           : "copy fails after writing a prefix";
                DYNAMIC_SECTION(copy_name) {
                    const Tests::TempDir temp{"lichii-registered-failed"};
                    TestCache test{temp};
                    const auto old_path = OldPathFor(new_nca.id, layout);
                    const auto canonical_path = NcaRelativePath(new_nca.id, false, true, false);
                    PlaceOldNca(test.root, new_nca.id, layout, old_nca.bytes);

                    const NCA nca{std::make_shared<VectorVfsFile>(new_nca.bytes, "new.nca")};
                    REQUIRE(nca.GetStatus() == Loader::ResultStatus::Success);
                    CHECK(test.cache.InstallEntry(nca, TitleType::Application, true,
                                                  short_write ? short_copy : failing_copy) ==
                          InstallResult::ErrorCopyFailed);

                    {
                        const auto entry = test.cache.GetEntryRaw(TitleId,
                                                                  ContentRecordType::Program);
                        REQUIRE(entry != nullptr);
                        CHECK(entry->ReadAllBytes() == old_nca.bytes);
                    }
                    const bool is_folder = layout == Layout::FolderSingle ||
                                           layout == Layout::FolderSplit ||
                                           layout == Layout::FlatFolderSplit;
                    if (is_folder) {
                        REQUIRE(test.root->GetDirectoryRelative(old_path) != nullptr);
                    } else {
                        const auto kept = test.root->GetFileRelative(old_path);
                        REQUIRE(kept != nullptr);
                        CHECK(kept->ReadAllBytes() == old_nca.bytes);
                    }
                    if (old_path != canonical_path || is_folder) {
                        CHECK(test.root->GetFileRelative(canonical_path) == nullptr);
                    }
                    CheckNoTemporaryEntries(test.root);
                }
            }
        }
    }
}

TEST_CASE("A container install keeps the installed title until the replacement succeeds",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    const auto old_title = MakeInstallTitle(Update, TitleType::Update, 0x10000, 'b', '2');
    const auto new_title = MakeInstallTitle(Update, TitleType::Update, 0x20000, 'd', '4');
    const auto old_meta_id = Common::HexStringToArray<16>(std::string(32, 'b'));
    const auto old_content_id = Common::HexStringToArray<16>(std::string(32, '2'));
    const auto new_meta_id = Common::HexStringToArray<16>(std::string(32, 'd'));
    const auto new_content_id = Common::HexStringToArray<16>(std::string(32, '4'));

    for (const bool flat : {true, false}) {
        const auto layout_name = flat ? "old title is stored flat"
                                      : "old title is stored in the two-digit directory";
        DYNAMIC_SECTION(layout_name) {
            for (const int fail_at : {0, 1, 2}) {
                const auto outcome_name = fail_at == 0   ? "the container install succeeds"
                                          : fail_at == 1 ? "the content copy fails"
                                                         : "the metadata copy fails";
                DYNAMIC_SECTION(outcome_name) {
                    const Tests::TempDir temp{"lichii-registered-container"};
                    TestCache test{temp};
                    const auto old_meta_path =
                        flat ? NcaRelativePath(old_meta_id, false, false, true)
                             : NcaRelativePath(old_meta_id, false, true, false);
                    const auto old_content_path =
                        flat ? NcaRelativePath(old_content_id, false, false, false)
                             : NcaRelativePath(old_content_id, false, true, false);
                    WriteFile(test.root, old_meta_path, old_title.meta_bytes);
                    WriteFile(test.root, old_content_path, old_title.content_bytes);
                    test.cache.Refresh();
                    REQUIRE(test.cache.HasEntry(Update, ContentRecordType::Meta));
                    REQUIRE(test.cache.GetEntryVersion(Update) == 0x10000);

                    int copies = 0;
                    const auto fail_copy = [&copies, fail_at](const VirtualFile& src,
                                                             const VirtualFile& dest,
                                                             std::size_t block_size) {
                        if (fail_at == 0 || ++copies != fail_at) {
                            return VfsRawCopy(src, dest, block_size);
                        }
                        if (!dest->Resize(src->GetSize())) {
                            return false;
                        }
                        std::vector<u8> partial(std::min<std::size_t>(src->GetSize(), 16), 0xEE);
                        dest->Write(partial.data(), partial.size(), 0);
                        return false;
                    };
                    const auto container = std::make_shared<VectorVfsFile>(
                        MakePfs0WithFiles({{new_title.meta_name, new_title.meta_bytes},
                                           {new_title.content_name, new_title.content_bytes}}),
                        "update.nsp");
                    const VfsCopyFunction copy =
                        fail_at == 0 ? VfsCopyFunction{&VfsRawCopy} : VfsCopyFunction{fail_copy};
                    const auto result =
                        ContentManager::InstallContainer(test.cache, container, copy);

                    const auto new_meta_path = NcaRelativePath(new_meta_id, false, true, false);
                    const auto new_content_path =
                        NcaRelativePath(new_content_id, false, true, false);
                    if (fail_at != 0) {
                        CHECK(result == ContentManager::InstallResult::Failure);
                        {
                            const auto kept_meta = test.root->GetFileRelative(old_meta_path);
                            const auto kept_content = test.root->GetFileRelative(old_content_path);
                            REQUIRE(kept_meta != nullptr);
                            REQUIRE(kept_content != nullptr);
                            CHECK(kept_meta->ReadAllBytes() == old_title.meta_bytes);
                            CHECK(kept_content->ReadAllBytes() == old_title.content_bytes);
                        }
                        CHECK(test.root->GetFileRelative(new_meta_path) == nullptr);
                        CHECK(test.root->GetFileRelative(new_content_path) == nullptr);
                        test.cache.Refresh();
                        REQUIRE(test.cache.HasEntry(Update, ContentRecordType::Meta));
                        CHECK(test.cache.GetEntryVersion(Update) == 0x10000);
                        const auto entry =
                            test.cache.GetEntryRaw(Update, ContentRecordType::Program);
                        REQUIRE(entry != nullptr);
                        CHECK(entry->ReadAllBytes() == old_title.content_bytes);
                    } else {
                        CHECK(result == ContentManager::InstallResult::Overwrite);
                        CHECK(test.root->GetFileRelative(old_meta_path) == nullptr);
                        CHECK(test.root->GetFileRelative(old_content_path) == nullptr);
                        {
                            const auto installed_meta = test.root->GetFileRelative(new_meta_path);
                            const auto installed_content =
                                test.root->GetFileRelative(new_content_path);
                            REQUIRE(installed_meta != nullptr);
                            REQUIRE(installed_content != nullptr);
                            CHECK(installed_meta->ReadAllBytes() == new_title.meta_bytes);
                            CHECK(installed_content->ReadAllBytes() == new_title.content_bytes);
                        }
                        REQUIRE(test.cache.HasEntry(Update, ContentRecordType::Meta));
                        CHECK(test.cache.GetEntryVersion(Update) == 0x20000);
                        const auto entry =
                            test.cache.GetEntryRaw(Update, ContentRecordType::Program);
                        REQUIRE(entry != nullptr);
                        CHECK(entry->ReadAllBytes() == new_title.content_bytes);
                    }
                    CheckNoTemporaryEntries(test.root);
                }
            }
        }
    }
}

namespace {

struct InterruptedInstall {
    const char* name;
    VirtualFile old_container;
    VirtualFile new_container;
    std::vector<u64> shown_ids;
};

VirtualFile MakeContainer(u64 title_id, TitleType type, u32 version, char meta_digit,
                          char first_digit, char second_digit, bool two_programs = false) {
    CNMTHeader header{};
    header.title_id = title_id;
    header.title_version = version;
    header.type = type;
    header.table_offset = sizeof(OptionalHeader);
    header.number_content_entries = 2;
    std::vector<ContentRecord> records;
    std::vector<std::pair<std::string, std::vector<u8>>> files;
    for (const char digit : {first_digit, second_digit}) {
        const bool program = digit == first_digit && type != TitleType::AOC;
        ContentRecord record{};
        record.nca_id = Common::HexStringToArray<16>(std::string(32, digit));
        record.type = program                ? ContentRecordType::Program
                      : digit == first_digit ? ContentRecordType::Data
                                             : ContentRecordType::HtmlDocument;
        if (two_programs && digit == second_digit) {
            // A patch for the second program of the game
            record.type = ContentRecordType::Program;
            record.id_offset = 1;
            records.push_back(record);
            files.emplace_back(std::string(32, digit) + ".nca",
                               MakeSubPatchNca(title_id + 1, NcaHeader::ContentType::Program,
                                               static_cast<u8>(digit)));
            continue;
        }
        records.push_back(record);
        files.emplace_back(
            std::string(32, digit) + ".nca",
            MakeDiscoveryNca(
                title_id, program ? NcaHeader::ContentType::Program : NcaHeader::ContentType::Data,
                MakePfs0WithFiles({{"main", {static_cast<u8>(digit)}}})));
    }
    const CNMT cnmt{header, {}, records, {}};
    files.emplace_back(std::string(32, meta_digit) + ".cnmt.nca",
                       MakeDiscoveryNca(title_id, NcaHeader::ContentType::Meta,
                                        MakePfs0WithFiles({{"title.cnmt", cnmt.Serialize()}})));
    return std::make_shared<VectorVfsFile>(MakePfs0WithFiles(files), "title.nsp");
}

// What a cache shows of a title: its version, and each kind of content with its bytes.
std::pair<std::optional<u32>, std::vector<std::vector<u8>>> ShownOf(const RegisteredCache& cache,
                                                                    u64 title_id) {
    std::vector<std::vector<u8>> contents;
    for (const auto type :
         {ContentRecordType::Program, ContentRecordType::Data, ContentRecordType::HtmlDocument}) {
        const auto entry = cache.GetEntryRaw(title_id, type);
        contents.push_back(entry != nullptr ? entry->ReadAllBytes() : std::vector<u8>{});
    }
    return {cache.GetEntryVersion(title_id), std::move(contents)};
}

} // namespace

TEST_CASE("A container install that ends during a copy keeps showing the installed version",
          "[core][file_sys][nand_install]") {
    constexpr u64 Update = 0x0100ABCD00010800ULL;
    constexpr u64 SubTitle = Update + 1;
    constexpr u64 AddOn = 0x0100ABCD00011001ULL;
    const std::vector<InterruptedInstall> installs{
        {"first install",
         nullptr,
         MakeContainer(Update, TitleType::Update, 0x20000, 'd', '4', '5'),
         {Update}},
        {"newer version",
         MakeContainer(Update, TitleType::Update, 0x10000, 'b', '2', '3'),
         MakeContainer(Update, TitleType::Update, 0x20000, 'd', '4', '5'),
         {Update}},
        {"add-on",
         MakeContainer(AddOn, TitleType::AOC, 1, 'b', '2', '3'),
         MakeContainer(AddOn, TitleType::AOC, 2, 'd', '4', '5'),
         {AddOn}},
        {"newer version for two programs",
         MakeContainer(Update, TitleType::Update, 0x10000, 'b', '2', '3', true),
         MakeContainer(Update, TitleType::Update, 0x20000, 'd', '4', '5', true),
         {Update, SubTitle}},
    };
    constexpr int NumCopies = 3;
    for (const auto& install : installs) {
        for (int at = 1; at <= NumCopies; ++at) {
            DYNAMIC_SECTION(install.name << ", copy " << at) {
                const Tests::TempDir temp{"lichii-registered-interrupted"};
                TestCache test{temp};
                if (install.old_container != nullptr) {
                    REQUIRE(ContentManager::InstallContainer(test.cache, install.old_container,
                                                             &VfsRawCopy) ==
                            ContentManager::InstallResult::Success);
                }
                const auto files_before = SnapshotFiles(test.root);
                std::vector<std::pair<std::optional<u32>, std::vector<std::vector<u8>>>> before;
                for (const u64 id : install.shown_ids) {
                    before.push_back(ShownOf(test.cache, id));
                }
                REQUIRE(before.front().first.has_value() == (install.old_container != nullptr));

                // Half of this copy gets there. What is on the disk then is all that is left if
                // the process ends, and if it goes on, the copy fails.
                int copies = 0;
                std::vector<std::pair<std::string, std::vector<u8>>> left;
                const VfsCopyFunction copy = [&](const VirtualFile& src, const VirtualFile& dest,
                                                 std::size_t block_size) {
                    if (++copies != at) {
                        return VfsRawCopy(src, dest, block_size);
                    }
                    auto half = src->ReadAllBytes();
                    half.resize(half.size() / 2);
                    WriteBytes(dest, half);
                    left = SnapshotFiles(test.root);
                    return false;
                };
                CHECK(ContentManager::InstallContainer(test.cache, install.new_container, copy) ==
                      ContentManager::InstallResult::Failure);
                REQUIRE(copies == at);
                CHECK(SnapshotFiles(test.root) == files_before);

                const Tests::TempDir next_temp{"lichii-registered-next-start"};
                TestCache next{next_temp};
                for (const auto& [path, bytes] : left) {
                    WriteFile(next.root, path, bytes);
                }
                next.cache.Refresh();
                for (std::size_t i = 0; i < install.shown_ids.size(); ++i) {
                    CHECK(ShownOf(test.cache, install.shown_ids[i]) == before[i]);
                    // The records of other programs are written just before the metadata.
                    if (at < NumCopies || i == 0) {
                        CHECK(ShownOf(next.cache, install.shown_ids[i]) == before[i]);
                    }
                }

                // Installing it again leaves nothing of the first try.
                CHECK(ContentManager::InstallContainer(next.cache, install.new_container,
                                                       &VfsRawCopy) ==
                      (install.old_container != nullptr ? ContentManager::InstallResult::Overwrite
                                                        : ContentManager::InstallResult::Success));
                const Tests::TempDir clean_temp{"lichii-registered-clean"};
                TestCache clean{clean_temp};
                REQUIRE(ContentManager::InstallContainer(clean.cache, install.new_container,
                                                         &VfsRawCopy) ==
                        ContentManager::InstallResult::Success);
                CHECK(SnapshotFiles(next.root) == SnapshotFiles(clean.root));
            }
        }
    }
}

TEST_CASE("Reinstalling a multiprogram update keeps its sub-patch yuzu_meta record",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 SubTitle = Update + 1;

    const auto update = MakeSubPatchUpdate(Update, SubTitle, 0x20000, 'e', '5', 0x55);
    const auto sub_id = Common::HexStringToArray<16>(std::string(32, '5'));

    const Tests::TempDir temp{"lichii-registered-subpatch"};
    TestCache test{temp};
    CHECK(ContentManager::InstallContainer(test.cache, update.container, &VfsRawCopy) ==
          ContentManager::InstallResult::Success);
    const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
    REQUIRE(meta_dir != nullptr);
    REQUIRE(meta_dir->GetFile(update.record_name) != nullptr);

    CHECK(ContentManager::InstallContainer(test.cache, update.container, &VfsRawCopy) ==
          ContentManager::InstallResult::Overwrite);
    const auto persisted = meta_dir->GetFile(update.record_name);
    REQUIRE(persisted != nullptr);
    const CNMT persisted_cnmt{persisted};
    const auto records = persisted_cnmt.GetContentRecords();
    REQUIRE(records.size() == 1);
    CHECK(records[0].nca_id == sub_id);
    CHECK(records[0].type == ContentRecordType::Program);
    const auto entry = test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program);
    REQUIRE(entry != nullptr);
    CHECK(entry->ReadAllBytes() == update.sub_nca);
}

TEST_CASE("Multiprogram update upgrade replaces the sub-patch record and restores it on failure",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 SubTitle = Update + 1;
    const auto old_update = MakeSubPatchUpdate(Update, SubTitle, 0x20000, 'e', '5', 0x11);
    const auto new_update = MakeSubPatchUpdate(Update, SubTitle, 0x30000, 'f', '6', 0x22);
    const auto old_id = Common::HexStringToArray<16>(std::string(32, '5'));
    const auto new_id = Common::HexStringToArray<16>(std::string(32, '6'));
    const auto old_path = NcaRelativePath(old_id, false, true, false);
    const auto new_path = NcaRelativePath(new_id, false, true, false);

    const Tests::TempDir temp{"lichii-registered-subpatch-upgrade"};
    TestCache test{temp};
    REQUIRE(ContentManager::InstallContainer(test.cache, old_update.container, &VfsRawCopy) ==
            ContentManager::InstallResult::Success);
    REQUIRE(test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program) != nullptr);

    SECTION("upgrade replaces the record and removes the old sub-patch NCA") {
        CHECK(ContentManager::InstallContainer(test.cache, new_update.container, &VfsRawCopy) ==
              ContentManager::InstallResult::Overwrite);
        const auto entry = test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program);
        REQUIRE(entry != nullptr);
        CHECK(entry->ReadAllBytes() == new_update.sub_nca);
        CHECK(test.root->GetFileRelative(old_path) == nullptr);
        CHECK(test.root->GetFileRelative(new_path) != nullptr);
        const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
        REQUIRE(meta_dir != nullptr);
        const auto persisted = meta_dir->GetFile(new_update.record_name);
        REQUIRE(persisted != nullptr);
        const CNMT persisted_cnmt{persisted};
        const auto records = persisted_cnmt.GetContentRecords();
        REQUIRE(records.size() == 1);
        CHECK(records[0].nca_id == new_id);
    }
    SECTION("failed upgrade restores the old record and keeps the old NCA") {
        int copies = 0;
        const auto fail_second_copy = [&copies](const VirtualFile& src, const VirtualFile& dest,
                                               std::size_t block_size) {
            if (++copies == 1) {
                return VfsRawCopy(src, dest, block_size);
            }
            if (!dest->Resize(src->GetSize())) {
                return false;
            }
            std::vector<u8> partial(std::min<std::size_t>(src->GetSize(), 16), 0xEE);
            dest->Write(partial.data(), partial.size(), 0);
            return false;
        };
        CHECK(ContentManager::InstallContainer(test.cache, new_update.container,
                                               VfsCopyFunction{fail_second_copy}) ==
              ContentManager::InstallResult::Failure);
        const auto entry = test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program);
        REQUIRE(entry != nullptr);
        CHECK(entry->ReadAllBytes() == old_update.sub_nca);
        CHECK(test.root->GetFileRelative(old_path) != nullptr);
        CHECK(test.root->GetFileRelative(new_path) == nullptr);
        const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
        REQUIRE(meta_dir != nullptr);
        const auto persisted = meta_dir->GetFile(old_update.record_name);
        REQUIRE(persisted != nullptr);
        const CNMT persisted_cnmt{persisted};
        const auto records = persisted_cnmt.GetContentRecords();
        REQUIRE(records.size() == 1);
        CHECK(records[0].nca_id == old_id);
    }
}

TEST_CASE("A failed multiprogram update restores the sub-patch record when its metadata fails",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 SubTitle = Update + 1;
    const auto old_update = MakeSubPatchUpdate(Update, SubTitle, 0x20000, 'e', '5', 0x11);
    const auto new_update = MakeSubPatchUpdate(Update, SubTitle, 0x30000, 'f', '6', 0x22, '7');
    const auto old_sub_id = Common::HexStringToArray<16>(std::string(32, '5'));
    const auto new_sub_id = Common::HexStringToArray<16>(std::string(32, '6'));
    const auto new_extra_id = Common::HexStringToArray<16>(std::string(32, '7'));
    const auto old_sub_path = NcaRelativePath(old_sub_id, false, true, false);
    const auto new_sub_path = NcaRelativePath(new_sub_id, false, true, false);
    const auto new_extra_path = NcaRelativePath(new_extra_id, false, true, false);

    const Tests::TempDir temp{"lichii-registered-subpatch-late"};
    TestCache test{temp};
    REQUIRE(ContentManager::InstallContainer(test.cache, old_update.container, &VfsRawCopy) ==
            ContentManager::InstallResult::Success);
    REQUIRE(test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program) != nullptr);

    int copies = 0;
    const auto fail_third_copy = [&copies](const VirtualFile& src, const VirtualFile& dest,
                                           std::size_t block_size) {
        if (++copies <= 2) {
            return VfsRawCopy(src, dest, block_size);
        }
        if (!dest->Resize(src->GetSize())) {
            return false;
        }
        std::vector<u8> partial(std::min<std::size_t>(src->GetSize(), 16), 0xEE);
        dest->Write(partial.data(), partial.size(), 0);
        return false;
    };
    CHECK(ContentManager::InstallContainer(test.cache, new_update.container,
                                           VfsCopyFunction{fail_third_copy}) ==
          ContentManager::InstallResult::Failure);

    const auto entry = test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program);
    REQUIRE(entry != nullptr);
    CHECK(entry->ReadAllBytes() == old_update.sub_nca);
    CHECK(test.root->GetFileRelative(old_sub_path) != nullptr);
    CHECK(test.root->GetFileRelative(new_sub_path) == nullptr);
    CHECK(test.root->GetFileRelative(new_extra_path) == nullptr);
    const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
    REQUIRE(meta_dir != nullptr);
    const auto persisted = meta_dir->GetFile(old_update.record_name);
    REQUIRE(persisted != nullptr);
    const CNMT persisted_cnmt{persisted};
    const auto records = persisted_cnmt.GetContentRecords();
    REQUIRE(records.size() == 1);
    CHECK(records[0].nca_id == old_sub_id);
    CHECK(test.cache.GetEntryVersion(Update) == 0x20000);
}

TEST_CASE("Two patch NCAs of one sub-title keep both records and restore the old file",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 SubTitle = Update + 1;
    const auto old_update = MakeSubPatchUpdate(Update, SubTitle, 0x20000, 'e', '5', 0x11);
    const auto new_update = MakeDualSubPatchUpdate(Update, SubTitle, 0x30000, 'f', '8', 0x22, '9',
                                                   0x33, '7');
    const auto old_id = Common::HexStringToArray<16>(std::string(32, '5'));
    const auto old_path = NcaRelativePath(old_id, false, true, false);
    const auto program_path = NcaRelativePath(new_update.program_id, false, true, false);
    const auto data_path = NcaRelativePath(new_update.data_id, false, true, false);
    const auto extra_path = NcaRelativePath(new_update.extra_id, false, true, false);

    const Tests::TempDir temp{"lichii-registered-dual-subpatch"};
    TestCache test{temp};
    REQUIRE(ContentManager::InstallContainer(test.cache, old_update.container, &VfsRawCopy) ==
            ContentManager::InstallResult::Success);
    const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
    REQUIRE(meta_dir != nullptr);
    std::vector<u8> old_meta_bytes;
    {
        const auto old_meta_file = meta_dir->GetFile(old_update.record_name);
        REQUIRE(old_meta_file != nullptr);
        old_meta_bytes = old_meta_file->ReadAllBytes();
    }

    SECTION("both records are kept") {
        CHECK(ContentManager::InstallContainer(test.cache, new_update.container, &VfsRawCopy) ==
              ContentManager::InstallResult::Overwrite);
        const auto persisted = meta_dir->GetFile(new_update.record_name);
        REQUIRE(persisted != nullptr);
        const CNMT persisted_cnmt{persisted};
        const auto records = persisted_cnmt.GetContentRecords();
        REQUIRE(records.size() == 2);
        CHECK(records[0].nca_id == new_update.program_id);
        CHECK(records[0].type == ContentRecordType::Program);
        CHECK(records[1].nca_id == new_update.data_id);
        CHECK(records[1].type == ContentRecordType::Data);
        const auto program = test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program);
        REQUIRE(program != nullptr);
        CHECK(program->ReadAllBytes() == new_update.program_nca);
        const auto data = test.cache.GetEntryRaw(SubTitle, ContentRecordType::Data);
        REQUIRE(data != nullptr);
        CHECK(data->ReadAllBytes() == new_update.data_nca);
        CHECK(test.root->GetFileRelative(old_path) == nullptr);
        CHECK(test.root->GetFileRelative(program_path) != nullptr);
        CHECK(test.root->GetFileRelative(data_path) != nullptr);
        CheckNoTemporaryEntries(test.root);
    }
    SECTION("a metadata failure restores the old file") {
        int copies = 0;
        const auto fail_fourth_copy = [&copies](const VirtualFile& src, const VirtualFile& dest,
                                                std::size_t block_size) {
            if (++copies <= 3) {
                return VfsRawCopy(src, dest, block_size);
            }
            if (!dest->Resize(src->GetSize())) {
                return false;
            }
            std::vector<u8> partial(std::min<std::size_t>(src->GetSize(), 16), 0xEE);
            dest->Write(partial.data(), partial.size(), 0);
            return false;
        };
        CHECK(ContentManager::InstallContainer(test.cache, new_update.container,
                                               VfsCopyFunction{fail_fourth_copy}) ==
              ContentManager::InstallResult::Failure);
        const auto persisted = meta_dir->GetFile(new_update.record_name);
        REQUIRE(persisted != nullptr);
        CHECK(persisted->ReadAllBytes() == old_meta_bytes);
        const CNMT persisted_cnmt{persisted};
        const auto records = persisted_cnmt.GetContentRecords();
        REQUIRE(records.size() == 1);
        CHECK(records[0].nca_id == old_id);
        const auto program = test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program);
        REQUIRE(program != nullptr);
        CHECK(program->ReadAllBytes() == old_update.sub_nca);
        CHECK(test.root->GetFileRelative(old_path) != nullptr);
        CHECK(test.root->GetFileRelative(program_path) == nullptr);
        CHECK(test.root->GetFileRelative(data_path) == nullptr);
        CHECK(test.root->GetFileRelative(extra_path) == nullptr);
        CheckNoTemporaryEntries(test.root);
    }
    SECTION("a failure to write the second record restores the old file") {
        const auto files_before = SnapshotFiles(test.root);
        // The first record is moved to this name before the two are written as one file.
        const auto blocked = new_update.record_name + ".meta.bak";
        REQUIRE(meta_dir->CreateSubdirectory(blocked) != nullptr);
        CHECK(ContentManager::InstallContainer(test.cache, new_update.container, &VfsRawCopy) ==
              ContentManager::InstallResult::Failure);
        CHECK(SnapshotFiles(test.root) == files_before);
        const auto program = test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program);
        REQUIRE(program != nullptr);
        CHECK(program->ReadAllBytes() == old_update.sub_nca);
        REQUIRE(meta_dir->DeleteSubdirectory(blocked));
    }
    SECTION("a failure on later content keeps the old file") {
        int copies = 0;
        const auto fail_third_copy = [&copies](const VirtualFile& src, const VirtualFile& dest,
                                               std::size_t block_size) {
            if (++copies <= 2) {
                return VfsRawCopy(src, dest, block_size);
            }
            if (!dest->Resize(src->GetSize())) {
                return false;
            }
            std::vector<u8> partial(std::min<std::size_t>(src->GetSize(), 16), 0xEE);
            dest->Write(partial.data(), partial.size(), 0);
            return false;
        };
        CHECK(ContentManager::InstallContainer(test.cache, new_update.container,
                                               VfsCopyFunction{fail_third_copy}) ==
              ContentManager::InstallResult::Failure);
        const auto persisted = meta_dir->GetFile(new_update.record_name);
        REQUIRE(persisted != nullptr);
        CHECK(persisted->ReadAllBytes() == old_meta_bytes);
        const CNMT persisted_cnmt{persisted};
        const auto records = persisted_cnmt.GetContentRecords();
        REQUIRE(records.size() == 1);
        CHECK(records[0].nca_id == old_id);
        CHECK(test.root->GetFileRelative(old_path) != nullptr);
        CHECK(test.root->GetFileRelative(program_path) == nullptr);
        CHECK(test.root->GetFileRelative(data_path) == nullptr);
        CHECK(test.root->GetFileRelative(extra_path) == nullptr);
        CheckNoTemporaryEntries(test.root);
    }
}

TEST_CASE("A failed first install clears metadata cached by Refresh",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 SubTitle = Update + 1;
    const auto update = MakeSubPatchUpdate(Update, SubTitle, 0x30000, 'f', '6', 0x22, '7');

    const Tests::TempDir temp{"lichii-registered-first-failure"};
    TestCache test{temp};
    int copies = 0;
    const auto fail_third_copy = [&copies](const VirtualFile& src, const VirtualFile& dest,
                                           std::size_t block_size) {
        if (++copies <= 2) {
            return VfsRawCopy(src, dest, block_size);
        }
        if (!dest->Resize(src->GetSize())) {
            return false;
        }
        std::vector<u8> partial(std::min<std::size_t>(src->GetSize(), 16), 0xEE);
        dest->Write(partial.data(), partial.size(), 0);
        return false;
    };
    CHECK(ContentManager::InstallContainer(test.cache, update.container,
                                           VfsCopyFunction{fail_third_copy}) ==
          ContentManager::InstallResult::Failure);

    CHECK_FALSE(test.cache.HasEntry(Update, ContentRecordType::Meta));
    CHECK_FALSE(test.cache.GetEntryVersion(Update).has_value());
    CHECK_FALSE(test.cache.GetEntryVersion(SubTitle).has_value());
    CHECK(test.cache.ListEntriesFilter(TitleType::Update, ContentRecordType::Meta, Update).empty());
    CHECK(test.cache.ListEntriesFilter(std::nullopt, std::nullopt, Update).empty());
    CHECK(test.cache.ListEntriesFilter(std::nullopt, std::nullopt, SubTitle).empty());
    CHECK(test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program) == nullptr);
    const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
    if (meta_dir != nullptr) {
        CHECK(meta_dir->GetFiles().empty());
    }
    CheckNoTemporaryEntries(test.root);
}

TEST_CASE("Temporary and backup files from an interrupted replace are ignored and cleaned on reinstall",
          "[core][file_sys][nand_install]") {
    constexpr u64 TitleId = 0x0100ABCD00010000ULL;
    const auto old_nca = MakeSyntheticNca(TitleId, 0x11);
    const auto new_nca = MakeSyntheticNca(TitleId, 0x33);
    for (const auto layout : kLayouts) {
        DYNAMIC_SECTION("interrupted layout is " << LayoutName(layout)) {
            const Tests::TempDir temp{"lichii-registered-interrupted"};
            TestCache test{temp};
            const auto old_path = OldPathFor(new_nca.id, layout);
            const auto canonical_path = NcaRelativePath(new_nca.id, false, true, false);
            const bool is_folder = layout == Layout::FolderSingle ||
                                   layout == Layout::FolderSplit ||
                                   layout == Layout::FlatFolderSplit;
            if (is_folder) {
                WriteFolder(test.root, old_path + ".bak", old_nca.bytes, 2);
            } else {
                WriteFile(test.root, old_path + ".bak", old_nca.bytes);
            }
            WriteFile(test.root, canonical_path + ".tmp", new_nca.bytes);
            test.cache.Refresh();
            CHECK(test.cache.ListEntriesFilter().empty());
            CHECK_FALSE(test.cache.GetEntryVersion(TitleId).has_value());
            CHECK(test.cache.GetEntryRaw(TitleId, ContentRecordType::Program) == nullptr);

            const NCA nca{std::make_shared<VectorVfsFile>(new_nca.bytes, "new.nca")};
            REQUIRE(nca.GetStatus() == Loader::ResultStatus::Success);
            CHECK(test.cache.InstallEntry(nca, TitleType::Application, true, &VfsRawCopy) ==
                  InstallResult::Success);
            {
                const auto installed = test.root->GetFileRelative(canonical_path);
                REQUIRE(installed != nullptr);
                CHECK(installed->ReadAllBytes() == new_nca.bytes);
            }
            const auto entry = test.cache.GetEntryRaw(TitleId, ContentRecordType::Program);
            REQUIRE(entry != nullptr);
            CHECK(entry->ReadAllBytes() == new_nca.bytes);
            CheckNoTemporaryEntries(test.root);
        }
    }
}

TEST_CASE("A backed-up sub-patch metadata file is ignored and cleaned on reinstall",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 SubTitle = Update + 1;
    const auto update = MakeSubPatchUpdate(Update, SubTitle, 0x20000, 'e', '5', 0x11);
    const auto old_id = Common::HexStringToArray<16>(std::string(32, '5'));

    const Tests::TempDir temp{"lichii-registered-interrupted-meta"};
    TestCache test{temp};
    REQUIRE(ContentManager::InstallContainer(test.cache, update.container, &VfsRawCopy) ==
            ContentManager::InstallResult::Success);
    const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
    REQUIRE(meta_dir != nullptr);
    {
        const auto old_file = meta_dir->GetFile(update.record_name);
        REQUIRE(old_file != nullptr);
        REQUIRE(old_file->Rename(update.record_name + ".bak"));
    }

    RegisteredCache restarted{test.root};
    CHECK(restarted.HasEntry(Update, ContentRecordType::Meta));
    CHECK_FALSE(restarted.GetEntryVersion(SubTitle).has_value());
    CHECK(restarted.GetEntryRaw(SubTitle, ContentRecordType::Program) == nullptr);

    CHECK(ContentManager::InstallContainer(test.cache, update.container, &VfsRawCopy) ==
          ContentManager::InstallResult::Overwrite);
    const auto persisted = meta_dir->GetFile(update.record_name);
    REQUIRE(persisted != nullptr);
    const CNMT persisted_cnmt{persisted};
    const auto records = persisted_cnmt.GetContentRecords();
    REQUIRE(records.size() == 1);
    CHECK(records[0].nca_id == old_id);
    const auto entry = test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program);
    REQUIRE(entry != nullptr);
    CHECK(entry->ReadAllBytes() == update.sub_nca);
    CheckNoTemporaryEntries(test.root);
}

TEST_CASE("A metadata write failure keeps the installed metadata and NCA intact",
          "[core][file_sys][nand_install]") {
    constexpr u64 TitleId = 0x0100ABCD00010000ULL;
    const auto old_nca = MakeSyntheticNca(TitleId, 0x11);
    const auto new_nca = MakeSyntheticNca(TitleId, 0x33);
    const auto old_path = NcaRelativePath(old_nca.id, false, true, false);
    const auto new_path = NcaRelativePath(new_nca.id, false, true, false);

    const Tests::TempDir temp{"lichii-registered-meta-failure"};
    TestCache test{temp};
    const NCA old_install{std::make_shared<VectorVfsFile>(old_nca.bytes, "old.nca")};
    REQUIRE(test.cache.InstallEntry(old_install, TitleType::Application, true, &VfsRawCopy) ==
            InstallResult::Success);
    const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
    REQUIRE(meta_dir != nullptr);
    const auto meta_name = fmt::format("Application_{:016x}.cnmt", TitleId);
    std::vector<u8> old_meta_bytes;
    {
        const auto meta_file = meta_dir->GetFile(meta_name);
        REQUIRE(meta_file != nullptr);
        old_meta_bytes = meta_file->ReadAllBytes();
    }
    REQUIRE(meta_dir->CreateSubdirectory(meta_name + ".tmp") != nullptr);

    const NCA new_install{std::make_shared<VectorVfsFile>(new_nca.bytes, "new.nca")};
    CHECK(test.cache.InstallEntry(new_install, TitleType::Application, true, &VfsRawCopy) ==
          InstallResult::ErrorMetaFailed);
    {
        const auto meta_file = meta_dir->GetFile(meta_name);
        REQUIRE(meta_file != nullptr);
        CHECK(meta_file->ReadAllBytes() == old_meta_bytes);
    }
    {
        const auto kept = test.root->GetFileRelative(old_path);
        REQUIRE(kept != nullptr);
        CHECK(kept->ReadAllBytes() == old_nca.bytes);
    }
    CHECK(test.root->GetFileRelative(new_path) == nullptr);
    const auto entry = test.cache.GetEntryRaw(TitleId, ContentRecordType::Program);
    REQUIRE(entry != nullptr);
    CHECK(entry->ReadAllBytes() == old_nca.bytes);
    REQUIRE(meta_dir->DeleteSubdirectory(meta_name + ".tmp"));
    CheckNoTemporaryEntries(test.root);
}

TEST_CASE("The record of an installed NCA gets a name for any title type",
          "[core][file_sys][nand_install]") {
    constexpr u64 TitleId = 0x0100ABCD00010000ULL;
    const auto nca = MakeSyntheticNca(TitleId, 0x11);
    const std::vector<std::pair<TitleType, std::string>> types{
        {TitleType::Application, "Application"},   {TitleType::Update, "Patch"},
        {TitleType::AOC, "AddOnContent"},          {TitleType::DeltaTitle, ""},
        {TitleType::DataPatch, "DataPatch"},       {static_cast<TitleType>(9), "Unknown"},
        {static_cast<TitleType>(0x40), "Unknown"}, {static_cast<TitleType>(0xFF), "Unknown"},
    };
    for (const auto& [type, name] : types) {
        DYNAMIC_SECTION("type " << static_cast<int>(type)) {
            const Tests::TempDir temp{"lichii-registered-types"};
            TestCache test{temp};
            const NCA install{std::make_shared<VectorVfsFile>(nca.bytes, "loose.nca")};
            CHECK(test.cache.InstallEntry(install, type, true, &VfsRawCopy) ==
                  InstallResult::Success);
            const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
            REQUIRE(meta_dir != nullptr);
            CHECK(meta_dir->GetFile(fmt::format("{}_{:016x}.cnmt", name, TitleId)) != nullptr);
            CHECK(meta_dir->GetFiles().size() == 1);
        }
    }
}

TEST_CASE("Normal update, same-version reinstall and DLC keep the same installed files and records",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 Aoc = Base + 0x1000 + 1;
    const auto old_update = MakeInstallTitle(Update, TitleType::Update, 0x10000, 'b', '2');
    const auto new_update = MakeInstallTitle(Update, TitleType::Update, 0x20000, 'd', '4');
    const auto dlc = MakeInstallTitle(Aoc, TitleType::AOC, 0, 'c', '3');
    const auto make_container = [](const InstallTitle& title) {
        return std::make_shared<VectorVfsFile>(
            MakePfs0WithFiles({{title.meta_name, title.meta_bytes},
                               {title.content_name, title.content_bytes}}),
            "content.nsp");
    };
    const auto old_update_container = make_container(old_update);
    const auto new_update_container = make_container(new_update);
    const auto dlc_container = make_container(dlc);
    const auto old_meta_id = Common::HexStringToArray<16>(std::string(32, 'b'));
    const auto old_content_id = Common::HexStringToArray<16>(std::string(32, '2'));
    const auto new_meta_id = Common::HexStringToArray<16>(std::string(32, 'd'));
    const auto new_content_id = Common::HexStringToArray<16>(std::string(32, '4'));
    const auto dlc_meta_id = Common::HexStringToArray<16>(std::string(32, 'c'));
    const auto dlc_content_id = Common::HexStringToArray<16>(std::string(32, '3'));
    const auto sort_files = [](auto files) {
        std::sort(files.begin(), files.end(),
                  [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
        return files;
    };
    const auto sort_entries = [](auto entries) {
        std::sort(entries.begin(), entries.end());
        return entries;
    };

    const Tests::TempDir temp{"lichii-registered-normal-install"};
    TestCache test{temp};
    REQUIRE(ContentManager::InstallContainer(test.cache, old_update_container, &VfsRawCopy) ==
            ContentManager::InstallResult::Success);
    REQUIRE(ContentManager::InstallContainer(test.cache, new_update_container, &VfsRawCopy) ==
            ContentManager::InstallResult::Overwrite);
    const auto update_files = SnapshotFiles(test.root);
    const auto update_entries = SnapshotEntries(test.cache);
    CHECK(update_files ==
          sort_files(std::vector<std::pair<std::string, std::vector<u8>>>{
              {NcaRelativePath(new_meta_id, false, true, false), new_update.meta_bytes},
              {NcaRelativePath(new_content_id, false, true, false), new_update.content_bytes},
          }));
    CHECK(update_entries ==
          sort_entries(std::vector<ContentProviderEntry>{
              {Update, ContentRecordType::Meta},
              {Update, ContentRecordType::Program},
          }));
    REQUIRE(test.cache.GetEntryVersion(Update) == 0x20000);
    const auto update_program = test.cache.GetEntryRaw(Update, ContentRecordType::Program);
    REQUIRE(update_program != nullptr);
    CHECK(update_program->ReadAllBytes() == new_update.content_bytes);
    CHECK(test.root->GetFileRelative(NcaRelativePath(old_meta_id, false, true, false)) == nullptr);
    CHECK(test.root->GetFileRelative(NcaRelativePath(old_content_id, false, true, false)) ==
          nullptr);

    CHECK(ContentManager::InstallContainer(test.cache, new_update_container, &VfsRawCopy) ==
          ContentManager::InstallResult::Overwrite);
    CHECK(SnapshotFiles(test.root) == update_files);
    CHECK(SnapshotEntries(test.cache) == update_entries);

    REQUIRE(ContentManager::InstallContainer(test.cache, dlc_container, &VfsRawCopy) ==
            ContentManager::InstallResult::Success);
    const auto dlc_files = SnapshotFiles(test.root);
    const auto dlc_entries = SnapshotEntries(test.cache);
    CHECK(dlc_files ==
          sort_files(std::vector<std::pair<std::string, std::vector<u8>>>{
              {NcaRelativePath(new_meta_id, false, true, false), new_update.meta_bytes},
              {NcaRelativePath(new_content_id, false, true, false), new_update.content_bytes},
              {NcaRelativePath(dlc_meta_id, false, true, false), dlc.meta_bytes},
              {NcaRelativePath(dlc_content_id, false, true, false), dlc.content_bytes},
          }));
    CHECK(dlc_entries ==
          sort_entries(std::vector<ContentProviderEntry>{
              {Update, ContentRecordType::Meta},
              {Update, ContentRecordType::Program},
              {Aoc, ContentRecordType::Meta},
              {Aoc, ContentRecordType::Data},
          }));
    REQUIRE(test.cache.GetEntryVersion(Aoc) == 0);
    const auto dlc_data = test.cache.GetEntryRaw(Aoc, ContentRecordType::Data);
    REQUIRE(dlc_data != nullptr);
    CHECK(dlc_data->ReadAllBytes() == dlc.content_bytes);
    CHECK(ContentManager::InstallContainer(test.cache, dlc_container, &VfsRawCopy) ==
          ContentManager::InstallResult::Overwrite);
    CHECK(SnapshotFiles(test.root) == dlc_files);
    CHECK(SnapshotEntries(test.cache) == dlc_entries);
    CheckNoTemporaryEntries(test.root);
}

TEST_CASE("An add-on without files is listed from an NSP and once installed",
          "[core][file_sys][nand_install]") {
    constexpr u64 ProgramId = 0x0400ABCD00010000ULL;
    constexpr u64 Pack = 0x0100ABCD00011384ULL; // add-on 900
    auto title = MakeInstallTitle(Pack, TitleType::AOC, 0, 'c', '3');
    title.content_bytes =
        BuildAddOnContentNca(Pack, CreateRomFS(std::make_shared<VectorVfsDirectory>()))
            ->ReadAllBytes();
    const auto nsp = std::make_shared<VectorVfsFile>(
        MakePfs0WithFiles({{title.meta_name, title.meta_bytes},
                           {title.content_name, title.content_bytes}}),
        "pack.nsp");
    const auto check = [](const ContentProvider& provider) {
        const auto entries = provider.ListEntriesFilter(TitleType::AOC, ContentRecordType::Data);
        REQUIRE(entries.size() == 1);
        CHECK(GetAddOnContent(ProgramId, std::array{entries[0].title_id}) ==
              std::vector<u64>{Pack});
        const auto nca = provider.GetEntry(Pack, ContentRecordType::Data);
        REQUIRE(nca != nullptr);
        REQUIRE(nca->GetStatus() == Loader::ResultStatus::Success);
        REQUIRE(nca->GetRomFS() != nullptr);
        CHECK(ExtractRomFS(nca->GetRomFS()) != nullptr);
    };

    ManualContentProvider provider;
    REQUIRE(provider.AddEntriesFromContainer(nsp, true, ProgramId));
    check(provider);

    const Tests::TempDir temp{"lichii-registered-empty-add-on"};
    TestCache test{temp};
    REQUIRE(ContentManager::InstallContainer(test.cache, nsp, &VfsRawCopy) ==
            ContentManager::InstallResult::Success);
    check(test.cache);
}

TEST_CASE("A successful retry removes metadata left by an interrupted install",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    const auto old_title = MakeInstallTitle(Update, TitleType::Update, 0x10000, 'b', '2');
    const auto new_title = MakeInstallTitle(Update, TitleType::Update, 0x20000, 'd', '4');
    const auto old_meta_id = Common::HexStringToArray<16>(std::string(32, 'b'));
    const auto old_content_id = Common::HexStringToArray<16>(std::string(32, '2'));
    const auto new_meta_id = Common::HexStringToArray<16>(std::string(32, 'd'));
    const auto new_content_id = Common::HexStringToArray<16>(std::string(32, '4'));
    const auto new_meta_path = NcaRelativePath(new_meta_id, false, true, false);
    const auto new_content_path = NcaRelativePath(new_content_id, false, true, false);
    const auto new_container = std::make_shared<VectorVfsFile>(
        MakePfs0WithFiles({{new_title.meta_name, new_title.meta_bytes},
                           {new_title.content_name, new_title.content_bytes}}),
        "update.nsp");

    for (const bool flat : {false, true}) {
        const auto layout_name = flat ? "old title stored flat"
                                      : "old title stored in the two-digit directory";
        DYNAMIC_SECTION(layout_name) {
            const auto old_meta_path =
                flat ? NcaRelativePath(old_meta_id, false, false, true)
                     : NcaRelativePath(old_meta_id, false, true, false);
            const auto old_content_path =
                flat ? NcaRelativePath(old_content_id, false, false, false)
                     : NcaRelativePath(old_content_id, false, true, false);
            const Tests::TempDir temp{"lichii-registered-interrupted-update"};
            TestCache test{temp};
            WriteFile(test.root, old_meta_path, old_title.meta_bytes);
            WriteFile(test.root, old_content_path, old_title.content_bytes);
            test.cache.Refresh();
            REQUIRE(test.cache.HasEntry(Update, ContentRecordType::Meta));
            REQUIRE(test.cache.GetEntryVersion(Update) == 0x10000);

            WriteFile(test.root, new_meta_path, new_title.meta_bytes);
            test.cache.Refresh();
            REQUIRE(test.cache.HasEntry(Update, ContentRecordType::Meta));
            REQUIRE(test.cache.GetEntryVersion(Update) == 0x20000);
            CHECK(test.cache.GetEntryRaw(Update, ContentRecordType::Program) == nullptr);
            CHECK(test.root->GetFileRelative(old_meta_path) != nullptr);
            CHECK(test.root->GetFileRelative(old_content_path) != nullptr);

            SECTION("a successful retry leaves only the new metadata and content") {
                CHECK(ContentManager::InstallContainer(test.cache, new_container, &VfsRawCopy) ==
                      ContentManager::InstallResult::Overwrite);
                test.cache.Refresh();
                REQUIRE(test.cache.HasEntry(Update, ContentRecordType::Meta));
                CHECK(test.cache.GetEntryVersion(Update) == 0x20000);
                {
                    const auto program =
                        test.cache.GetEntryRaw(Update, ContentRecordType::Program);
                    REQUIRE(program != nullptr);
                    CHECK(program->ReadAllBytes() == new_title.content_bytes);
                }
                CHECK(test.root->GetFileRelative(old_meta_path) == nullptr);
                CHECK(test.root->GetFileRelative(old_content_path) == nullptr);
                {
                    const auto installed_meta = test.root->GetFileRelative(new_meta_path);
                    const auto installed_content = test.root->GetFileRelative(new_content_path);
                    REQUIRE(installed_meta != nullptr);
                    REQUIRE(installed_content != nullptr);
                    CHECK(installed_meta->ReadAllBytes() == new_title.meta_bytes);
                    CHECK(installed_content->ReadAllBytes() == new_title.content_bytes);
                }
                const auto files = SnapshotFiles(test.root);
                REQUIRE(files.size() == 2);
                CHECK(std::ranges::any_of(files, [&](const auto& file) {
                    return file.first == new_meta_path && file.second == new_title.meta_bytes;
                }));
                CHECK(std::ranges::any_of(files, [&](const auto& file) {
                    return file.first == new_content_path &&
                           file.second == new_title.content_bytes;
                }));
                CheckNoTemporaryEntries(test.root);
            }
            SECTION("uninstall removes both metadata entries") {
                CHECK(test.cache.RemoveExistingEntry(Update));
                CHECK(test.root->GetFileRelative(old_meta_path) == nullptr);
                CHECK(test.root->GetFileRelative(old_content_path) == nullptr);
                CHECK(test.root->GetFileRelative(new_meta_path) == nullptr);
                CHECK(test.root->GetFileRelative(new_content_path) == nullptr);
                test.cache.Refresh();
                CHECK_FALSE(test.cache.HasEntry(Update, ContentRecordType::Meta));
                CHECK_FALSE(test.cache.GetEntryVersion(Update).has_value());
                CheckNoTemporaryEntries(test.root);
            }
        }
    }
}

TEST_CASE("A leftover metadata backup does not replace a later sub-patch sidecar",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 SubTitle = Update + 1;
    const auto old_update = MakeSubPatchUpdate(Update, SubTitle, 0x20000, 'e', '5', 0x11);
    const auto new_update = MakeSubPatchUpdate(Update, SubTitle, 0x30000, 'f', '6', 0x22);
    const auto old_id = Common::HexStringToArray<16>(std::string(32, '5'));
    const auto new_id = Common::HexStringToArray<16>(std::string(32, '6'));
    const auto old_path = NcaRelativePath(old_id, false, true, false);
    const auto new_path = NcaRelativePath(new_id, false, true, false);

    const Tests::TempDir temp{"lichii-registered-stale-meta-backup"};
    TestCache test{temp};
    REQUIRE(ContentManager::InstallContainer(test.cache, old_update.container, &VfsRawCopy) ==
            ContentManager::InstallResult::Success);
    const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
    REQUIRE(meta_dir != nullptr);
    std::vector<u8> old_record_bytes;
    {
        const auto old_record = meta_dir->GetFile(old_update.record_name);
        REQUIRE(old_record != nullptr);
        old_record_bytes = old_record->ReadAllBytes();
    }
    WriteFile(test.root, "/yuzu_meta/" + old_update.record_name + ".meta.bak",
              old_record_bytes);

    CHECK(ContentManager::InstallContainer(test.cache, new_update.container, &VfsRawCopy) ==
          ContentManager::InstallResult::Overwrite);
    const auto persisted = meta_dir->GetFile(new_update.record_name);
    REQUIRE(persisted != nullptr);
    const CNMT persisted_cnmt{persisted};
    const auto records = persisted_cnmt.GetContentRecords();
    REQUIRE(records.size() == 1);
    CHECK(records[0].nca_id == new_id);
    CHECK(records[0].type == ContentRecordType::Program);
    const auto entry = test.cache.GetEntryRaw(SubTitle, ContentRecordType::Program);
    REQUIRE(entry != nullptr);
    CHECK(entry->ReadAllBytes() == new_update.sub_nca);
    CHECK(test.root->GetFileRelative(old_path) == nullptr);
    CHECK(test.root->GetFileRelative(new_path) != nullptr);
    CheckNoTemporaryEntries(test.root);
}

TEST_CASE("A failed metadata restore keeps its backup for the next install",
          "[core][file_sys][nand_install]") {
    constexpr u64 TitleId = 0x0100ABCD00010000ULL;
    const auto first_nca = MakeSyntheticNca(TitleId, 0x11);
    const auto second_nca = MakeSyntheticNca(TitleId, 0x22);
    const auto third_nca = MakeSyntheticNca(TitleId, 0x33);
    const auto meta_name = fmt::format("Application_{:016x}.cnmt", TitleId);

    const Tests::TempDir temp{"lichii-registered-meta-restore"};
    TestCache test{temp};
    const auto install_nca = [](RegisteredCache& cache, const SyntheticNca& nca) {
        const NCA install{std::make_shared<VectorVfsFile>(nca.bytes, "nca")};
        return cache.InstallEntry(install, TitleType::Application, true, &VfsRawCopy);
    };
    REQUIRE(install_nca(test.cache, first_nca) == InstallResult::Success);
    REQUIRE(install_nca(test.cache, second_nca) == InstallResult::Success);
    const auto meta_dir = test.root->GetDirectoryRelative("yuzu_meta");
    REQUIRE(meta_dir != nullptr);
    std::vector<NcaID> old_ids;
    {
        const auto meta_file = meta_dir->GetFile(meta_name);
        REQUIRE(meta_file != nullptr);
        const CNMT old_cnmt{meta_file};
        for (const auto& record : old_cnmt.GetContentRecords()) {
            old_ids.push_back(record.nca_id);
        }
    }
    REQUIRE(old_ids.size() == 2);

    const auto check_recovered = [&] {
        const auto persisted = meta_dir->GetFile(meta_name);
        REQUIRE(persisted != nullptr);
        const CNMT persisted_cnmt{persisted};
        const auto records = persisted_cnmt.GetContentRecords();
        REQUIRE(records.size() == 3);
        for (const auto& id : old_ids) {
            CHECK(std::ranges::any_of(records, [&](const auto& record) {
                return record.nca_id == id;
            }));
        }
        CHECK(std::ranges::any_of(records, [&](const auto& record) {
            return std::ranges::find(old_ids, record.nca_id) == old_ids.end();
        }));
        CheckNoTemporaryEntries(test.root);
    };

    SECTION("both rename failures keep the temp for the next install") {
        const auto failures = std::make_shared<RenameFailures>();
        failures->fail_metadata_temp = true;
        failures->fail_metadata_backup = true;
        const auto failing_root = std::make_shared<RenameFailingDirectory>(test.root, failures);
        RegisteredCache failing_cache{failing_root};
        REQUIRE(install_nca(failing_cache, third_nca) == InstallResult::ErrorMetaFailed);
        CHECK(meta_dir->GetFile(meta_name) == nullptr);
        REQUIRE(meta_dir->GetFile(meta_name + ".meta.bak") != nullptr);
        REQUIRE(meta_dir->GetFile(meta_name + ".tmp") != nullptr);

        REQUIRE(install_nca(test.cache, third_nca) == InstallResult::Success);
        check_recovered();
    }
    SECTION("a failed restore leaves the backup and temp untouched") {
        {
            const auto meta_file = meta_dir->GetFile(meta_name);
            REQUIRE(meta_file != nullptr);
            REQUIRE(meta_file->Rename(meta_name + ".meta.bak"));
        }
        WriteFile(test.root, "/yuzu_meta/" + meta_name + ".tmp", {0xAA});
        const auto failures = std::make_shared<RenameFailures>();
        failures->fail_metadata_backup = true;
        const auto failing_root = std::make_shared<RenameFailingDirectory>(test.root, failures);
        RegisteredCache failing_cache{failing_root};
        REQUIRE(install_nca(failing_cache, third_nca) == InstallResult::ErrorMetaFailed);
        CHECK(meta_dir->GetFile(meta_name) == nullptr);
        REQUIRE(meta_dir->GetFile(meta_name + ".meta.bak") != nullptr);
        REQUIRE(meta_dir->GetFile(meta_name + ".tmp") != nullptr);

        REQUIRE(install_nca(test.cache, third_nca) == InstallResult::Success);
        check_recovered();
    }
}

TEST_CASE("Standalone NCA install replaces a folder NCA and keeps it when cancelled",
          "[core][file_sys][nand_install]") {
    constexpr u64 TitleId = 0x0100ABCD00010000ULL;
    const auto old_nca = MakeSyntheticNca(TitleId, 0x11);
    const auto new_nca = MakeSyntheticNca(TitleId, 0x33);

    const Tests::TempDir temp{"lichii-registered-menu"};
    TestCache test{temp};
    const auto old_path = OldPathFor(new_nca.id, Layout::FolderSplit);
    PlaceOldNca(test.root, new_nca.id, Layout::FolderSplit, old_nca.bytes);

    const auto source_path = temp / "update.nca";
    WriteFile(test.root, "/update.nca", new_nca.bytes);
    const auto filename = Common::FS::PathToUTF8String(source_path);

    SECTION("install replaces the folder") {
        CHECK(ContentManager::InstallNCA(test.real, filename, test.cache, TitleType::Application,
                                         [](std::size_t, std::size_t) { return false; }) ==
              ContentManager::InstallResult::Success);
        const auto entry = test.cache.GetEntryRaw(TitleId, ContentRecordType::Program);
        REQUIRE(entry != nullptr);
        CHECK(entry->ReadAllBytes() == new_nca.bytes);
        CHECK(test.root->GetDirectoryRelative(old_path) == nullptr);
        CheckNoTemporaryEntries(test.root);
    }
    SECTION("cancelled install keeps the folder") {
        CHECK(ContentManager::InstallNCA(test.real, filename, test.cache, TitleType::Application,
                                         [](std::size_t, std::size_t) { return true; }) ==
              ContentManager::InstallResult::Failure);
        const auto entry = test.cache.GetEntryRaw(TitleId, ContentRecordType::Program);
        REQUIRE(entry != nullptr);
        CHECK(entry->ReadAllBytes() == old_nca.bytes);
        REQUIRE(test.root->GetDirectoryRelative(old_path) != nullptr);
        CheckNoTemporaryEntries(test.root);
    }
}
