// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Malformed PFS0, RomFS and NCA inputs, built here from scratch, that crashed or hung the parsers
// before they checked their header fields. Each must now fail cleanly, and valid input of the
// same shape must still parse.

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/hex_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "core/core.h"
#include "core/crypto/key_manager.h"
#include "core/crypto/xts_encryption_layer.h"
#include "core/file_sys/card_image.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/decrypted_nca.h"
#include "core/file_sys/errors.h"
#include "core/file_sys/fssystem/fssystem_aes_ctr_counter_extended_storage.h"
#include "core/file_sys/fssystem/fssystem_aes_ctr_storage.h"
#include "core/file_sys/fssystem/fssystem_aes_xts_storage.h"
#include "core/file_sys/fssystem/fssystem_alignment_matching_storage.h"
#include "core/file_sys/fssystem/fssystem_bucket_tree.h"
#include "core/file_sys/fssystem/fssystem_compression_configuration.h"
#include "core/file_sys/fssystem/fssystem_crypto_configuration.h"
#include "core/file_sys/fssystem/fssystem_indirect_storage.h"
#include "core/file_sys/fssystem/fssystem_integrity_verification_storage.h"
#include "core/file_sys/fssystem/fssystem_nca_file_system_driver.h"
#include "core/file_sys/fssystem/fssystem_nca_header.h"
#include "core/file_sys/fssystem/fssystem_switch_storage.h"
#include "core/file_sys/ips_layer.h"
#include "core/file_sys/partition_filesystem.h"
#include "core/file_sys/program_metadata.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/submission_package.h"
#include "core/file_sys/vfs/vfs_concat.h"
#include "core/file_sys/vfs/vfs_offset.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/vfs/vfs_static.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/file_sys/xts_archive.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/loader/loader.h"
#include "core/loader/nsp.h"
#include "core/loader/xci.h"
#include "frontend_common/content_manager.h"
#include "tests/common/test_log.h"

namespace {

using namespace FileSys;

template <typename T>
void Put(std::vector<u8>& out, size_t offset, const T& value) {
    if (out.size() < offset + sizeof(T)) {
        out.resize(offset + sizeof(T));
    }
    std::memcpy(out.data() + offset, &value, sizeof(T));
}

VirtualFile MakeFile(std::vector<u8> bytes) {
    return std::make_shared<VectorVfsFile>(std::move(bytes), "test.bin");
}

// PFS0 with one 0x18-byte entry per name, the names packed into the string table.
std::vector<u8> MakePfs0(const std::vector<std::string>& names) {
    std::string strtab;
    std::vector<u32> name_offsets;
    for (const auto& name : names) {
        name_offsets.push_back(static_cast<u32>(strtab.size()));
        strtab += name;
        strtab += '\0';
    }

    const u32 num_entries = static_cast<u32>(names.size());
    std::vector<u8> out;
    Put(out, 0, Common::MakeMagic('P', 'F', 'S', '0'));
    Put(out, 4, num_entries);
    Put(out, 8, static_cast<u32>(strtab.size()));
    out.resize(0x10 + num_entries * 0x18);
    for (u32 i = 0; i < num_entries; ++i) {
        Put(out, 0x10 + i * 0x18 + 0x10, name_offsets[i]);
    }
    out.insert(out.end(), strtab.begin(), strtab.end());
    return out;
}

// PFS0 holding the given files, like an NSP.
std::vector<u8> MakePfs0WithFiles(const std::vector<std::pair<std::string, std::vector<u8>>>& files) {
    std::vector<std::string> names;
    for (const auto& file : files) {
        names.push_back(file.first);
    }
    auto out = MakePfs0(names);
    u64 offset = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        const u64 size = files[i].second.size();
        Put(out, 0x10 + i * 0x18, offset);
        Put(out, 0x10 + i * 0x18 + 8, size);
        offset += size;
    }
    for (const auto& file : files) {
        out.insert(out.end(), file.second.begin(), file.second.end());
    }
    return out;
}

TEST_CASE("PFS0 with valid entries parses", "[core][file_sys]") {
    PartitionFilesystem pfs{MakeFile(MakePfs0({"main", "main.npdm"}))};
    REQUIRE(pfs.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(pfs.GetFiles().size() == 2);
    REQUIRE(pfs.GetFile("main.npdm") != nullptr);
}

TEST_CASE("PFS0 rejects a name offset past the string table", "[core][file_sys]") {
    auto bytes = MakePfs0({"main"});
    Put(bytes, 0x10 + 0x10, u32{0x7FFFFFF0});
    PartitionFilesystem pfs{MakeFile(std::move(bytes))};
    REQUIRE(pfs.GetStatus() == Loader::ResultStatus::ErrorBadPFSHeader);
    REQUIRE(pfs.GetFiles().empty());
}

TEST_CASE("PFS0 name stops at the end of the string table", "[core][file_sys]") {
    auto bytes = MakePfs0({"main"});
    bytes.back() = 'x';
    PartitionFilesystem pfs{MakeFile(std::move(bytes))};
    REQUIRE(pfs.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(pfs.GetFile("mainx") != nullptr);
}

TEST_CASE("PFS0 rejects a table larger than the file without allocating it",
          "[core][file_sys]") {
    auto bytes = MakePfs0({"main"});
    Put(bytes, 4, u32{0xFFFFFFFF});
    Put(bytes, 8, u32{0xFFFFFFFF});
    PartitionFilesystem pfs{MakeFile(std::move(bytes))};
    REQUIRE(pfs.GetStatus() == Loader::ResultStatus::ErrorIncorrectPFSFileSize);
}

TEST_CASE("PFS0 reports an entry past the end of its file at its declared size",
          "[core][file_sys]") {
    auto bytes =
        MakePfs0WithFiles({{"a", std::vector<u8>(0x100, 1)}, {"b", std::vector<u8>(0x100, 2)}});
    bytes.pop_back();
    const PartitionFilesystem truncated{MakeFile(std::move(bytes))};
    REQUIRE(truncated.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(truncated.GetFile("a")->GetSize() == 0x100);
    REQUIRE(truncated.GetFile("b")->GetSize() == 0x100);
    REQUIRE(truncated.GetFileSizes().at("b") == 0x100);
    REQUIRE(truncated.GetFile("a")->GetHeldSize() == 0x100);
    REQUIRE(truncated.GetFile("b")->GetHeldSize() == 0xFF);
}

TEST_CASE("A range of a file holds only what its base holds from its offset", "[core][file_sys]") {
    const auto base = MakeFile(std::vector<u8>(0x1000));
    REQUIRE(OffsetVfsFile{base, 0x800, 0x400}.GetHeldSize() == 0x800);
    REQUIRE(OffsetVfsFile{base, 0x2000, 0x400}.GetHeldSize() == 0xC00);
    REQUIRE(OffsetVfsFile{base, 0x2000, 0x1000}.GetHeldSize() == 0);
    REQUIRE(OffsetVfsFile{base, 0x2000, 0x3000}.GetHeldSize() == 0);
    // Through a range of a range, as an NCA in a partition of an XCI is.
    const auto outer = std::make_shared<OffsetVfsFile>(base, size_t{1} << 40, 0x100);
    REQUIRE(outer->GetSize() == size_t{1} << 40);
    REQUIRE(OffsetVfsFile{outer, size_t{1} << 39, 0x200}.GetHeldSize() == 0xD00);
}

TEST_CASE("A range of a concatenation holds the stored bytes it covers, wherever they lie",
          "[core][file_sys]") {
    // Stored bytes need not be a file's first bytes: a concatenation can begin with filler, or
    // have filler between its parts.
    const auto stored = [] { return MakeFile(std::vector<u8>(4, 1)); };
    const auto filler = [] { return std::make_shared<StaticVfsFile>(u8{0}, 4); };
    const auto mixed = ConcatenatedVfsFile::MakeConcatenatedFile(
        "mixed", std::vector<VirtualFile>{stored(), filler(), stored()});
    REQUIRE(mixed->GetHeldSize() == 8);
    // OffsetVfsFile{file, size, offset}: the first stored part, the filler, the last stored part.
    REQUIRE(OffsetVfsFile{mixed, 4, 0}.GetHeldSize() == 4);
    REQUIRE(OffsetVfsFile{mixed, 4, 4}.GetHeldSize() == 0);
    REQUIRE(OffsetVfsFile{mixed, 4, 8}.GetHeldSize() == 4);
    // Ranges across parts: bytes 2..7 hold the 2 stored ones, bytes 6..11 the 4 stored ones.
    REQUIRE(OffsetVfsFile{mixed, 6, 2}.GetHeldSize() == 2);
    REQUIRE(OffsetVfsFile{mixed, 6, 6}.GetHeldSize() == 4);
    // A range that claims more than the concatenation has holds what there is from its offset.
    REQUIRE(OffsetVfsFile{mixed, size_t{1} << 40, 6}.GetHeldSize() == 4);
    REQUIRE(OffsetVfsFile{mixed, size_t{1} << 40, 2}.GetHeldSize() == 6);
    REQUIRE(mixed->GetHeldSizeInRange(12, 4) == 0);

    const auto led = ConcatenatedVfsFile::MakeConcatenatedFile(
        "led", std::vector<VirtualFile>{std::make_shared<StaticVfsFile>(u8{0}, 0x20000),
                                        MakeFile(std::vector<u8>(0x10000, 1))});
    REQUIRE(led->GetHeldSize() == 0x10000);
    REQUIRE(OffsetVfsFile{led, 0x10000, 0x20000}.GetHeldSize() == 0x10000);
    REQUIRE(OffsetVfsFile{led, 0x20000, 0}.GetHeldSize() == 0);
}

TEST_CASE("Held size passes through concatenations, encryption layers and storages, and made-up "
          "bytes hold nothing",
          "[core][file_sys]") {
    const auto claimed =
        std::make_shared<OffsetVfsFile>(MakeFile(std::vector<u8>(0x200)), size_t{1} << 41, 0);
    const auto zeros = std::make_shared<StaticVfsFile>(u8{0}, 0x1000);
    REQUIRE(zeros->GetHeldSize() == 0);

    const auto concat = ConcatenatedVfsFile::MakeConcatenatedFile(
        "concat", std::vector<VirtualFile>{MakeFile(std::vector<u8>(0x100)), zeros, claimed});
    REQUIRE(concat->GetSize() == 0x100 + 0x1000 + (size_t{1} << 41));
    REQUIRE(concat->GetHeldSize() == 0x100 + 0x200);
    // What parts hold is never more than the concatenation's size, whatever the parts claim.
    REQUIRE(concat->GetHeldSize() <= concat->GetSize());

    REQUIRE(Core::Crypto::XTSEncryptionLayer{claimed, {}}.GetHeldSize() == 0x200);

    static constexpr std::array<u8, AesCtrStorage::KeySize> key{4};
    std::array<u8, AesCtrStorage::IvSize> iv{};
    const auto ctr = std::make_shared<AlignmentMatchingStorage<NcaHeader::CtrBlockSize, 1>>(
        std::make_shared<AesCtrStorage>(claimed, key.data(), key.size(), iv.data(), iv.size()));
    REQUIRE(ctr->GetSize() == size_t{1} << 41);
    REQUIRE(ctr->GetHeldSize() == 0x200);
}

// The warnings logged while `run` runs that say a table or a NAX file was refused for being
// larger than the bytes its file holds.
template <typename Run>
std::vector<std::string> RefusalWarnings(Run&& run) {
    Tests::InitializeTestLog();
    Common::Log::SetRingCapacity(256);
    SCOPE_EXIT {
        Common::Log::SetRingCapacity(0);
    };
    run();
    std::vector<std::string> lines;
    for (const auto& line : Common::Log::ReadRing(0)) {
        if (line.text.find("Refused the ") != std::string::npos) {
            lines.push_back(line.text);
        }
    }
    return lines;
}

// Exactly one refusal warning, for `what`, giving the declared size and the bytes the file holds.
void RequireOneRefusal(const std::vector<std::string>& lines, std::string_view what, u64 declared) {
    REQUIRE(lines.size() == 1);
    INFO(lines[0]);
    CHECK(lines[0].find(fmt::format("Refused the {}", what)) != std::string::npos);
    CHECK(lines[0].find(fmt::format("declares {} bytes", declared)) != std::string::npos);
    const auto holds = lines[0].find("holds ");
    REQUIRE(holds != std::string::npos);
    CHECK(std::isdigit(static_cast<unsigned char>(lines[0][holds + 6])));
}

TEST_CASE("Text from a file is escaped and cut for a log line", "[core][file_sys]") {
    CHECK(EscapeForLog("plain.nca") == "plain.nca");
    // Control characters and the backslash, so an escape cannot be mistaken for the text.
    CHECK(EscapeForLog("a\nb\rc\x7F\x01\\") == "a\\x0Ab\\x0Dc\\x7F\\x01\\x5C");
    // Bytes of 0x80 and above, the UTF-8 of legitimate names, are left as they are.
    CHECK(EscapeForLog("caf\xC3\xA9.nsp") == "caf\xC3\xA9.nsp");
    // Whole up to the limit; past it, "..." and the end, at most the limit in all.
    CHECK(EscapeForLog("abcdef", 6) == "abcdef");
    CHECK(EscapeForLog("abcdefg", 6) == "...efg");
    // An escape at the end is kept whole or not at all.
    CHECK(EscapeForLog("abcdefg\n", 8) == "...g\\x0A");
    CHECK(EscapeForLog("abcdefg\n", 7) == "...\\x0A");
    // Never from inside a UTF-8 sequence ("\xC3\xA9" is one character).
    CHECK(EscapeForLog("abc\xC3\xA9"
                       "de",
                       6) == "...de");
    CHECK(EscapeForLog("abcd\xC3\xA9"
                       "e",
                       6) == "...\xC3\xA9"
                             "e");
    // A deep path keeps its file name.
    const std::string path = std::string(300, 'd') + "/game.nsp";
    const std::string cut = EscapeForLog(path);
    CHECK(cut.size() == 256);
    CHECK(cut.starts_with("..."));
    CHECK(cut.ends_with("/game.nsp"));
}

TEST_CASE("A log line names a container's entry without a made-up path", "[core][file_sys]") {
    const auto file = MakeFile(std::vector<u8>(0x10));
    const OffsetVfsFile entry{file, 0x10, 0, "entry\n[Fake] line.nca"};
    REQUIRE(entry.GetContainingDirectory() == nullptr);
    CHECK(GetLogName(entry) == "entry\\x0A[Fake] line.nca");
}

TEST_CASE("NAX rejects a file size that does not fit in its file, however large",
          "[core][file_sys]") {
    std::vector<u8> bytes(0x4000 + 0x200);
    Put(bytes, 0x20, Common::MakeMagic('N', 'A', 'X', '0'));
    Put(bytes, 0x20 + 8 + 0x20, u64{0x400});
    RequireOneRefusal(RefusalWarnings([&] {
                          REQUIRE(NAX{MakeFile(bytes), {}}.GetStatus() ==
                                  Loader::ResultStatus::ErrorIncorrectNAXFileSize);
                      }),
                      "NAX file", 0x400);
    // A size whose sum with the header padding wraps around.
    Put(bytes, 0x20 + 8 + 0x20, ~u64{0} - 0x3FFF);
    RequireOneRefusal(RefusalWarnings([&] {
                          REQUIRE(NAX{MakeFile(bytes), {}}.GetStatus() ==
                                  Loader::ResultStatus::ErrorIncorrectNAXFileSize);
                      }),
                      "NAX file", ~u64{0} - 0x3FFF);
    // A NAX reached as a range that claims more than its file holds is bounded by what it holds.
    Put(bytes, 0x20 + 8 + 0x20, u64{0x400});
    RequireOneRefusal(
        RefusalWarnings([&] {
            REQUIRE(
                NAX{std::make_shared<OffsetVfsFile>(MakeFile(std::move(bytes)), size_t{1} << 41, 0),
                    {}}
                    .GetStatus() == Loader::ResultStatus::ErrorIncorrectNAXFileSize);
        }),
        "NAX file", 0x400);
}

TEST_CASE("PFS0 with more than 65535 entries reads every entry", "[core][file_sys]") {
    PartitionFilesystem pfs{MakeFile(MakePfs0(std::vector<std::string>(70000, "a")))};
    REQUIRE(pfs.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(pfs.GetFiles().size() == 70000);
}

constexpr u32 Empty = 0xFFFFFFFF;
constexpr size_t Sibling = 1;
constexpr size_t ChildDir = 2;

// RomFS with the given directory and file meta tables and the data after them.
struct RomFSBuilder {
    std::vector<u8> dirs;
    std::vector<u8> files;
    std::vector<u8> data;

    u32 AddDirectory(u32 parent, u32 sibling, u32 child_dir, u32 child_file,
                     const std::string& name) {
        const auto offset = static_cast<u32>(dirs.size());
        const u32 fields[] = {parent, sibling, child_dir, child_file, 0,
                              static_cast<u32>(name.size())};
        for (size_t i = 0; i < std::size(fields); ++i) {
            Put(dirs, offset + i * 4, fields[i]);
        }
        dirs.insert(dirs.end(), name.begin(), name.end());
        dirs.resize((dirs.size() + 3) & ~size_t{3});
        return offset;
    }

    u32 AddFile(u32 parent, u32 sibling, const std::string& name, const std::string& contents) {
        const auto offset = static_cast<u32>(files.size());
        Put(files, offset, parent);
        Put(files, offset + 4, sibling);
        Put(files, offset + 8, static_cast<u64>(data.size()));
        Put(files, offset + 0x10, static_cast<u64>(contents.size()));
        Put(files, offset + 0x18, u32{0});
        Put(files, offset + 0x1C, static_cast<u32>(name.size()));
        files.insert(files.end(), name.begin(), name.end());
        files.resize((files.size() + 3) & ~size_t{3});
        data.insert(data.end(), contents.begin(), contents.end());
        return offset;
    }

    void SetDirectory(u32 offset, size_t field, u32 value) {
        Put(dirs, offset + field * 4, value);
    }

    std::vector<u8> Build() const {
        const u64 dirs_offset = 0x50;
        const u64 files_offset = dirs_offset + dirs.size();
        const u64 data_offset = files_offset + files.size();
        std::vector<u8> out;
        Put(out, 0x00, u64{0x50});
        Put(out, 0x18, dirs_offset);
        Put(out, 0x20, static_cast<u64>(dirs.size()));
        Put(out, 0x38, files_offset);
        Put(out, 0x40, static_cast<u64>(files.size()));
        Put(out, 0x48, data_offset);
        out.insert(out.end(), dirs.begin(), dirs.end());
        out.insert(out.end(), files.begin(), files.end());
        out.insert(out.end(), data.begin(), data.end());
        return out;
    }
};

// Root, then directory "a" at 0x18 holding file "f" with "hi".
RomFSBuilder MakeSmallRomFS() {
    RomFSBuilder romfs;
    romfs.AddDirectory(0, Empty, 0x18, Empty, "");
    romfs.AddDirectory(0, Empty, Empty, 0, "a");
    romfs.AddFile(0x18, Empty, "f", "hi");
    return romfs;
}

TEST_CASE("RomFS with a valid tree extracts", "[core][file_sys]") {
    const auto root = ExtractRomFS(MakeFile(MakeSmallRomFS().Build()));
    REQUIRE(root != nullptr);
    const auto file = root->GetFileRelative("a/f");
    REQUIRE(file != nullptr);
    REQUIRE(file->ReadAllBytes() == std::vector<u8>{'h', 'i'});
}

TEST_CASE("RomFS names that lead out of the extraction directory are not written",
          "[core][file_sys]") {
    namespace fs = std::filesystem;
    const auto temp =
        fs::temp_directory_path() /
        fmt::format("lichii-romfs-{}", std::chrono::steady_clock::now().time_since_epoch().count());
    const auto dump = temp / "dump";
    REQUIRE(fs::create_directories(dump));
    SCOPE_EXIT {
        std::error_code ec;
        fs::remove_all(temp, ec);
    };
    RealVfsFilesystem vfs;
    const auto output =
        vfs.OpenDirectory(Common::FS::PathToUTF8String(dump), OpenMode::ReadWrite);
    REQUIRE(output != nullptr);

    SECTION("A file") {
        RomFSBuilder romfs;
        romfs.AddDirectory(0, Empty, Empty, 0, "");
        romfs.AddFile(0, Empty, "../outside", "hi");
        const auto extracted = ExtractRomFS(MakeFile(romfs.Build()));
        REQUIRE(extracted != nullptr);
        CHECK_FALSE(VfsRawCopyD(extracted, output));
        CHECK_FALSE(fs::exists(temp / "outside"));
    }
    SECTION("A directory") {
        RomFSBuilder romfs;
        romfs.AddDirectory(0, Empty, 0x18, Empty, "");
        romfs.AddDirectory(0, Empty, Empty, 0, "../outside");
        romfs.AddFile(0x18, Empty, "f", "hi");
        const auto extracted = ExtractRomFS(MakeFile(romfs.Build()));
        REQUIRE(extracted != nullptr);
        CHECK_FALSE(VfsRawCopyD(extracted, output));
        CHECK_FALSE(fs::exists(temp / "outside"));
    }
    SECTION("A directory whose name only starts like the extraction directory's") {
        CHECK(output->CreateSubdirectory("../dump2") == nullptr);
        CHECK_FALSE(fs::exists(temp / "dump2"));
    }
    SECTION("Names that stay inside are written") {
        CHECK(VfsRawCopyD(ExtractRomFS(MakeFile(MakeSmallRomFS().Build())), output));
        CHECK(fs::is_regular_file(dump / "a" / "f"));
        CHECK(output->CreateFile("..name") != nullptr);
        CHECK(fs::is_regular_file(dump / "..name"));
        CHECK(output->CreateFile("a/g") != nullptr);
        CHECK(fs::is_regular_file(dump / "a" / "g"));
    }
}

TEST_CASE("RomFS rejects a directory that is its own sibling", "[core][file_sys]") {
    auto romfs = MakeSmallRomFS();
    romfs.SetDirectory(0x18, Sibling, 0x18);
    REQUIRE(ExtractRomFS(MakeFile(romfs.Build())) == nullptr);
}

TEST_CASE("RomFS rejects a directory whose child is its parent", "[core][file_sys]") {
    auto romfs = MakeSmallRomFS();
    romfs.SetDirectory(0x18, ChildDir, 0);
    REQUIRE(ExtractRomFS(MakeFile(romfs.Build())) == nullptr);
}

TEST_CASE("RomFS rejects a file that is its own sibling", "[core][file_sys]") {
    auto romfs = MakeSmallRomFS();
    Put(romfs.files, 4, u32{0});
    REQUIRE(ExtractRomFS(MakeFile(romfs.Build())) == nullptr);
}

TEST_CASE("RomFS rejects an entry past the end of its table", "[core][file_sys]") {
    auto romfs = MakeSmallRomFS();
    romfs.SetDirectory(0x18, Sibling, 0x1000);
    REQUIRE(ExtractRomFS(MakeFile(romfs.Build())) == nullptr);
}

TEST_CASE("RomFS rejects a table larger than the file without allocating it",
          "[core][file_sys]") {
    auto bytes = MakeSmallRomFS().Build();
    Put(bytes, 0x20, u64{0x7FFF'FFFF'FFFF'0000});
    REQUIRE(ExtractRomFS(MakeFile(std::move(bytes))) == nullptr);
}

// A chain of directories the given number of levels below the root.
std::vector<u8> MakeDeepRomFS(size_t depth) {
    RomFSBuilder romfs;
    romfs.AddDirectory(0, Empty, Empty, Empty, "");
    u32 parent = 0;
    for (size_t i = 0; i < depth; ++i) {
        const u32 child = romfs.AddDirectory(parent, Empty, Empty, Empty, "d");
        romfs.SetDirectory(parent, ChildDir, child);
        parent = child;
    }
    return romfs.Build();
}

TEST_CASE("RomFS extracts a tree as deep as a Horizon path allows", "[core][file_sys]") {
    auto dir = ExtractRomFS(MakeFile(MakeDeepRomFS(0x300 / 2)));
    REQUIRE(dir != nullptr);
    size_t depth = 0;
    while (!dir->GetSubdirectories().empty()) {
        dir = dir->GetSubdirectories().front();
        ++depth;
    }
    REQUIRE(depth == 0x300 / 2);
}

TEST_CASE("RomFS rejects a tree deeper than a Horizon path allows", "[core][file_sys]") {
    REQUIRE(ExtractRomFS(MakeFile(MakeDeepRomFS(100000))) == nullptr);
}

// What an NCA read of a file: the largest single read asked of it and the sum of all of them.
// A table buffered whole, even where allocating it succeeds, shows as one read of its size.
struct ReadCounter {
    size_t largest = 0;
    u64 total = 0;
};

class CountingFile final : public VfsFile {
public:
    CountingFile(VirtualFile base_, ReadCounter& counter_)
        : base{std::move(base_)}, counter{counter_} {}
    std::string GetName() const override {
        return base->GetName();
    }
    size_t GetSize() const override {
        return base->GetSize();
    }
    size_t GetHeldSizeInRange(size_t offset, size_t length) const override {
        return base->GetHeldSizeInRange(offset, length);
    }
    bool Resize(size_t) override {
        return false;
    }
    VirtualDir GetContainingDirectory() const override {
        return nullptr;
    }
    bool IsWritable() const override {
        return false;
    }
    bool IsReadable() const override {
        return true;
    }
    size_t Read(u8* data, size_t length, size_t offset) const override {
        counter.largest = std::max(counter.largest, length);
        counter.total += length;
        return base->Read(data, length, offset);
    }
    size_t Write(const u8*, size_t, size_t) override {
        return 0;
    }
    bool Rename(std::string_view) override {
        return false;
    }

private:
    VirtualFile base;
    ReadCounter& counter;
};

// A table larger than the file holds is refused before any of it is read: what is read is the
// headers and the small tables the file does hold.
void RequireFewReads(const ReadCounter& reads) {
    INFO("largest read " << reads.largest << ", total " << reads.total);
    REQUIRE(reads.largest <= 0x10000);
    REQUIRE(reads.total <= 0x40000);
}

// A plaintext NCA, which nx2 opens without a header key, with one RomFS section spanning
// [0xC00, 0x4C00) whose FS header and contents the test fills in.
struct PlaintextNca {
    NcaHeader header{};
    NcaFsHeader fs{};
    std::vector<u8> section;

    PlaintextNca() {
        header.magic = NcaHeader::Magic3;
        header.content_type = NcaHeader::ContentType::Program;
        header.sdk_addon_version = 0x000C0000;
        header.fs_info[0].start_sector = 6;
        header.fs_info[0].end_sector = 0x26;
        fs.version = 2;
        fs.fs_type = NcaFsHeader::FsType::RomFs;
        fs.encryption_type = NcaFsHeader::EncryptionType::None;
    }

    std::vector<u8> Bytes() const {
        std::vector<u8> bytes(std::max<size_t>(0x4C00, 0xC00 + section.size()));
        std::memcpy(bytes.data(), &header, sizeof(header));
        std::memcpy(bytes.data() + sizeof(header), &fs, sizeof(fs));
        std::copy(section.begin(), section.end(), bytes.begin() + 0xC00);
        return bytes;
    }

    // Opens the first section of the NCA that file holds.
    static Result OpenFile(VirtualFile file) {
        auto reader = std::make_shared<NcaReader>();
        R_TRY(reader->Initialize(std::move(file), GetCryptoConfiguration(),
                                 GetNcaCompressionConfiguration()));
        NcaFileSystemDriver driver{reader};
        VirtualFile storage;
        NcaFsHeaderReader header_reader;
        R_TRY(driver.OpenStorage(&storage, &header_reader, 0));
        R_UNLESS(storage != nullptr, ResultInvalidNcaFsHeader);
        R_SUCCEED();
    }

    // claimed_size, when larger than the bytes, is a size a container claims for the NCA: the
    // file is opened as a range of that size over the bytes it really holds.
    // reads, when given, counts what the NCA reads of the file.
    Result Open(size_t claimed_size = 0, ReadCounter* reads = nullptr) const {
        VirtualFile file = MakeFile(Bytes());
        if (claimed_size > file->GetSize()) {
            file = std::make_shared<OffsetVfsFile>(std::move(file), claimed_size, 0);
        }
        if (reads != nullptr) {
            file = std::make_shared<CountingFile>(std::move(file), *reads);
        }
        return OpenFile(std::move(file));
    }

    // As Open, but returns the first section's storage, or nullptr if it does not open.
    VirtualFile OpenSection(size_t claimed_size, ReadCounter* reads = nullptr) const {
        VirtualFile file = MakeFile(Bytes());
        if (claimed_size > file->GetSize()) {
            file = std::make_shared<OffsetVfsFile>(std::move(file), claimed_size, 0);
        }
        if (reads != nullptr) {
            file = std::make_shared<CountingFile>(std::move(file), *reads);
        }
        auto reader = std::make_shared<NcaReader>();
        if (R_FAILED(reader->Initialize(std::move(file), GetCryptoConfiguration(),
                                        GetNcaCompressionConfiguration()))) {
            return nullptr;
        }
        NcaFileSystemDriver driver{reader};
        VirtualFile storage;
        NcaFsHeaderReader header_reader;
        if (R_FAILED(driver.OpenStorage(&storage, &header_reader, 0))) {
            return nullptr;
        }
        return storage;
    }
};

PlaintextNca MakeSha256Nca() {
    PlaintextNca nca;
    nca.fs.hash_type = NcaFsHeader::HashType::HierarchicalSha256Hash;
    auto& sha = nca.fs.hash_data.hierarchical_sha256_data;
    sha.hash_block_size = 0x1000;
    sha.hash_layer_count = 2;
    sha.hash_layer_region[0].offset = 0;
    sha.hash_layer_region[0].size = 0x20;
    sha.hash_layer_region[1].offset = 0x1000;
    sha.hash_layer_region[1].size = 0x1000;
    return nca;
}

TEST_CASE("NCA with a valid SHA-256 section opens", "[core][file_sys]") {
    REQUIRE(MakeSha256Nca().Open() == ResultSuccess);
}

TEST_CASE("NCA with an AES-XTS section opens a storage", "[core][file_sys]") {
    auto nca = MakeSha256Nca();
    nca.fs.encryption_type = NcaFsHeader::EncryptionType::AesXts;
    REQUIRE(nca.Open() == ResultSuccess);
}

/// Takes the installed header key out of memory for one test and puts it back after, so the
/// missing-key paths run on machines with keys too. The key files are not touched.
class WithoutHeaderKey {
public:
    WithoutHeaderKey()
        : key{Core::Crypto::KeyManager::Instance().TakeKeyForTest(
              Core::Crypto::S256KeyType::Header)} {}
    ~WithoutHeaderKey() {
        if (key) {
            Core::Crypto::KeyManager::Instance().RestoreKeyForTest(
                Core::Crypto::S256KeyType::Header, *key);
        }
    }
    WithoutHeaderKey(const WithoutHeaderKey&) = delete;
    WithoutHeaderKey& operator=(const WithoutHeaderKey&) = delete;

private:
    std::optional<Core::Crypto::Key256> key;
};

TEST_CASE("NCA without a header key reports the missing key", "[core][file_sys]") {
    const WithoutHeaderKey without_header_key;
    const NCA nca{MakeFile(std::vector<u8>(0xC00, 0xA5))};
    CHECK(nca.GetStatus() == Loader::ResultStatus::ErrorMissingHeaderKey);
}

TEST_CASE("NSP that cannot be decrypted reports the missing key", "[core][file_sys]") {
    const WithoutHeaderKey without_header_key;
    const auto nsp = MakeFile(MakePfs0WithFiles(
        {{"0123456789abcdef0123456789abcdef.cnmt.nca", std::vector<u8>(0xC00, 0xA5)}}));
    CHECK_FALSE(Loader::IsBootableGameContainer(nsp, Loader::FileType::NSP));
    CHECK(Loader::GetContainerProgramStatus(nsp, Loader::FileType::NSP) ==
          Loader::ResultStatus::ErrorMissingHeaderKey);
}

TEST_CASE("NSP without programs reports no missing key", "[core][file_sys]") {
    const auto nsp = MakeFile(MakePfs0WithFiles({{"readme.txt", std::vector<u8>(0x10)}}));
    CHECK_FALSE(Loader::IsBootableGameContainer(nsp, Loader::FileType::NSP));
    CHECK(Loader::GetContainerProgramStatus(nsp, Loader::FileType::NSP) ==
          Loader::ResultStatus::ErrorNSPMissingProgramNCA);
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

TEST_CASE("NSP application discovery preserves a standalone Switch 2 Edition ID",
          "[core][file_sys][home_menu]") {
    constexpr u64 Base = 0x0100152000022000ULL;
    constexpr u64 Edition = 0x04004D300C5AE001ULL;
    std::vector<std::pair<std::string, std::vector<u8>>> files;
    for (const u64 id : {Base, Edition}) {
        CNMTHeader header{};
        header.title_id = id;
        header.type = TitleType::Application;
        header.table_offset = sizeof(OptionalHeader);
        header.number_content_entries = 1;
        ContentRecord record{};
        record.nca_id.fill(id == Base ? 0x11 : 0x22);
        record.type = ContentRecordType::Program;
        const CNMT cnmt{header, {}, {record}, {}};
        files.emplace_back(std::to_string(id) + ".cnmt.nca",
                           MakeDiscoveryNca(id, NcaHeader::ContentType::Meta,
                                            MakePfs0WithFiles({{"title.cnmt", cnmt.Serialize()}})));
        const std::string program_name(32, id == Base ? '1' : '2');
        files.emplace_back(program_name + ".nca",
                           MakeDiscoveryNca(id, NcaHeader::ContentType::Program,
                                            MakePfs0WithFiles({{"main", {0}}})));
    }
    const NSP nsp{MakeFile(MakePfs0WithFiles(files))};
    CHECK(nsp.GetApplicationProgramTitleIDs() == std::vector<u64>{Base, Edition});
    const NSP selected{MakeFile(MakePfs0WithFiles(files)), Edition};
    CHECK(selected.GetProgramTitleID() == Edition);
}

TEST_CASE("Packed NSP update input uses the CNMT update type", "[core][file_sys][boot-inputs]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    const u64 update_id = GetUpdateTitleID(Base);
    TitleType update_type = TitleType::Update;
    SECTION("a correctly typed update is found") {}
    SECTION("an application-typed update remains supported") {
        update_type = TitleType::Application;
    }

    const auto meta_nca = [](u64 id, TitleType type, u8 content_id) {
        CNMTHeader header{};
        header.title_id = id;
        header.type = type;
        header.table_offset = sizeof(OptionalHeader);
        header.number_content_entries = 1;
        ContentRecord record{};
        record.nca_id.fill(content_id);
        record.type = ContentRecordType::Program;
        const CNMT cnmt{header, {}, {record}, {}};
        return MakeDiscoveryNca(id, NcaHeader::ContentType::Meta,
                                MakePfs0WithFiles({{"title.cnmt", cnmt.Serialize()}}));
    };
    const auto partition = MakePfs0WithFiles({{"main", {0}}});
    auto update = MakeDiscoveryNca(update_id, NcaHeader::ContentType::Program, partition);
    NcaFsHeader fs{};
    std::memcpy(&fs, update.data() + NcaHeader::Size, sizeof(fs));
    fs.encryption_type = NcaFsHeader::EncryptionType::AesCtrEx;
    Put(update, NcaHeader::Size, fs);
    const auto file = MakeFile(
        MakePfs0WithFiles({{"base.cnmt.nca", meta_nca(Base, TitleType::Application, 0x11)},
                           {"update.cnmt.nca", meta_nca(update_id, update_type, 0x22)},
                           {"11111111111111111111111111111111.nca",
                            MakeDiscoveryNca(Base, NcaHeader::ContentType::Program, partition)},
                           {"22222222222222222222222222222222.nca", update}}));
    Core::System system{Service::Account::ProfileStorage::Scratch};
    system.SetContentProvider(std::make_unique<ContentProviderUnion>());
    Loader::AppLoader_NSP loader{file, system.GetFileSystemController(),
                                 system.GetContentProvider(), Base, 0};
    VirtualFile packed;
    REQUIRE(loader.ReadUpdateRaw(packed) == Loader::ResultStatus::Success);
    REQUIRE(packed);
    CHECK(packed->ReadAllBytes() == update);
}

TEST_CASE("A secondary update program keeps its package's CNMT version", "[boot-version]") {
    constexpr u64 Base = 0x0400ABCD00010000ULL;
    constexpr u64 Update = GetUpdateTitleID(Base);
    CNMTHeader header{};
    header.title_id = Update;
    header.title_version = 0x90000;
    header.type = TitleType::Update;
    header.table_offset = sizeof(OptionalHeader);
    header.number_content_entries = 2;
    ContentRecord first{};
    first.type = ContentRecordType::Program;
    first.nca_id.fill(0x11);
    ContentRecord second = first;
    second.id_offset = 1;
    second.nca_id.fill(0x22);
    const CNMT cnmt{header, {}, {first, second}, {}};
    const auto section = MakePfs0WithFiles({{"main", {0}}});
    const auto nsp =
        MakeFile(MakePfs0WithFiles({
            {"update.cnmt.nca", MakeDiscoveryNca(Update, NcaHeader::ContentType::Meta,
                                               MakePfs0WithFiles({{"title.cnmt", cnmt.Serialize()}}))},
            {"11111111111111111111111111111111.nca",
             MakeDiscoveryNca(Update, NcaHeader::ContentType::Program, section)},
            {"22222222222222222222222222222222.nca",
             MakeDiscoveryNca(Update + 1, NcaHeader::ContentType::Program, section)},
        }));
    ManualContentProvider provider;
    REQUIRE(provider.AddEntriesFromContainer(nsp));
    const auto versions = provider.ListUpdateVersions(Update + 1);
    REQUIRE(versions.size() == 1);
    CHECK(versions.front().version == 0x90000);
    const NSP container{nsp};
    CHECK(container.GetPackedUpdateVersion(Base) == 0x90000);
    CHECK(container.GetPackedUpdateVersion(Base + 1) == 0x90000);
}

TEST_CASE("Manual update registration ignores unsupported content record types", "[boot-version]") {
    constexpr u64 Update = GetUpdateTitleID(0x0400ABCD00010000ULL);
    constexpr u32 Version = 0x90000;
    const auto file = MakeFile({0});
    ManualContentProvider provider;

    provider.AddEntryWithVersion(TitleType::Update, ContentRecordType::Count, Update, Version,
                                 "ignored", file);
    CHECK(provider.ListUpdateVersions(Update).empty());
    CHECK(provider.ListEntriesFilter(TitleType::Update, {}, Update).empty());

    provider.AddEntryWithVersion(TitleType::Update, ContentRecordType::DeltaFragment, Update,
                                 Version, "valid", file);
    provider.AddEntryWithVersion(TitleType::Update, ContentRecordType::Count, Update, Version,
                                 "ignored", file);

    const auto versions = provider.ListUpdateVersions(Update);
    REQUIRE(versions.size() == 1);
    CHECK(versions.front().version_string == "valid");
    CHECK(provider.GetEntryForVersion(Update, ContentRecordType::DeltaFragment, Version) == file);
    CHECK(provider.ListEntriesFilter(TitleType::Update, {}, Update).size() == 1);
}

TEST_CASE("Boot version tolerates an XCI with no secure partition", "[boot-version]") {
    Core::System system{Service::Account::ProfileStorage::Scratch};
    const auto file = std::make_shared<VectorVfsFile>(std::vector<u8>(0x200), "broken.xci");
    Loader::AppLoader_XCI loader{file, system.GetFileSystemController(), system.GetContentProvider(),
                                 0, 0};
    CHECK(loader.ReadBootVersion(system).empty());
}

TEST_CASE("NSP discovery skips unreadable NCA metadata", "[core][file_sys][nca_discovery]") {
    if (Core::Crypto::KeyManager::Instance().HasKey(Core::Crypto::S256KeyType::Header)) {
        SKIP("A header key is installed");
    }
    Tests::InitializeTestLog();
    Common::Log::SetRingCapacity(1024);
    SCOPE_EXIT { Common::Log::SetRingCapacity(0); };

    constexpr u64 TitleId = 0x0100000000010000;
    const std::string program_name = "0123456789abcdef0123456789abcdef.nca";
    std::vector<std::pair<std::string, std::vector<u8>>> files;
    const std::vector<u8> unreadable(0xC00, 0xA5);

    SECTION("Encrypted metadata without keys retains its error without a title ID") {
        for (unsigned i = 0; i < 61; ++i) {
            files.emplace_back(std::to_string(i) + ".cnmt.nca", unreadable);
        }
        const NSP nsp{MakeFile(MakePfs0WithFiles(files))};
        CHECK(nsp.GetProgramStatus() == Loader::ResultStatus::ErrorMissingHeaderKey);
        CHECK(nsp.GetProgramTitleID() == 0);
        CHECK(nsp.GetProgramTitleIDs().empty());
    }

    SECTION("Content records are checked before their NCA metadata is read") {
        CNMTHeader header{};
        header.title_id = TitleId;
        header.type = TitleType::Application;
        header.table_offset = sizeof(OptionalHeader);
        header.number_content_entries = 1;
        ContentRecord record{};
        record.nca_id = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF,
                         0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF};
        record.type = ContentRecordType::Program;
        const CNMT cnmt{header, {}, {record}, {}};
        files.emplace_back("meta.cnmt.nca",
                           MakeDiscoveryNca(TitleId, NcaHeader::ContentType::Meta,
                                            MakePfs0WithFiles({{"test.cnmt", cnmt.Serialize()}})));

        SECTION("An unreadable program retains its missing-key diagnostic") {
            files.emplace_back(program_name, unreadable);
            const NSP nsp{MakeFile(MakePfs0WithFiles(files))};
            CHECK(nsp.GetProgramStatus() == Loader::ResultStatus::ErrorMissingHeaderKey);
            CHECK(nsp.GetProgramTitleIDs().empty());
        }
        SECTION("An unreadable metadata sibling does not mask a valid program") {
            files.emplace_back("bad.cnmt.nca", unreadable);
            files.emplace_back(program_name,
                               MakeDiscoveryNca(TitleId, NcaHeader::ContentType::Program,
                                                MakePfs0WithFiles({{"main", {0}}})));
            const NSP nsp{MakeFile(MakePfs0WithFiles(files))};
            CHECK(nsp.GetProgramStatus() == Loader::ResultStatus::Success);
            CHECK(nsp.GetProgramTitleID() == TitleId);
            CHECK(nsp.GetProgramTitleIDs() == std::vector<u64>{TitleId});
        }
        SECTION("An initialized update retains its metadata without a base RomFS") {
            auto program = MakeDiscoveryNca(TitleId, NcaHeader::ContentType::Program,
                                            MakePfs0WithFiles({{"main", {0}}}));
            NcaFsHeader fs{};
            std::memcpy(&fs, program.data() + NcaHeader::Size, sizeof(fs));
            fs.encryption_type = NcaFsHeader::EncryptionType::AesCtrEx;
            Put(program, NcaHeader::Size, fs);
            files.emplace_back(program_name, std::move(program));
            const NSP nsp{MakeFile(MakePfs0WithFiles(files))};
            CHECK(nsp.GetProgramStatus() == Loader::ResultStatus::ErrorMissingBKTRBaseRomFS);
            CHECK(nsp.GetProgramTitleIDs() == std::vector<u64>{TitleId});
            CHECK(nsp.GetNCA(TitleId, ContentRecordType::Program) != nullptr);
        }
        SECTION("A bundled update does not hide a base program's missing key") {
            auto base = MakeDiscoveryNca(TitleId, NcaHeader::ContentType::Program,
                                         MakePfs0WithFiles({{"main", {0}}}));
            Put(base, offsetof(NcaHeader, magic), NcaHeader::Magic3);
            // Key generation 0 asked for master key 00's key area key, which key_derivation and
            // keyblob_cmac leave derived in the KeyManager when they run first: take a generation
            // no test derives.
            constexpr u8 KeyGeneration = 0x10; // master key 0x0F
            Put(base, offsetof(NcaHeader, key_generation), KeyGeneration);
            if (Core::Crypto::KeyManager::Instance().HasKey(
                    Core::Crypto::S128KeyType::KeyArea, KeyGeneration - 1,
                    static_cast<u64>(Core::Crypto::KeyAreaKeyType::Application))) {
                SKIP("A key area key for this key generation is loaded");
            }
            REQUIRE(NCA{MakeFile(base)}.GetStatus() ==
                    Loader::ResultStatus::ErrorMissingKeyAreaKey);
            files.emplace_back(program_name, std::move(base));

            header.title_id = TitleId + 0x800;
            header.type = TitleType::Update;
            record.nca_id.fill(0x11);
            const CNMT update_cnmt{header, {}, {record}, {}};
            files.emplace_back("update.cnmt.nca",
                               MakeDiscoveryNca(TitleId + 0x800, NcaHeader::ContentType::Meta,
                                                MakePfs0WithFiles(
                                                    {{"test.cnmt", update_cnmt.Serialize()}})));
            files.emplace_back("11111111111111111111111111111111.nca",
                               MakeDiscoveryNca(TitleId + 0x800, NcaHeader::ContentType::Program,
                                                MakePfs0WithFiles({{"main", {0}}})));
            const auto file = MakeFile(MakePfs0WithFiles(files));
            const NSP nsp{file};
            CHECK(nsp.GetProgramTitleID() == TitleId);
            CHECK(nsp.GetProgramStatus() == Loader::ResultStatus::ErrorMissingKeyAreaKey);
            CHECK(Loader::GetContainerProgramStatus(file, Loader::FileType::NSP) ==
                  Loader::ResultStatus::ErrorMissingKeyAreaKey);
        }
        SECTION("An unreadable duplicate never masks a readable program") {
            record.nca_id.fill(0x11);
            const CNMT duplicate_cnmt{header, {}, {record}, {}};
            const auto readable = MakeDiscoveryNca(TitleId, NcaHeader::ContentType::Program,
                                                    MakePfs0WithFiles({{"main", {0}}}));
            for (const bool readable_first : {true, false}) {
                DYNAMIC_SECTION("Readable program first: " << readable_first) {
                    auto duplicates = files;
                    duplicates.emplace_back(
                        "duplicate.cnmt.nca",
                        MakeDiscoveryNca(TitleId, NcaHeader::ContentType::Meta,
                                         MakePfs0WithFiles(
                                             {{"test.cnmt", duplicate_cnmt.Serialize()}})));
                    duplicates.emplace_back(program_name,
                                            readable_first ? readable : unreadable);
                    duplicates.emplace_back("11111111111111111111111111111111.nca",
                                            readable_first ? unreadable : readable);
                    const NSP nsp{MakeFile(MakePfs0WithFiles(duplicates))};
                    CHECK(nsp.GetProgramTitleID() == TitleId);
                    CHECK(nsp.GetProgramStatus() == Loader::ResultStatus::Success);
                    const auto program = nsp.GetNCA(TitleId, ContentRecordType::Program);
                    REQUIRE(program != nullptr);
                    CHECK(program->GetStatus() == Loader::ResultStatus::Success);
                }
            }
        }
    }

    for (const auto& line : Common::Log::ReadRing(0)) {
        INFO(line.text);
        CHECK(line.text.find("m_body_storage != nullptr") == std::string::npos);
    }
}

TEST_CASE("NCA rejects a file shorter than its header", "[core][file_sys]") {
    auto reader = std::make_shared<NcaReader>();
    REQUIRE(reader->Initialize(MakeFile(std::vector<u8>(0x100)), GetCryptoConfiguration(),
                               GetNcaCompressionConfiguration()) == ResultInvalidNcaHeader);
}

TEST_CASE("NCA rejects a file that holds less than its header, whatever size it claims",
          "[core][file_sys]") {
    // The first 0x300 bytes of a plaintext NCA3 header (its magic included) in a range that claims
    // 64 KiB: the header read comes back short and the NCA is refused, instead of the raw bytes
    // being taken for a decrypted header.
    std::vector<u8> bytes = MakeSha256Nca().Bytes();
    bytes.resize(0x300);
    const VirtualFile file =
        std::make_shared<OffsetVfsFile>(MakeFile(std::move(bytes)), size_t{0x10000}, 0);
    auto reader = std::make_shared<NcaReader>();
    REQUIRE(reader->Initialize(file, GetCryptoConfiguration(), GetNcaCompressionConfiguration()) ==
            ResultInvalidNcaHeader);
}

TEST_CASE("NCA headers that are whole still open, plaintext NCA3 and decrypted",
          "[core][file_sys]") {
    for (const bool decrypted : {false, true}) {
        INFO("decrypted " << decrypted);
        auto nca = MakeSha256Nca();
        if (decrypted) {
            nca.header.magic = NcaHeader::MagicDecrypted;
        }
        auto reader = std::make_shared<NcaReader>();
        REQUIRE(reader->Initialize(MakeFile(nca.Bytes()), GetCryptoConfiguration(),
                                   GetNcaCompressionConfiguration()) == ResultSuccess);
        CHECK(reader->GetMagic() == nca.header.magic);
    }
}

TEST_CASE("NCA rejects a SHA-256 block smaller than a hash", "[core][file_sys]") {
    auto nca = MakeSha256Nca();
    nca.fs.hash_data.hierarchical_sha256_data.hash_block_size = 8;
    REQUIRE(nca.Open() == ResultInvalidHierarchicalSha256BlockSize);
}

TEST_CASE("NCA with a SHA-256 block larger than the file opens without allocating it",
          "[core][file_sys]") {
    auto nca = MakeSha256Nca();
    auto& sha = nca.fs.hash_data.hierarchical_sha256_data;
    sha.hash_block_size = 0x10000;
    REQUIRE(nca.Open() == ResultSuccess);
    sha.hash_block_size = 0x40000000;
    REQUIRE(nca.Open() == ResultSuccess);
}

TEST_CASE("NCA rejects a SHA-256 hash layer larger than one block", "[core][file_sys]") {
    auto nca = MakeSha256Nca();
    nca.fs.hash_data.hierarchical_sha256_data.hash_layer_region[0].size = 0x2000;
    REQUIRE(nca.Open() == ResultInvalidHierarchicalSha256BlockSize);
}

TEST_CASE("NCA rejects a SHA-256 hash region past the section before allocating it",
          "[core][file_sys]") {
    auto nca = MakeSha256Nca();
    nca.fs.hash_data.hierarchical_sha256_data.hash_layer_region[0].size = s64{1} << 60;
    REQUIRE(nca.Open() == ResultNcaBaseStorageOutOfRangeC);
}

// A SHA-256 section whose data layer claims 16 GiB, in an NCA its container claims to be 2 TiB:
// the section reports the claimed size, and the file holds only the NCA's first bytes. `data` is
// what the file holds at the start of the data layer.
PlaintextNca MakeClaimedSha256Nca(const std::vector<u8>& data) {
    auto nca = MakeSha256Nca();
    nca.header.fs_info[0].end_sector = 0xFFFFFF06;
    auto& sha = nca.fs.hash_data.hierarchical_sha256_data;
    sha.hash_block_size = 0x100000;
    sha.hash_layer_region[1].offset = 0x1000;
    sha.hash_layer_region[1].size = s64{1} << 34;
    nca.section.assign(0x1000, 0);
    nca.section.insert(nca.section.end(), data.begin(), data.end());
    return nca;
}

// What a parser reads of an NCA section whose size is a claim is the bytes the file delivers, a
// step at a time, not what the parser's header declares.
void RequireReadsAsDelivered(const ReadCounter& reads) {
    INFO("largest read " << reads.largest << ", total " << reads.total);
    REQUIRE(reads.largest <= 0x10000);
    REQUIRE(reads.total <= 0x40000);
}

TEST_CASE("PFS0 in an NCA section that claims more than its file holds reads its header only as "
          "far as the bytes arrive",
          "[core][file_sys]") {
    // A header for 0x10000000 entries: 6 GiB of entries, inside the 16 GiB the section claims.
    std::vector<u8> header;
    Put(header, 0, Common::MakeMagic('P', 'F', 'S', '0'));
    Put(header, 4, u32{0x10000000});
    Put(header, 8, u32{0x100});
    Put(header, 12, u32{0});
    ReadCounter reads;
    const auto storage = MakeClaimedSha256Nca(header).OpenSection(size_t{1} << 41, &reads);
    REQUIRE(storage != nullptr);
    REQUIRE(storage->GetSize() == size_t{1} << 34);
    reads = {};
    std::vector<std::string> refusals;
    {
        Tests::InitializeTestLog();
        Common::Log::SetRingCapacity(256);
        SCOPE_EXIT {
            Common::Log::SetRingCapacity(0);
        };
        const PartitionFilesystem fs{storage};
        REQUIRE(fs.GetStatus() == Loader::ResultStatus::ErrorIncorrectPFSFileSize);
        for (const auto& line : Common::Log::ReadRing(0)) {
            if (line.text.find("Refused the PFS0 header") != std::string::npos) {
                refusals.push_back(line.text);
            }
        }
    }
    REQUIRE(refusals.size() == 1);
    INFO(refusals[0]);
    // A section of an NCA has no name: the line says so by naming none.
    CHECK(refusals[0].find("Refused the PFS0 header: it declares") != std::string::npos);
    CHECK(refusals[0].find(fmt::format("declares {} bytes", 0x10 + 0x18ULL * 0x10000000 + 0x100)) !=
          std::string::npos);
    RequireReadsAsDelivered(reads);
}

TEST_CASE("RomFS in an NCA section that claims more than its file holds reads its tables only as "
          "far as the bytes arrive",
          "[core][file_sys]") {
    // Each table in turn claims 8 GiB, inside the 16 GiB the section claims.
    for (const size_t size_field : {size_t{0x20}, size_t{0x40}}) {
        INFO((size_field == 0x20 ? "directory table" : "file table"));
        auto bytes = MakeSmallRomFS().Build();
        Put(bytes, size_field, u64{1} << 33);
        ReadCounter reads;
        const auto storage = MakeClaimedSha256Nca(bytes).OpenSection(size_t{1} << 41, &reads);
        REQUIRE(storage != nullptr);
        reads = {};
        REQUIRE(ExtractRomFS(storage) == nullptr);
        RequireReadsAsDelivered(reads);
    }
}

TEST_CASE("PFS0 and RomFS in an NCA section that claims more than its file holds read what the "
          "file holds",
          "[core][file_sys]") {
    const auto pfs = MakeClaimedSha256Nca(MakePfs0({"a", "bc"})).OpenSection(size_t{1} << 41);
    REQUIRE(pfs != nullptr);
    const PartitionFilesystem fs{pfs};
    REQUIRE(fs.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(fs.GetFiles().size() == 2);
    const auto romfs = MakeClaimedSha256Nca(MakeSmallRomFS().Build()).OpenSection(size_t{1} << 41);
    REQUIRE(romfs != nullptr);
    REQUIRE(ExtractRomFS(romfs) != nullptr);
}

// A SHA-256 section whose data layer holds `data` in full, with the given encryption. A
// plaintext NCA opens an AES-CTR section without keys: what it reads is the stored bytes
// decrypted with the key it derives, which is all a comparison of two ways of reading needs.
PlaintextNca MakeHeldSha256Nca(const std::vector<u8>& data,
                               NcaFsHeader::EncryptionType encryption) {
    auto nca = MakeSha256Nca();
    nca.fs.encryption_type = encryption;
    auto& sha = nca.fs.hash_data.hierarchical_sha256_data;
    sha.hash_block_size = 0x100000;
    sha.hash_layer_region[1].offset = 0x1000;
    sha.hash_layer_region[1].size = static_cast<s64>(data.size());
    nca.section.assign(0x1000, 0);
    nca.section.insert(nca.section.end(), data.begin(), data.end());
    // The file covers the section's last sector, as a real NCA's does: sections are whole sectors.
    nca.section.resize((nca.section.size() + 0x1FF) & ~size_t{0x1FF});
    nca.header.fs_info[0].end_sector = static_cast<u32>(6 + nca.section.size() / 0x200);
    return nca;
}

TEST_CASE("Reading in steps gives what one read gives through an NCA section's layers, at any "
          "offset",
          "[core][file_sys]") {
    std::vector<u8> data(0x50000);
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<u8>(i * 7 + (i >> 9));
    }
    for (const auto encryption :
         {NcaFsHeader::EncryptionType::None, NcaFsHeader::EncryptionType::AesCtr,
          NcaFsHeader::EncryptionType::AesXts}) {
        for (const size_t claimed : {size_t{0}, size_t{1} << 41}) {
            INFO("encryption " << static_cast<int>(encryption) << ", claimed " << claimed);
            const auto storage = MakeHeldSha256Nca(data, encryption).OpenSection(claimed);
            REQUIRE(storage != nullptr);
            // Three steps and part of a fourth, from offsets not aligned to an AES block.
            for (const size_t offset : {size_t{0}, size_t{3}, size_t{0x1003}}) {
                INFO("offset " << offset);
                const size_t size = 0x48000 - offset;
                const auto stepped = ReadDeliveredBytes(*storage, size, offset);
                REQUIRE(stepped.size() == size);
                REQUIRE(stepped == storage->ReadBytes(size, offset));
            }
        }
    }
}

TEST_CASE("PFS0 with more than one step of metadata parses in an NCA section", "[core][file_sys]") {
    // 3000 entries: 72000 bytes of entries, past the first 64 KiB step.
    std::vector<std::string> names;
    for (int i = 0; i < 3000; ++i) {
        names.push_back(fmt::format("f{}", i));
    }
    const auto storage = MakeHeldSha256Nca(MakePfs0(names), NcaFsHeader::EncryptionType::None)
                             .OpenSection(size_t{1} << 41);
    REQUIRE(storage != nullptr);
    const PartitionFilesystem fs{storage};
    REQUIRE(fs.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(fs.GetFiles().size() == names.size());
}

TEST_CASE("An AES-XTS NCA section that claims more than its file holds delivers nothing of a step "
          "the file cannot complete",
          "[core][file_sys]") {
    // The section's data layer claims 16 GiB; the file holds a few KiB of it, less than the first
    // 64 KiB step. That step reads nothing instead of making up the rest, and the read stops there.
    auto nca = MakeClaimedSha256Nca(std::vector<u8>(0x100, 0xA5));
    nca.fs.encryption_type = NcaFsHeader::EncryptionType::AesXts;
    ReadCounter reads;
    const auto storage = nca.OpenSection(size_t{1} << 41, &reads);
    REQUIRE(storage != nullptr);
    REQUIRE(storage->GetSize() == size_t{1} << 34);
    reads = {};
    const auto delivered = ReadDeliveredBytes(*storage, size_t{64} << 20);
    REQUIRE(delivered.empty());
    RequireReadsAsDelivered(reads);
}

TEST_CASE("A section whose data ends inside a sector reads to its end with every encryption",
          "[core][file_sys]") {
    // 0x4FFF3 bytes of data: the section's last sector holds 13 bytes of it and padding. Reads up
    // to the data's end stay inside the sectors the file holds, so they complete.
    constexpr size_t size = 0x4FFF3;
    std::vector<u8> data(size);
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<u8>(i * 13 + (i >> 8));
    }
    for (const auto encryption :
         {NcaFsHeader::EncryptionType::None, NcaFsHeader::EncryptionType::AesCtr,
          NcaFsHeader::EncryptionType::AesXts}) {
        for (const size_t claimed : {size_t{0}, size_t{1} << 41}) {
            INFO("encryption " << static_cast<int>(encryption) << ", claimed " << claimed);
            const auto storage = MakeHeldSha256Nca(data, encryption).OpenSection(claimed);
            REQUIRE(storage != nullptr);
            REQUIRE(storage->GetSize() == size);
            const auto whole = storage->ReadBytes(size, 0);
            REQUIRE(whole.size() == size);
            const auto tail = storage->ReadBytes(13, size - 13);
            REQUIRE(tail.size() == 13);
            REQUIRE(std::equal(tail.begin(), tail.end(), whole.end() - 13));
            REQUIRE(ReadDeliveredBytes(*storage, size) == whole);
            if (encryption == NcaFsHeader::EncryptionType::None) {
                REQUIRE(whole == data);
            }
        }
    }
}

// A range of `held` bytes of `fill` that claims to be 1 GiB.
VirtualFile MakeClaimedFill(size_t held, u8 fill) {
    return std::make_shared<OffsetVfsFile>(MakeFile(std::vector<u8>(held, fill)), size_t{1} << 30,
                                           0);
}

TEST_CASE("A region switch storage stops where the storage it reads from stops",
          "[core][file_sys]") {
    // Inside [0x800, 0x1800) reads the first storage, outside it the second; each holds 0x1000.
    const RegionSwitchStorage storage{
        MakeClaimedFill(0x1000, 'i'), MakeClaimedFill(0x1000, 'o'), {0x800, 0x1000}};
    std::vector<u8> buffer(0x3000, 0xEE);
    // Outside up to 0x800, then inside, whose storage ends at 0x1000.
    REQUIRE(storage.Read(buffer.data(), buffer.size(), 0) == 0x1000);
    // Nothing past what was read is written.
    REQUIRE(std::all_of(buffer.begin() + 0x1000, buffer.end(), [](u8 b) { return b == 0xEE; }));
    REQUIRE(std::all_of(buffer.begin(), buffer.begin() + 0x800, [](u8 b) { return b == 'o'; }));
    REQUIRE(std::all_of(buffer.begin() + 0x800, buffer.begin() + 0x1000,
                        [](u8 b) { return b == 'i'; }));
    // Everything held reads as before.
    std::vector<u8> held(0x1000, 0);
    REQUIRE(storage.Read(held.data(), held.size(), 0) == held.size());
    REQUIRE(held[0x7FF] == 'o');
    REQUIRE(held[0x800] == 'i');
}

TEST_CASE("An AES-CTR-EX storage reads nothing of a read its data storage cannot complete",
          "[core][file_sys]") {
    // One entry, not encrypted, over [0, 0x100000); the data storage claims 1 GiB and holds 0x1000.
    constexpr s64 end = 0x100000;
    const BucketTree::NodeHeader node{0, 1, end};
    std::vector<u8> node_storage(AesCtrCounterExtendedStorage::NodeSize);
    Put(node_storage, 0, node);
    Put(node_storage, sizeof(node), s64{0});
    std::vector<u8> entry_storage(AesCtrCounterExtendedStorage::NodeSize);
    Put(entry_storage, 0, node);
    AesCtrCounterExtendedStorage::Entry entry{};
    entry.encryption_value = AesCtrCounterExtendedStorage::Entry::Encryption::NotEncrypted;
    Put(entry_storage, sizeof(node), entry);
    std::unique_ptr<AesCtrCounterExtendedStorage::IDecryptor> decryptor;
    REQUIRE(AesCtrCounterExtendedStorage::CreateSoftwareDecryptor(&decryptor) == ResultSuccess);
    const std::array<u8, AesCtrCounterExtendedStorage::KeySize> key{};
    AesCtrCounterExtendedStorage storage;
    REQUIRE(storage.Initialize(key.data(), key.size(), 0, 0, MakeClaimedFill(0x1000, 'd'),
                               MakeFile(node_storage), MakeFile(entry_storage), 1,
                               std::move(decryptor)) == ResultSuccess);
    std::vector<u8> buffer(0x2000, 0xEE);
    // Past what the data storage holds: nothing, and zeros rather than the raw bytes it read.
    REQUIRE(storage.Read(buffer.data(), buffer.size(), 0) == 0);
    CHECK(std::all_of(buffer.begin(), buffer.end(), [](u8 b) { return b == 0; }));
    // Inside it: read as before.
    REQUIRE(storage.Read(buffer.data(), 0x1000, 0) == 0x1000);
    REQUIRE(std::all_of(buffer.begin(), buffer.begin() + 0x1000, [](u8 b) { return b == 'd'; }));
}

TEST_CASE("AES-XTS and AES-CTR storages leave zeros, not the raw bytes, of a read they can't "
          "complete",
          "[core][file_sys]") {
    // Each reads a base that claims 1 GiB and holds 0x1000 bytes of 'r'.
    const std::array<u8, 0x10> key{};
    const std::array<u8, 0x10> iv{};
    AesXtsStorage xts{MakeClaimedFill(0x1000, 'r'),
                      key.data(),
                      key.data(),
                      key.size(),
                      iv.data(),
                      iv.size(),
                      0x200};
    AesCtrStorage ctr{MakeClaimedFill(0x1000, 'r'), key.data(), key.size(), iv.data(), iv.size()};
    for (IStorage* const storage : std::initializer_list<IStorage*>{&xts, &ctr}) {
        std::vector<u8> buffer(0x2000, 0xEE);
        REQUIRE(storage->Read(buffer.data(), buffer.size(), 0) == 0);
        CHECK(std::all_of(buffer.begin(), buffer.end(), [](u8 b) { return b == 0; }));
        // A read the base completes is decrypted as before.
        REQUIRE(storage->Read(buffer.data(), 0x1000, 0) == 0x1000);
        CHECK_FALSE(
            std::all_of(buffer.begin(), buffer.begin() + 0x1000, [](u8 b) { return b == 'r'; }));
    }
}

// A patch's indirect storage over [0, 0x8000): [0, 0x3000) from the base at 0x1000,
// [0x3000, 0x5000) from the patch data at 0, [0x5000, 0x8000) from the base at 0x4000.
// An indirect storage that also says why OperatePerEntry refuses a range.
class ProbedIndirectStorage final : public IndirectStorage {
public:
    Result Refusal(s64 offset, s64 size) {
        return OperatePerEntry<true, true>(
            offset, size, [](VirtualFile, s64, s64, s64) -> Result { R_SUCCEED(); });
    }
};

struct IndirectLayout {
    static constexpr s64 End = 0x8000;
    std::shared_ptr<ProbedIndirectStorage> storage = std::make_shared<ProbedIndirectStorage>();

    using Entries = std::vector<std::array<s64, 3>>; // virtual offset, physical offset, storage

    IndirectLayout(VirtualFile base, VirtualFile patch)
        : IndirectLayout{std::move(base), std::move(patch),
                         Entries{{0x0000, 0x1000, 0}, {0x3000, 0x0000, 1}, {0x5000, 0x4000, 0}}} {}

    IndirectLayout(VirtualFile base, VirtualFile patch, const Entries& entries, s64 end = End) {
        // One node of entry sets holding one set, which holds the entries.
        const BucketTree::NodeHeader node{0, 1, end};
        std::vector<u8> node_storage(IndirectStorage::NodeSize);
        Put(node_storage, 0, node);
        Put(node_storage, sizeof(node), s64{0});
        const BucketTree::NodeHeader set{0, static_cast<s32>(entries.size()), end};
        std::vector<u8> entry_storage(IndirectStorage::NodeSize);
        Put(entry_storage, 0, set);
        for (size_t i = 0; i < entries.size(); ++i) {
            IndirectStorage::Entry entry{};
            entry.SetVirtualOffset(entries[i][0]);
            entry.SetPhysicalOffset(entries[i][1]);
            entry.storage_index = static_cast<s32>(entries[i][2]);
            Put(entry_storage, sizeof(set) + i * sizeof(entry), entry);
        }
        REQUIRE(storage->Initialize(MakeFile(node_storage), MakeFile(entry_storage),
                                    static_cast<s32>(entries.size())) == ResultSuccess);
        storage->SetStorage(0, std::move(base));
        storage->SetStorage(1, std::move(patch));
    }
};

std::vector<u8> Pattern(size_t size, u8 seed) {
    std::vector<u8> bytes(size);
    for (size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<u8>(i * 31 + seed + (i >> 8));
    }
    return bytes;
}

// What the layout reads at `offset` from `base` and `patch`.
std::vector<u8> IndirectExpected(const std::vector<u8>& base, const std::vector<u8>& patch) {
    std::vector<u8> out(IndirectLayout::End);
    std::copy_n(base.begin() + 0x1000, 0x3000, out.begin());
    std::copy_n(patch.begin(), 0x2000, out.begin() + 0x3000);
    std::copy_n(base.begin() + 0x4000, 0x3000, out.begin() + 0x5000);
    return out;
}

TEST_CASE("An indirect storage reads a valid patch as before, across entries and at any offset",
          "[core][file_sys]") {
    const auto base = Pattern(0x10000, 1);
    const auto patch = Pattern(0x2000, 2);
    IndirectLayout layout{MakeFile(base), MakeFile(patch)};
    const auto expected = IndirectExpected(base, patch);
    for (const auto& [offset, size] : std::array<std::pair<size_t, size_t>, 6>{{
             {0, 0x8000},
             {1, 0x7FFF},
             {0x2FF1, 0x20},
             {0x2FFF, 0x2002},
             {0x4FFD, 0x1003},
             {0x7FF0, 0x10},
         }}) {
        INFO("offset " << offset << ", size " << size);
        std::vector<u8> buffer(size, 0xEE);
        REQUIRE(layout.storage->Read(buffer.data(), size, offset) == size);
        CHECK(std::equal(buffer.begin(), buffer.end(), expected.begin() + offset));
    }
    CHECK(ReadDeliveredBytes(*layout.storage, IndirectLayout::End) == expected);
}

TEST_CASE("An indirect storage stops where the patch data it reads runs out", "[core][file_sys]") {
    // The patch data claims 1 GiB and holds 0x1000 of the 0x2000 its entry reads.
    const auto base = Pattern(0x10000, 1);
    IndirectLayout layout{MakeFile(base), MakeClaimedFill(0x1000, 'p')};
    std::vector<u8> buffer(IndirectLayout::End, 0xEE);
    REQUIRE(layout.storage->Read(buffer.data(), buffer.size(), 0) == 0x4000);
    CHECK(std::equal(buffer.begin(), buffer.begin() + 0x3000, base.begin() + 0x1000));
    CHECK(std::all_of(buffer.begin() + 0x3000, buffer.begin() + 0x4000,
                      [](u8 b) { return b == 'p'; }));
    // Nothing past where the bytes ran out is written.
    CHECK(std::all_of(buffer.begin() + 0x4000, buffer.end(), [](u8 b) { return b == 0xEE; }));
    CHECK(ReadDeliveredBytes(*layout.storage, IndirectLayout::End).size() == 0x4000);
}

TEST_CASE("An indirect storage over AES-CTR-EX patch data stops where that data runs out",
          "[core][file_sys]") {
    // The patch data is an AES-CTR-EX storage (one entry, not encrypted) whose data storage
    // holds 0x1000 bytes: it reads nothing of a read it cannot complete, so the indirect read
    // ends where the patch entry starts.
    constexpr s64 end = 0x100000;
    const BucketTree::NodeHeader node{0, 1, end};
    std::vector<u8> node_storage(AesCtrCounterExtendedStorage::NodeSize);
    Put(node_storage, 0, node);
    Put(node_storage, sizeof(node), s64{0});
    std::vector<u8> entry_storage(AesCtrCounterExtendedStorage::NodeSize);
    Put(entry_storage, 0, node);
    AesCtrCounterExtendedStorage::Entry entry{};
    entry.encryption_value = AesCtrCounterExtendedStorage::Entry::Encryption::NotEncrypted;
    Put(entry_storage, sizeof(node), entry);
    std::unique_ptr<AesCtrCounterExtendedStorage::IDecryptor> decryptor;
    REQUIRE(AesCtrCounterExtendedStorage::CreateSoftwareDecryptor(&decryptor) == ResultSuccess);
    const std::array<u8, AesCtrCounterExtendedStorage::KeySize> key{};
    auto ctr_ex = std::make_shared<AesCtrCounterExtendedStorage>();
    REQUIRE(ctr_ex->Initialize(key.data(), key.size(), 0, 0, MakeClaimedFill(0x1000, 'd'),
                               MakeFile(node_storage), MakeFile(entry_storage), 1,
                               std::move(decryptor)) == ResultSuccess);
    const auto base = Pattern(0x10000, 1);
    IndirectLayout layout{MakeFile(base), ctr_ex};
    std::vector<u8> buffer(IndirectLayout::End, 0xEE);
    REQUIRE(layout.storage->Read(buffer.data(), buffer.size(), 0) == 0x3000);
    CHECK(std::equal(buffer.begin(), buffer.begin() + 0x3000, base.begin() + 0x1000));
    // Past the count the buffer holds whatever the AES-CTR-EX layer left there: its data storage's
    // raw bytes, or zeros where the layer clears a read it can't complete, as it now does. The
    // count is what a caller goes by.
}

TEST_CASE("An indirect storage without its base reads as before and reports it once",
          "[core][file_sys]") {
    // The base is missing (an empty storage): the patch's own data reads. A read that reaches the
    // base still returns the size asked for, as it always did: its base entries are skipped (left
    // unwritten) instead of ending the read, and the missing base is reported once.
    const auto patch = Pattern(0x2000, 2);
    IndirectLayout layout{MakeFile({}), MakeFile(patch)};
    Tests::InitializeTestLog();
    Common::Log::SetRingCapacity(256);
    SCOPE_EXIT {
        Common::Log::SetRingCapacity(0);
    };
    std::vector<u8> buffer(0x5000, 0xEE);
    CHECK(layout.storage->Read(buffer.data(), 0x2000, 0x3000) == 0x2000);
    CHECK(std::equal(buffer.begin(), buffer.begin() + 0x2000, patch.begin()));
    CHECK(layout.storage->Read(buffer.data(), 0x5000, 0x3000) == 0x5000);
    CHECK(layout.storage->Read(buffer.data(), 0x1000, 0) == 0x1000);
    // Across the base entries and the patch entry between them: the patch's bytes are read.
    std::fill(buffer.begin(), buffer.end(), u8{0xEE});
    CHECK(layout.storage->Read(buffer.data(), 0x5000, 0x1000) == 0x5000);
    CHECK(std::equal(buffer.begin() + 0x2000, buffer.begin() + 0x4000, patch.begin()));
    size_t reports = 0;
    for (const auto& line : Common::Log::ReadRing(0)) {
        if (line.text.find("base storage that is not present") != std::string::npos) {
            ++reports;
        }
    }
    CHECK(reports == 1);
}

TEST_CASE("An indirect storage reads base entries across a short patch fragment in one read",
          "[core][file_sys]") {
    // [0x3000, 0x3800) from the patch is shorter than a fragment, so the base entries around it,
    // contiguous in the base, are read together in one continuous read.
    const IndirectLayout::Entries entries{
        {0x0000, 0x1000, 0}, {0x3000, 0x0000, 1}, {0x3800, 0x4800, 0}};
    const auto base = Pattern(0x10000, 1);
    const auto patch = Pattern(0x800, 2);
    std::vector<u8> expected(IndirectLayout::End);
    std::copy_n(base.begin() + 0x1000, 0x3000, expected.begin());
    std::copy_n(patch.begin(), 0x800, expected.begin() + 0x3000);
    std::copy_n(base.begin() + 0x4800, 0x4800, expected.begin() + 0x3800);
    {
        IndirectLayout layout{MakeFile(base), MakeFile(patch), entries};
        std::vector<u8> buffer(IndirectLayout::End, 0xEE);
        REQUIRE(layout.storage->Read(buffer.data(), buffer.size(), 0) == buffer.size());
        CHECK(buffer == expected);
    }
    {
        // The fragment's data holds 0x400 of its 0x800: the read stops there.
        IndirectLayout layout{MakeFile(base), MakeClaimedFill(0x400, 'p'), entries};
        std::vector<u8> buffer(IndirectLayout::End, 0xEE);
        REQUIRE(layout.storage->Read(buffer.data(), buffer.size(), 0) == 0x3400);
        CHECK(std::equal(buffer.begin(), buffer.begin() + 0x3000, expected.begin()));
    }
}

TEST_CASE("An indirect storage reads a valid AES-CTR-EX patch layer at unaligned offsets",
          "[core][file_sys]") {
    // The patch data is an AES-CTR-EX storage (one entry, not encrypted) over all its data, behind
    // the 16-byte alignment wrapper the NCA driver puts over it.
    constexpr s64 end = 0x2000;
    const BucketTree::NodeHeader node{0, 1, end};
    std::vector<u8> node_storage(AesCtrCounterExtendedStorage::NodeSize);
    Put(node_storage, 0, node);
    Put(node_storage, sizeof(node), s64{0});
    std::vector<u8> entry_storage(AesCtrCounterExtendedStorage::NodeSize);
    Put(entry_storage, 0, node);
    AesCtrCounterExtendedStorage::Entry entry{};
    entry.encryption_value = AesCtrCounterExtendedStorage::Entry::Encryption::NotEncrypted;
    Put(entry_storage, sizeof(node), entry);
    std::unique_ptr<AesCtrCounterExtendedStorage::IDecryptor> decryptor;
    REQUIRE(AesCtrCounterExtendedStorage::CreateSoftwareDecryptor(&decryptor) == ResultSuccess);
    const std::array<u8, AesCtrCounterExtendedStorage::KeySize> key{};
    const auto patch = Pattern(0x2000, 2);
    auto ctr_ex = std::make_shared<AesCtrCounterExtendedStorage>();
    REQUIRE(ctr_ex->Initialize(key.data(), key.size(), 0, 0, MakeFile(patch),
                               MakeFile(node_storage), MakeFile(entry_storage), 1,
                               std::move(decryptor)) == ResultSuccess);
    const auto base = Pattern(0x10000, 1);
    IndirectLayout layout{MakeFile(base),
                          std::make_shared<AlignmentMatchingStorage<0x10, 1>>(ctr_ex)};
    const auto expected = IndirectExpected(base, patch);
    for (const auto& [offset, size] : std::array<std::pair<size_t, size_t>, 4>{{
             {0x3001, 0x1FFE},
             {0x2FF3, 0x21},
             {0x4FF7, 0x13},
             {0, 0x8000},
         }}) {
        INFO("offset " << offset << ", size " << size);
        std::vector<u8> buffer(size, 0xEE);
        REQUIRE(layout.storage->Read(buffer.data(), size, offset) == size);
        CHECK(std::equal(buffer.begin(), buffer.end(), expected.begin() + offset));
    }
}

TEST_CASE("An indirect storage whose base is too small stops at the refused base entry",
          "[core][file_sys]") {
    // A base present but smaller than a base entry needs (an update over the wrong base version):
    // the range check refuses the entry, and the read ends where it starts. The patch's own data
    // still reads.
    const auto patch = Pattern(0x2000, 2);
    IndirectLayout layout{MakeFile(Pattern(0x2000, 1)), MakeFile(patch)};
    std::vector<u8> buffer(IndirectLayout::End, 0xEE);
    CHECK(layout.storage->Read(buffer.data(), buffer.size(), 0) == 0);
    CHECK(layout.storage->Read(buffer.data(), 0x2000, 0x3000) == 0x2000);
    CHECK(std::equal(buffer.begin(), buffer.begin() + 0x2000, patch.begin()));
    // From the patch entry into the refused base entry after it.
    CHECK(layout.storage->Read(buffer.data(), 0x3000, 0x3000) == 0x2000);
}

TEST_CASE("An indirect storage stops where an entry is refused", "[core][file_sys]") {
    // Each refusal OperatePerEntry can give for an entry ends the read where that entry starts;
    // the entries before it read in full.
    const auto base = Pattern(0x10000, 1);
    const auto patch = Pattern(0x2000, 2);
    const auto expected = IndirectExpected(base, patch);
    const auto check = [&](IndirectLayout& layout, size_t stop, Result refusal) {
        CHECK(layout.storage->Refusal(0, IndirectLayout::End) == refusal);
        std::vector<u8> buffer(IndirectLayout::End, 0xEE);
        CHECK(layout.storage->Read(buffer.data(), buffer.size(), 0) == stop);
        CHECK(std::equal(buffer.begin(), buffer.begin() + stop, expected.begin()));
        CHECK(std::all_of(buffer.begin() + stop, buffer.end(), [](u8 b) { return b == 0xEE; }));
    };
    SECTION("a patch entry past the end of the patch data (ResultIndirectStorageCorrupted)") {
        IndirectLayout layout{MakeFile(base), MakeFile(Pattern(0x1000, 2))};
        check(layout, 0x3000, ResultIndirectStorageCorrupted);
    }
    SECTION("a storage index that does not exist (ResultInvalidIndirectEntryStorageIndex)") {
        IndirectLayout layout{
            MakeFile(base), MakeFile(patch),
            IndirectLayout::Entries{{0x0000, 0x1000, 0}, {0x3000, 0x0000, 2}, {0x5000, 0x4000, 0}}};
        check(layout, 0x3000, ResultInvalidIndirectEntryStorageIndex);
    }
    SECTION("base entries read together that start past the end of the base "
            "(ResultInvalidIndirectEntryOffset)") {
        // A short patch fragment between two base entries contiguous in the base: they are read
        // in one continuous read, whose range check refuses them.
        IndirectLayout layout{
            MakeFile(Pattern(0x800, 1)), MakeFile(patch),
            IndirectLayout::Entries{{0x0000, 0x1000, 0}, {0x3000, 0x0000, 1}, {0x3800, 0x4800, 0}}};
        check(layout, 0, ResultInvalidIndirectEntryOffset);
    }
    SECTION("a first entry whose offset is outside the table") {
        IndirectLayout layout{MakeFile(base), MakeFile(patch),
                              IndirectLayout::Entries{
                                  {-0x1000, 0x1000, 0}, {0x3000, 0x0000, 1}, {0x5000, 0x4000, 0}}};
        check(layout, 0, ResultInvalidIndirectEntryOffset);
    }
}

// Records the largest single read asked of the file it wraps.
class LargestReadFile final : public OffsetVfsFile {
public:
    explicit LargestReadFile(VirtualFile wrapped) : OffsetVfsFile(wrapped, wrapped->GetSize()) {}

    std::size_t Read(u8* data, std::size_t length, std::size_t at) const override {
        largest = (std::max)(largest, length);
        furthest = (std::max)(furthest, at + length);
        return OffsetVfsFile::Read(data, length, at);
    }

    mutable std::size_t largest{};
    mutable std::size_t furthest{};
};

TEST_CASE("A RomFS over an indirect storage whose tables claim more than it holds is refused "
          "without reading the claim",
          "[core][file_sys]") {
    // The section claims 1 TiB. Its first 0x1000 bytes are patch data holding a RomFS header whose
    // directory and file tables (256 MiB each) start in an entry that is refused. Before, every
    // refused read counted as complete, so the tables were read in doubling steps up to their
    // full size; now the first step stops at the refused entry and the RomFS is refused.
    constexpr s64 end = s64{1} << 40;
    constexpr u64 table_size = 0x10000000;
    std::vector<u8> patch(0x2000);
    const std::array<u64, 10> header{0x50,   0x1000, 0,      0x1000,     table_size,
                                     0x1000, 0,      0x1000, table_size, 0x200};
    for (size_t i = 0; i < header.size(); ++i) {
        Put(patch, i * sizeof(u64), header[i]);
    }
    const auto romfs = [&](VirtualFile base, VirtualFile patch_data,
                           const IndirectLayout::Entries& entries) {
        IndirectLayout layout{std::move(base), std::move(patch_data), entries, end};
        REQUIRE(layout.storage->GetSize() == static_cast<size_t>(end));
        auto file = std::make_shared<LargestReadFile>(layout.storage);
        CHECK(ExtractRomFS(file) == nullptr);
        CHECK(file->largest <= 0x10000);
    };
    SECTION("a patch entry past the end of the patch data") {
        romfs(MakeFile(Pattern(0x1000, 1)), MakeFile(patch),
              IndirectLayout::Entries{{0, 0, 1}, {0x1000, 0x1000, 1}});
    }
    SECTION("a storage index that does not exist") {
        romfs(MakeFile(Pattern(0x1000, 1)), MakeFile(patch),
              IndirectLayout::Entries{{0, 0, 1}, {0x1000, 0x1000, 2}});
    }
    SECTION("a base entry past the end of the base") {
        romfs(MakeFile(Pattern(0x1000, 1)), MakeFile(patch),
              IndirectLayout::Entries{{0, 0, 1}, {0x1000, 0x100000, 0}});
    }
}

TEST_CASE("A RomFS over an indirect storage without its base, whose tables claim gigabytes, is "
          "refused after 64 MiB",
          "[core][file_sys]") {
    // As above, over a missing base and with 4 GiB tables: the base entry holding the tables is
    // skipped, so up to 64 MiB of each read counts as read. Reading a table in doubling steps then
    // stops at the step after 64 MiB: no read asks for more than 128 MiB, and a table's buffer
    // never grows past 256 MiB.
    constexpr s64 end = s64{1} << 40;
    constexpr u64 table_offset = 0x1000;
    constexpr u64 table_size = u64{4} << 30;
    std::vector<u8> patch(0x1000);
    const std::array<u64, 10> header{0x50,       table_offset, 0, table_offset,
                                     table_size, table_offset, 0, table_offset,
                                     table_size, 0x200};
    for (size_t i = 0; i < header.size(); ++i) {
        Put(patch, i * sizeof(u64), header[i]);
    }
    IndirectLayout layout{MakeFile({}), MakeFile(patch),
                          IndirectLayout::Entries{{0, 0, 1}, {0x1000, 0, 0}}, end};
    auto file = std::make_shared<LargestReadFile>(layout.storage);
    CHECK(ExtractRomFS(file) == nullptr);
    CHECK(file->largest <= (size_t{128} << 20));
    CHECK(file->furthest - table_offset <= (size_t{256} << 20));
}

TEST_CASE("An indirect storage ends a short continuous read of base entries at its start",
          "[core][file_sys]") {
    // Base entries around a short patch fragment are read in one continuous read, and the fragment
    // over it afterwards. When that read comes back short, the bytes it did deliver may include
    // base bytes where the fragment belongs, so none of them count.
    const auto patch = Pattern(0x800, 2);
    IndirectLayout layout{
        MakeClaimedFill(0x1000 + 0x3600, 'b'), MakeFile(patch),
        IndirectLayout::Entries{{0x0000, 0x1000, 0}, {0x3000, 0x0000, 1}, {0x3800, 0x4800, 0}}};
    std::vector<u8> buffer(IndirectLayout::End, 0xEE);
    CHECK(layout.storage->Read(buffer.data(), buffer.size(), 0) == 0);
    // A reader that ignores the count (a guest's IStorage::Read) still gets what it got before:
    // the base's bytes up to where they ran out, and the fragment's over them, not the base's.
    CHECK(std::all_of(buffer.begin(), buffer.begin() + 0x3000, [](u8 b) { return b == 'b'; }));
    CHECK(std::equal(patch.begin(), patch.end(), buffer.begin() + 0x3000));
    CHECK(std::all_of(buffer.begin() + 0x3800, buffer.end(), [](u8 b) { return b == 0xEE; }));
}

TEST_CASE("An indirect storage stops at the end of a short continuous read's span",
          "[core][file_sys]") {
    // As above, with a patch entry longer than a fragment after the base entries: the continuous
    // read ends where it starts. Its fragment is written, that entry is not.
    const auto patch = Pattern(0x2800, 2);
    const IndirectLayout::Entries entries{
        {0x0000, 0x1000, 0}, {0x3000, 0x0000, 1}, {0x3800, 0x4800, 0}, {0x6000, 0x0800, 1}};
    {
        const auto base = Pattern(0x10000, 1);
        IndirectLayout layout{MakeFile(base), MakeFile(patch), entries};
        std::vector<u8> buffer(IndirectLayout::End, 0xEE);
        REQUIRE(layout.storage->Read(buffer.data(), buffer.size(), 0) == buffer.size());
        CHECK(std::equal(patch.begin() + 0x800, patch.end(), buffer.begin() + 0x6000));
    }
    IndirectLayout layout{MakeClaimedFill(0x1000 + 0x3600, 'b'), MakeFile(patch), entries};
    std::vector<u8> buffer(IndirectLayout::End, 0xEE);
    CHECK(layout.storage->Read(buffer.data(), buffer.size(), 0) == 0);
    CHECK(std::all_of(buffer.begin(), buffer.begin() + 0x3000, [](u8 b) { return b == 'b'; }));
    CHECK(std::equal(patch.begin(), patch.begin() + 0x800, buffer.begin() + 0x3000));
    CHECK(std::all_of(buffer.begin() + 0x3800, buffer.end(), [](u8 b) { return b == 0xEE; }));
}

TEST_CASE("An indirect storage writes every fragment of a short continuous read's span",
          "[core][file_sys]") {
    // Two fragments inside one continuous read whose base runs out: the first fragment's data
    // runs out too, the second is whole. Both are written over the span as before, and the count
    // ends where the span starts.
    const auto patch = Pattern(0x600, 2);
    const IndirectLayout::Entries entries{{0x0000, 0x1000, 0}, {0x3000, 0x0400, 1},
                                          {0x3800, 0x4800, 0}, {0x5000, 0x0000, 1},
                                          {0x5400, 0x6400, 0}};
    // The patch data claims 1 GiB, so the first fragment passes the range check and reads short.
    IndirectLayout layout{MakeClaimedFill(0x1000 + 0x3600, 'b'),
                          std::make_shared<OffsetVfsFile>(MakeFile(patch), size_t{1} << 30, 0),
                          entries};
    std::vector<u8> buffer(IndirectLayout::End, 0xEE);
    CHECK(layout.storage->Read(buffer.data(), buffer.size(), 0) == 0);
    CHECK(std::all_of(buffer.begin(), buffer.begin() + 0x3000, [](u8 b) { return b == 'b'; }));
    // The first fragment's 0x200 bytes that are there, then the base's up to where it ran out.
    CHECK(std::equal(patch.begin() + 0x400, patch.end(), buffer.begin() + 0x3000));
    CHECK(std::all_of(buffer.begin() + 0x3200, buffer.begin() + 0x3600,
                      [](u8 b) { return b == 'b'; }));
    // The whole second fragment.
    CHECK(std::equal(patch.begin(), patch.begin() + 0x400, buffer.begin() + 0x5000));
}

TEST_CASE("An indirect storage without its base refuses a base entry at a negative offset",
          "[core][file_sys]") {
    // A negative physical offset is a bad entry, not a base range that is missing: the read ends
    // where that entry starts, as for any refused entry.
    const auto patch = Pattern(0x1000, 2);
    SECTION("read on its own") {
        IndirectLayout layout{MakeFile({}), MakeFile(patch),
                              IndirectLayout::Entries{{0x0000, 0x0000, 1}, {0x1000, -0x1000, 0}}};
        std::vector<u8> buffer(IndirectLayout::End, 0xEE);
        CHECK(layout.storage->Read(buffer.data(), buffer.size(), 0) == 0x1000);
        CHECK(std::equal(patch.begin(), patch.end(), buffer.begin()));
    }
    SECTION("read together with another base entry around a short fragment") {
        IndirectLayout layout{
            MakeFile({}), MakeFile(patch),
            IndirectLayout::Entries{{0x0000, -0x1000, 0}, {0x3000, 0x0000, 1}, {0x3800, 0x2800, 0}}};
        std::vector<u8> buffer(IndirectLayout::End, 0xEE);
        CHECK(layout.storage->Read(buffer.data(), buffer.size(), 0) == 0);
    }
}

TEST_CASE("An indirect storage without its base skips base entries read together",
          "[core][file_sys]") {
    // Base entries around a short patch fragment, over a missing base: the continuous read of the
    // base entries is skipped, the fragment is read, the count is in full, and the missing base is
    // reported once.
    const auto patch = Pattern(0x800, 2);
    IndirectLayout layout{
        MakeFile({}), MakeFile(patch),
        IndirectLayout::Entries{{0x0000, 0x1000, 0}, {0x3000, 0x0000, 1}, {0x3800, 0x4800, 0}}};
    Tests::InitializeTestLog();
    Common::Log::SetRingCapacity(256);
    SCOPE_EXIT {
        Common::Log::SetRingCapacity(0);
    };
    std::vector<u8> buffer(IndirectLayout::End, 0xEE);
    CHECK(layout.storage->Read(buffer.data(), buffer.size(), 0) == buffer.size());
    CHECK(std::equal(patch.begin(), patch.end(), buffer.begin() + 0x3000));
    CHECK(std::all_of(buffer.begin(), buffer.begin() + 0x3000, [](u8 b) { return b == 0xEE; }));
    CHECK(std::all_of(buffer.begin() + 0x3800, buffer.end(), [](u8 b) { return b == 0xEE; }));
    size_t reports = 0;
    for (const auto& line : Common::Log::ReadRing(0)) {
        if (line.text.find("base storage that is not present") != std::string::npos) {
            ++reports;
        }
    }
    CHECK(reports == 1);
}

TEST_CASE("An indirect storage without its base skips base entries read together up to the "
          "largest offset",
          "[core][file_sys]") {
    // As above, with base entries whose physical offsets end past the largest: their span is taken
    // one entry at a time, and none is read from the base. The third entry starts below the
    // largest offset and ends past it, so the fourth continues nothing.
    constexpr s64 Largest = std::numeric_limits<s64>::max();
    const auto patch = Pattern(0x800, 2);
    IndirectLayout layout{MakeFile({}), MakeFile(patch),
                          IndirectLayout::Entries{{0x0000, Largest - 0x3C00, 0},
                                                  {0x3000, 0x0000, 1},
                                                  {0x3800, Largest - 0x400, 0},
                                                  {0x4000, 0x0000, 0}}};
    std::vector<u8> buffer(IndirectLayout::End, 0xEE);
    CHECK(layout.storage->Read(buffer.data(), buffer.size(), 0) == buffer.size());
    CHECK(std::equal(patch.begin(), patch.end(), buffer.begin() + 0x3000));
    CHECK(std::all_of(buffer.begin(), buffer.begin() + 0x3000, [](u8 b) { return b == 0xEE; }));
    CHECK(std::all_of(buffer.begin() + 0x3800, buffer.end(), [](u8 b) { return b == 0xEE; }));
}

TEST_CASE("An indirect storage refuses an entry read up to the largest offset",
          "[core][file_sys]") {
    // A table that ends at the largest offset, one patch entry starting at the end of its data,
    // read at its last bytes: the entry's end is past what the patch holds.
    constexpr s64 Largest = std::numeric_limits<s64>::max();
    IndirectLayout layout{MakeFile(Pattern(0x1000, 1)), MakeFile(Pattern(0x800, 2)),
                          IndirectLayout::Entries{{0x0000, 0x800, 1}}, Largest};
    CHECK(layout.storage->Refusal(Largest - 0x10, 0x10) == ResultIndirectStorageCorrupted);
}

TEST_CASE("An indirect storage without its base counts up to 64 MiB of it in one read",
          "[core][file_sys]") {
    // A section claiming 1 TiB, its first 0x1000 bytes patch data and the rest base entries over a
    // missing base. A read of up to 64 MiB of the base is what it was: counted in full, left
    // unwritten, reported once. A longer read stops at 64 MiB.
    constexpr s64 end = s64{1} << 40;
    constexpr size_t allowance = size_t{64} << 20;
    IndirectLayout layout{MakeFile({}), MakeFile(Pattern(0x1000, 2)),
                          IndirectLayout::Entries{{0, 0, 1}, {0x1000, 0, 0}}, end};
    Tests::InitializeTestLog();
    Common::Log::SetRingCapacity(256);
    SCOPE_EXIT {
        Common::Log::SetRingCapacity(0);
    };
    std::vector<u8> buffer(allowance + 0x1000, 0xEE);
    CHECK(layout.storage->Read(buffer.data(), 0x10000, 0x1000) == 0x10000);
    CHECK(layout.storage->Read(buffer.data(), allowance, 0x1000) == allowance);
    CHECK(std::all_of(buffer.begin(), buffer.end(), [](u8 b) { return b == 0xEE; }));
    size_t reports = 0;
    for (const auto& line : Common::Log::ReadRing(0)) {
        if (line.text.find("base storage that is not present") != std::string::npos) {
            ++reports;
        }
    }
    CHECK(reports == 1);
    CHECK(layout.storage->Read(buffer.data(), allowance + 0x1000, 0x1000) == allowance);
    // From the patch data into the base: the patch's bytes, then the allowance.
    CHECK(layout.storage->Read(buffer.data(), allowance + 0x1000, 0) == allowance + 0x1000);
}

TEST_CASE("An indirect storage without its base stops at 64 MiB in base entries read together",
          "[core][file_sys]") {
    // Two 40 MiB base entries contiguous in the base around a short patch fragment: they are read
    // together, as one read of the whole span from a base that claims it shows. Over a missing
    // base the walk takes the entries one at a time: the first base entry is skipped, the fragment
    // is read, and the read stops 24 MiB into the second, at 64 MiB of skipped base.
    constexpr s64 side = s64{40} << 20;
    constexpr s64 end = side + 0x800 + side;
    const IndirectLayout::Entries entries{{0, 0, 0}, {side, 0, 1}, {side + 0x800, side + 0x800, 0}};
    const auto patch = Pattern(0x800, 2);
    {
        const auto base = std::make_shared<LargestReadFile>(MakeClaimedFill(0x1000, 1));
        IndirectLayout layout{base, MakeFile(patch), entries, end};
        std::vector<u8> whole(static_cast<size_t>(end));
        layout.storage->Read(whole.data(), whole.size(), 0);
        CHECK(base->largest == static_cast<size_t>(end));
    }
    IndirectLayout layout{MakeFile({}), MakeFile(patch), entries, end};
    Tests::InitializeTestLog();
    Common::Log::SetRingCapacity(256);
    SCOPE_EXIT {
        Common::Log::SetRingCapacity(0);
    };
    std::vector<u8> buffer(static_cast<size_t>(end), 0xEE);
    CHECK(layout.storage->Read(buffer.data(), buffer.size(), 0) == (size_t{64} << 20) + 0x800);
    CHECK(std::equal(patch.begin(), patch.end(), buffer.begin() + side));
    CHECK(std::all_of(buffer.begin(), buffer.begin() + side, [](u8 b) { return b == 0xEE; }));
    CHECK(std::all_of(buffer.begin() + side + 0x800, buffer.end(), [](u8 b) { return b == 0xEE; }));
    size_t reports = 0;
    for (const auto& line : Common::Log::ReadRing(0)) {
        if (line.text.find("base storage that is not present") != std::string::npos) {
            ++reports;
        }
    }
    CHECK(reports == 1);
}

TEST_CASE("An indirect storage without its base counts only base bytes against the 64 MiB",
          "[core][file_sys]") {
    // Base entries read together around a short patch fragment (60 MiB of base), a patch entry
    // too long to read across, then a base entry of 4 MiB less 0x400: 0x400 short of 64 MiB of
    // missing base in all. The fragment's bytes are patch data, read, not skipped base, so the
    // read is counted in full.
    constexpr s64 side = s64{30} << 20;
    constexpr s64 patch_at = side + 0x800 + side;
    constexpr s64 tail_at = patch_at + 0x4000;
    constexpr s64 end = tail_at + (s64{4} << 20) - 0x400;
    const IndirectLayout::Entries entries{{0, 0, 0},
                                          {side, 0, 1},
                                          {side + 0x800, side + 0x800, 0},
                                          {patch_at, 0x800, 1},
                                          {tail_at, s64{100} << 20, 0}};
    const auto patch = Pattern(0x4800, 2);
    IndirectLayout layout{MakeFile({}), MakeFile(patch), entries, end};
    std::vector<u8> buffer(static_cast<size_t>(end), 0xEE);
    CHECK(layout.storage->Read(buffer.data(), buffer.size(), 0) == buffer.size());
    CHECK(std::equal(patch.begin(), patch.begin() + 0x800, buffer.begin() + side));
    CHECK(std::equal(patch.begin() + 0x800, patch.end(), buffer.begin() + patch_at));
}

TEST_CASE("An indirect storage reads base entries read together up to the one its base cannot "
          "hold",
          "[core][file_sys]") {
    // Base entries contiguous in the base around a short patch fragment, over a base that holds
    // the first but ends inside the second: the read takes them one at a time and stops where
    // the second starts, after the first and the fragment.
    const IndirectLayout::Entries entries{
        {0x0000, 0x0000, 0}, {0x3000, 0x0000, 1}, {0x3800, 0x3800, 0}};
    const auto base = Pattern(0x6000, 1);
    const auto patch = Pattern(0x800, 2);
    IndirectLayout layout{MakeFile(base), MakeFile(patch), entries};
    std::vector<u8> buffer(IndirectLayout::End, 0xEE);
    CHECK(layout.storage->Read(buffer.data(), buffer.size(), 0) == 0x3800);
    CHECK(std::equal(base.begin(), base.begin() + 0x3000, buffer.begin()));
    CHECK(std::equal(patch.begin(), patch.end(), buffer.begin() + 0x3000));
    CHECK(std::all_of(buffer.begin() + 0x3800, buffer.end(), [](u8 b) { return b == 0xEE; }));
    CHECK(layout.storage->Refusal(0, IndirectLayout::End) == ResultIndirectStorageCorrupted);
}

PlaintextNca MakeIntegrityNca() {
    PlaintextNca nca;
    nca.fs.hash_type = NcaFsHeader::HashType::HierarchicalIntegrityHash;
    auto& levels = nca.fs.hash_data.integrity_meta_info.level_hash_info;
    levels.max_layers = 7;
    for (size_t i = 0; i < levels.info.size(); ++i) {
        levels.info[i].offset = static_cast<s64>(i) * 0x200;
        levels.info[i].size = 0x200;
        levels.info[i].block_order = 9;
    }
    return nca;
}

TEST_CASE("NCA with a valid integrity section opens", "[core][file_sys]") {
    REQUIRE(MakeIntegrityNca().Open() == ResultSuccess);
}

TEST_CASE("NCA rejects an integrity block order a shift cannot hold", "[core][file_sys]") {
    auto nca = MakeIntegrityNca();
    nca.fs.hash_data.integrity_meta_info.level_hash_info.info[2].block_order = 200;
    REQUIRE(nca.Open() == ResultInvalidNcaHierarchicalIntegrityVerificationLayerCount);
}

TEST_CASE("NCA rejects an integrity tree with fewer than three layers", "[core][file_sys]") {
    auto nca = MakeIntegrityNca();
    nca.fs.hash_data.integrity_meta_info.level_hash_info.max_layers = 2;
    REQUIRE(nca.Open() == ResultInvalidNcaHierarchicalIntegrityVerificationLayerCount);
}

TEST_CASE("NCA rejects a layer count outside the hash target table", "[core][file_sys]") {
    auto nca = MakeIntegrityNca();
    nca.fs.encryption_type = NcaFsHeader::EncryptionType::AesCtrSkipLayerHash;
    nca.fs.hash_data.integrity_meta_info.level_hash_info.max_layers = 0;
    REQUIRE(nca.Open() == ResultInvalidNcaFsHeader);
}

TEST_CASE("NCA rejects a negative indirect table size", "[core][file_sys]") {
    auto nca = MakeSha256Nca();
    nca.fs.patch_info.indirect_offset = 0x200;
    nca.fs.patch_info.indirect_size = -0x100;
    REQUIRE(nca.Open() == ResultNcaBaseStorageOutOfRangeE);
}

TEST_CASE("NCA rejects an indirect table larger than the file behind a sparse layer",
          "[core][file_sys]") {
    auto nca = MakeSha256Nca();
    nca.header.fs_info[0].end_sector = 0xFFFFFF06;
    nca.fs.sparse_info.generation = 1;
    BucketTree::Header sparse_header;
    sparse_header.Format(0);
    std::memcpy(nca.fs.sparse_info.bucket.header.data(), &sparse_header, sizeof(sparse_header));
    nca.fs.patch_info.indirect_offset = 0;
    nca.fs.patch_info.indirect_size = s64{1} << 36;
    RequireOneRefusal(
        RefusalWarnings([&] { REQUIRE(nca.Open() == ResultNcaBaseStorageOutOfRangeE); }),
        "indirect table", u64{1} << 36);
}

// A 0x10000-byte section: 0x8000 bytes of patch data, then an indirect table mapping the virtual
// range [0, end) onto them.
PlaintextNca MakeIndirectNca(s64 end) {
    auto nca = MakeSha256Nca();
    nca.header.fs_info[0].end_sector = 6 + 0x10000 / 0x200;
    nca.section.resize(0x10000);
    const BucketTree::NodeHeader node{0, 1, end};
    Put(nca.section, 0x8000, node);
    Put(nca.section, 0x8000 + sizeof(node), s64{0});
    Put(nca.section, 0xC000, node);
    IndirectStorage::Entry entry{};
    entry.storage_index = 1;
    Put(nca.section, 0xC000 + sizeof(node), entry);
    BucketTree::Header header;
    header.Format(1);
    nca.fs.patch_info.indirect_offset = 0x8000;
    nca.fs.patch_info.indirect_size = 0x8000;
    std::memcpy(nca.fs.patch_info.indirect_header.data(), &header, sizeof(header));
    return nca;
}

TEST_CASE("NCA with a valid indirect table opens", "[core][file_sys]") {
    const auto warnings =
        RefusalWarnings([] { REQUIRE(MakeIndirectNca(0x8000).Open() == ResultSuccess); });
    CHECK(warnings.empty());
}

TEST_CASE("NCA with a valid indirect table opens in a container that claims more than it holds",
          "[core][file_sys]") {
    const auto warnings = RefusalWarnings(
        [] { REQUIRE(MakeIndirectNca(0x8000).Open(size_t{1} << 41) == ResultSuccess); });
    CHECK(warnings.empty());
}

TEST_CASE("NCA that follows filler in a concatenation opens its indirect table through a range, "
          "and still rejects one it does not hold",
          "[core][file_sys]") {
    const auto behind_filler = [](const PlaintextNca& nca, size_t claimed_size,
                                  ReadCounter& reads) {
        auto bytes = nca.Bytes();
        const size_t size = bytes.size();
        const auto concat = ConcatenatedVfsFile::MakeConcatenatedFile(
            "led", std::vector<VirtualFile>{std::make_shared<StaticVfsFile>(u8{0}, 0x20000),
                                            MakeFile(std::move(bytes))});
        return PlaintextNca::OpenFile(std::make_shared<CountingFile>(
            std::make_shared<OffsetVfsFile>(concat, std::max(claimed_size, size), 0x20000), reads));
    };
    ReadCounter valid_reads;
    REQUIRE(behind_filler(MakeIndirectNca(0x8000), 0, valid_reads) == ResultSuccess);

    auto nca = MakeIndirectNca(0x8000);
    nca.header.fs_info[0].end_sector = 0xFFFFFF06;
    nca.fs.patch_info.indirect_size = s64{1} << 40;
    ReadCounter reads;
    const auto lines = RefusalWarnings([&] {
        REQUIRE(behind_filler(nca, size_t{1} << 41, reads) == ResultNcaBaseStorageOutOfRangeE);
    });
    RequireOneRefusal(lines, "indirect table", u64{1} << 40);
    // A range of a concatenation has no directory: the line names it, with no made-up "/".
    CHECK(lines[0].find("table of led:") != std::string::npos);
    RequireFewReads(reads);
}

TEST_CASE("NCA rejects an indirect table its container claims but does not hold, without "
          "allocating it",
          "[core][file_sys]") {
    auto nca = MakeIndirectNca(0x8000);
    nca.header.fs_info[0].end_sector = 0xFFFFFF06;
    nca.fs.patch_info.indirect_size = s64{1} << 40;
    ReadCounter reads;
    RequireOneRefusal(RefusalWarnings([&] {
                          REQUIRE(nca.Open(size_t{1} << 41, &reads) ==
                                  ResultNcaBaseStorageOutOfRangeE);
                      }),
                      "indirect table", u64{1} << 40);
    RequireFewReads(reads);
}

TEST_CASE("NCA rejects an indirect table its container claims but does not hold behind AES-XTS",
          "[core][file_sys]") {
    auto nca = MakeIndirectNca(0x8000);
    nca.fs.encryption_type = NcaFsHeader::EncryptionType::AesXts;
    nca.header.fs_info[0].end_sector = 0xFFFFFF06;
    nca.fs.patch_info.indirect_size = s64{1} << 40;
    ReadCounter reads;
    RequireOneRefusal(RefusalWarnings([&] {
                          REQUIRE(nca.Open(size_t{1} << 41, &reads) ==
                                  ResultNcaBaseStorageOutOfRangeE);
                      }),
                      "indirect table", u64{1} << 40);
    RequireFewReads(reads);
}

// MakeIndirectNca's section with an AES-CTR-EX table after its indirect table, mapping the data
// before it as not encrypted. The section is not encrypted, so neither is the table.
PlaintextNca MakeAesCtrExNca() {
    auto nca = MakeIndirectNca(0x8000);
    nca.header.fs_info[0].end_sector = 6 + 0x18000 / 0x200;
    nca.section.resize(0x18000);
    const BucketTree::NodeHeader node{0, 1, 0x10000};
    Put(nca.section, 0x10000, node);
    Put(nca.section, 0x10000 + sizeof(node), s64{0});
    Put(nca.section, 0x14000, node);
    AesCtrCounterExtendedStorage::Entry entry{};
    entry.encryption_value = AesCtrCounterExtendedStorage::Entry::Encryption::NotEncrypted;
    Put(nca.section, 0x14000 + sizeof(node), entry);
    BucketTree::Header header;
    header.Format(1);
    nca.fs.patch_info.aes_ctr_ex_offset = 0x10000;
    nca.fs.patch_info.aes_ctr_ex_size = 0x8000;
    std::memcpy(nca.fs.patch_info.aes_ctr_ex_header.data(), &header, sizeof(header));
    return nca;
}

TEST_CASE("NCA with a valid AES-CTR-EX table opens in a container that claims more than it holds",
          "[core][file_sys]") {
    const auto nca = MakeAesCtrExNca();
    const auto warnings = RefusalWarnings([&] {
        REQUIRE(nca.Open() == ResultSuccess);
        REQUIRE(nca.Open(size_t{1} << 41) == ResultSuccess);
    });
    CHECK(warnings.empty());
}

TEST_CASE("NCA in a patch layout that a container claims but the file does not hold is rejected "
          "without allocating its tables",
          "[core][file_sys]") {
    // As in a patch NCA, the AES-CTR-EX table follows the indirect table, so a claim covering an
    // indirect table the file does not hold puts the AES-CTR-EX table past the file's end too.
    // That table is small enough to be read as before; it holds no valid node and the section is
    // rejected before the indirect table is reached.
    auto nca = MakeAesCtrExNca();
    nca.header.fs_info[0].end_sector = 0xFFFFFF06;
    nca.fs.patch_info.indirect_size = s64{1} << 40;
    nca.fs.patch_info.aes_ctr_ex_offset = 0x8000 + (s64{1} << 40);
    ReadCounter reads;
    REQUIRE(nca.Open(size_t{1} << 41, &reads) == ResultInvalidBucketTreeNodeEntryCount);
    RequireFewReads(reads);
}

TEST_CASE("NCA rejects an AES-CTR-EX table its container claims but does not hold, without "
          "allocating it",
          "[core][file_sys]") {
    auto nca = MakeAesCtrExNca();
    nca.header.fs_info[0].end_sector = 0xFFFFFF06;
    nca.fs.patch_info.aes_ctr_ex_size = s64{1} << 40;
    ReadCounter reads;
    const auto lines = RefusalWarnings(
        [&] { REQUIRE(nca.Open(size_t{1} << 41, &reads) == ResultNcaBaseStorageOutOfRangeB); });
    RequireOneRefusal(lines, "AES-CTR-EX table", u64{1} << 40);
    CHECK(lines[0].find("rounded up to the block size") != std::string::npos);
    RequireFewReads(reads);
}

// A section behind a sparse layer whose one entry reads [0, 0x8000) as zeros. The sparse table
// lies 0x8000 into the section, encrypted with the NCA's AES-CTR key as the driver decrypts it.
PlaintextNca MakeSparseNca(s64 table_size = 0x8000, s64 virtual_size = 0x8000) {
    auto nca = MakeSha256Nca();
    nca.header.fs_info[0].end_sector = 6 + 0x10200 / 0x200;
    nca.section.resize(0x10200);
    const BucketTree::NodeHeader node{0, 1, virtual_size};
    Put(nca.section, 0x8000, node);
    Put(nca.section, 0x8000 + sizeof(node), s64{0});
    Put(nca.section, 0xC000, node);
    IndirectStorage::Entry entry{};
    entry.storage_index = 1;
    Put(nca.section, 0xC000 + sizeof(node), entry);
    BucketTree::Header header;
    header.Format(1);
    auto& sparse = nca.fs.sparse_info;
    sparse.generation = 1;
    sparse.physical_offset = 0;
    sparse.bucket.offset = 0xC00 + 0x8000;
    sparse.bucket.size = table_size;
    std::memcpy(sparse.bucket.header.data(), &header, sizeof(header));

    auto reader = std::make_shared<NcaReader>();
    REQUIRE(reader->Initialize(MakeFile(nca.Bytes()), GetCryptoConfiguration(),
                               GetNcaCompressionConfiguration()) == ResultSuccess);
    std::array<u8, AesCtrStorage::IvSize> iv{};
    AesCtrStorage::MakeIv(iv.data(), iv.size(),
                          sparse.MakeAesCtrUpperIv(nca.fs.aes_ctr_upper_iv).value,
                          sparse.bucket.offset);
    const AesCtrStorage ctr{
        MakeFile(std::vector<u8>(nca.section.begin() + 0x8000, nca.section.end())),
        reader->GetDecryptionKey(NcaHeader::DecryptionKey_AesCtr), AesCtrStorage::KeySize,
        iv.data(), iv.size()};
    REQUIRE(ctr.Read(nca.section.data() + 0x8000, 0x8000, 0) == 0x8000);
    return nca;
}

TEST_CASE("NCA with a valid sparse table opens in a container that claims more than it holds",
          "[core][file_sys]") {
    const auto nca = MakeSparseNca();
    const auto warnings = RefusalWarnings([&] {
        REQUIRE(nca.Open() == ResultSuccess);
        REQUIRE(nca.Open(size_t{1} << 41) == ResultSuccess);
    });
    CHECK(warnings.empty());
}

TEST_CASE("NCA with a sparse table whose size ends inside a block opens", "[core][file_sys]") {
    for (const s64 size : {s64{0x8001}, s64{0x8005}, s64{0x800F}, s64{0x8105}}) {
        INFO("table size " << size);
        REQUIRE(MakeSparseNca(size).Open() == ResultSuccess);
    }
}

TEST_CASE("NCA rejects an indirect table over a sparse layer's zeros that the file does not "
          "hold, also inside a PFS0 entry that claims more",
          "[core][file_sys]") {
    // A small sparse table whose one entry reads a huge virtual range as zeros: a layer that
    // never reads short, so only a truthful body size bounds the indirect table over it.
    auto nca = MakeSparseNca(0x8000, s64{1} << 41);
    nca.fs.patch_info.indirect_offset = 0;
    nca.fs.patch_info.indirect_size = s64{1} << 40;
    RequireOneRefusal(
        RefusalWarnings([&] { REQUIRE(nca.Open() == ResultNcaBaseStorageOutOfRangeE); }),
        "indirect table", u64{1} << 40);

    // Inside a PFS0 the NCA's size is its entry's, here one claiming far more than the NCA:
    // the table is refused by what the file holds, before any of it is read.
    const auto name = "00000000000000000000000000000000.nca";
    auto bytes = MakePfs0WithFiles({{name, nca.Bytes()}});
    Put(bytes, 0x10 + 8, u64{1} << 41);
    const PartitionFilesystem pfs{MakeFile(std::move(bytes))};
    REQUIRE(pfs.GetStatus() == Loader::ResultStatus::Success);
    ReadCounter reads;
    const auto lines = RefusalWarnings([&] {
        REQUIRE(PlaintextNca::OpenFile(std::make_shared<CountingFile>(pfs.GetFile(name), reads)) ==
                ResultNcaBaseStorageOutOfRangeE);
    });
    RequireOneRefusal(lines, "indirect table", u64{1} << 40);
    // An entry of a PFS0 has no directory: the line names the entry, with no made-up "/".
    CHECK(lines[0].find(fmt::format("table of {}:", name)) != std::string::npos);
    RequireFewReads(reads);
}

TEST_CASE("NCA rejects a sparse table its container claims but does not hold, without "
          "allocating it",
          "[core][file_sys]") {
    const auto nca = MakeSparseNca(s64{1} << 40);
    ReadCounter reads;
    RequireOneRefusal(RefusalWarnings([&] {
                          REQUIRE(nca.Open(size_t{1} << 41, &reads) ==
                                  ResultNcaBaseStorageOutOfRangeB);
                      }),
                      "sparse table", u64{1} << 40);
    RequireFewReads(reads);
}

TEST_CASE("Decrypting an NCA refuses a sparse table larger than its file holds",
          "[core][file_sys]") {
    std::string error;
    const auto valid = OpenDecryptedNca(MakeFile(MakeSparseNca(0x8000, 0x10200).Bytes()), error);
    INFO(error);
    REQUIRE(valid != nullptr);

    const auto nca = MakeSparseNca(s64{1} << 40);
    ReadCounter reads;
    error.clear();
    const auto claimed = std::make_shared<OffsetVfsFile>(MakeFile(nca.Bytes()), size_t{1} << 41, 0);
    RequireOneRefusal(RefusalWarnings([&] {
                          REQUIRE(OpenDecryptedNca(std::make_shared<CountingFile>(claimed, reads),
                                                   error) == nullptr);
                      }),
                      "sparse table", u64{1} << 40);
    UNSCOPED_INFO(error);
    REQUIRE(error.find("sparse data is out of range") != std::string::npos);
    RequireFewReads(reads);
}

TEST_CASE("Decrypting an NCA refuses an AES-CTR-EX table larger than its file holds",
          "[core][file_sys]") {
    auto nca = MakeAesCtrExNca();
    nca.fs.encryption_type = NcaFsHeader::EncryptionType::AesCtrEx;
    nca.header.fs_info[0].end_sector = 0xFFFFFF06;
    nca.fs.patch_info.aes_ctr_ex_size = s64{1} << 40;
    ReadCounter reads;
    std::string error;
    const auto claimed = std::make_shared<OffsetVfsFile>(MakeFile(nca.Bytes()), size_t{1} << 41, 0);
    RequireOneRefusal(RefusalWarnings([&] {
                          REQUIRE(OpenDecryptedNca(std::make_shared<CountingFile>(claimed, reads),
                                                   error) == nullptr);
                      }),
                      "AES-CTR-EX table", u64{1} << 40);
    UNSCOPED_INFO(error);
    REQUIRE(error.find("AES-CTR-EX table out of range") != std::string::npos);
    RequireFewReads(reads);
}

TEST_CASE("Decrypting an NCA refuses an AES-CTR-EX table in a sparse section larger than its file "
          "holds",
          "[core][file_sys]") {
    // A sparse section's size is virtual and its zeros never read short, so only the NCA's file
    // bounds an AES-CTR-EX table in it.
    constexpr s64 SectionSize = s64{0xFFFFFF00} * 0x200;
    auto nca = MakeSparseNca(0x8000, SectionSize);
    nca.header.fs_info[0].end_sector = 0xFFFFFF06;
    nca.fs.encryption_type = NcaFsHeader::EncryptionType::AesCtrEx;
    BucketTree::Header header;
    header.Format(1);
    nca.fs.patch_info.aes_ctr_ex_offset = 0x10000;
    nca.fs.patch_info.aes_ctr_ex_size = s64{1} << 40;
    std::memcpy(nca.fs.patch_info.aes_ctr_ex_header.data(), &header, sizeof(header));
    ReadCounter reads;
    std::string error;
    RequireOneRefusal(
        RefusalWarnings([&] {
            REQUIRE(OpenDecryptedNca(std::make_shared<CountingFile>(MakeFile(nca.Bytes()), reads),
                                     error) == nullptr);
        }),
        "AES-CTR-EX table", u64{1} << 40);
    UNSCOPED_INFO(error);
    REQUIRE(error.find("AES-CTR-EX table out of range") != std::string::npos);
    RequireFewReads(reads);
}

TEST_CASE("Decrypting an NCA refuses an AES-CTR-EX table of a negative size", "[core][file_sys]") {
    auto nca = MakeAesCtrExNca();
    nca.fs.encryption_type = NcaFsHeader::EncryptionType::AesCtrEx;
    nca.fs.patch_info.aes_ctr_ex_size = -0x200;
    std::string error;
    const auto warnings = RefusalWarnings(
        [&] { REQUIRE(OpenDecryptedNca(MakeFile(nca.Bytes()), error) == nullptr); });
    CHECK(warnings.empty());
    UNSCOPED_INFO(error);
    REQUIRE(error.find("invalid AES-CTR-EX table") != std::string::npos);
}

TEST_CASE("Decrypting an NCA refuses an AES-CTR-EX table whose aligned size wraps",
          "[core][file_sys]") {
    auto nca = MakeAesCtrExNca();
    nca.fs.encryption_type = NcaFsHeader::EncryptionType::AesCtrEx;
    nca.fs.patch_info.aes_ctr_ex_size = std::numeric_limits<s64>::max();
    std::string error;
    const auto warnings = RefusalWarnings(
        [&] { REQUIRE(OpenDecryptedNca(MakeFile(nca.Bytes()), error) == nullptr); });
    CHECK(warnings.empty());
    UNSCOPED_INFO(error);
    REQUIRE(error.find("AES-CTR-EX table out of range") != std::string::npos);
}

TEST_CASE("Decrypting an NCA refuses a sparse section of an NCA claimed larger than s64",
          "[core][file_sys]") {
    const auto nca = MakeSparseNca();
    const auto claimed = std::make_shared<OffsetVfsFile>(MakeFile(nca.Bytes()), size_t{1} << 63, 0);
    std::string error;
    const auto warnings =
        RefusalWarnings([&] { REQUIRE(OpenDecryptedNca(claimed, error) == nullptr); });
    CHECK(warnings.empty());
    UNSCOPED_INFO(error);
    REQUIRE(error.find("sparse data is out of range") != std::string::npos);
}

TEST_CASE("NCA decrypted from a range that claims too much refuses an indirect table it does not "
          "hold",
          "[core][file_sys]") {
    // The decrypted NCA is a concatenation of the header and ranges of the claimed file: what it
    // holds is what those ranges hold, so the driver opening it refuses the indirect table.
    auto nca = MakeIndirectNca(0x8000);
    nca.header.fs_info[0].end_sector = 0xFFFFFF06;
    nca.fs.patch_info.indirect_size = s64{1} << 40;
    ReadCounter reads;
    const auto claimed = std::make_shared<OffsetVfsFile>(MakeFile(nca.Bytes()), size_t{1} << 41, 0);
    std::string error;
    const auto decrypted = OpenDecryptedNca(std::make_shared<CountingFile>(claimed, reads), error);
    INFO(error);
    REQUIRE(decrypted != nullptr);
    REQUIRE(decrypted->GetSize() > (size_t{1} << 40));
    RequireOneRefusal(RefusalWarnings([&] {
                          REQUIRE(PlaintextNca::OpenFile(decrypted) ==
                                  ResultNcaBaseStorageOutOfRangeE);
                      }),
                      "indirect table", u64{1} << 40);
    RequireFewReads(reads);
}

TEST_CASE("NCA truncated by a few bytes inside a container opens its sections",
          "[core][file_sys]") {
    const auto nca = MakeIndirectNca(0x8000);
    const auto name = "00000000000000000000000000000000.nca";
    auto bytes = MakePfs0WithFiles({{name, nca.Bytes()}});
    bytes.resize(bytes.size() - 0x10);
    const PartitionFilesystem pfs{MakeFile(std::move(bytes))};
    REQUIRE(pfs.GetStatus() == Loader::ResultStatus::Success);
    const auto entry = pfs.GetFile(name);
    REQUIRE(entry->GetSize() == nca.Bytes().size());
    REQUIRE(PlaintextNca::OpenFile(entry) == ResultSuccess);
}

TEST_CASE("NCA rejects a hash region larger than the file behind an indirect layer",
          "[core][file_sys]") {
    auto nca = MakeIndirectNca(s64{1} << 40);
    auto& sha = nca.fs.hash_data.hierarchical_sha256_data;
    sha.hash_layer_region[0].size = s64{1} << 36;
    sha.hash_layer_region[1].offset = s64{1} << 37;
    REQUIRE(nca.Open() == ResultNcaBaseStorageOutOfRangeC);
}

// A decrypted NCA with its ExeFS at the start and its logo partition 2 MiB in, as in a program
// NCA. Reaching the logo of a solid NCZ means decoding everything before it.
TEST_CASE("NCA opens a section only when it is used", "[core][file_sys]") {
    constexpr u32 LogoSector = 0x1006;
    std::vector<u8> bytes(0xC00);
    NcaHeader header{};
    header.magic = NcaHeader::MagicDecrypted;
    header.content_type = NcaHeader::ContentType::Program;
    header.sdk_addon_version = 0x000C0000;
    header.fs_info[0].start_sector = 6;
    header.fs_info[0].end_sector = 0x26;
    header.fs_info[1].start_sector = LogoSector;
    header.fs_info[1].end_sector = LogoSector + 0x20;
    std::memcpy(bytes.data(), &header, sizeof(header));
    NcaFsHeader fs{};
    fs.version = 2;
    fs.fs_type = NcaFsHeader::FsType::PartitionFs;
    fs.hash_type = NcaFsHeader::HashType::None;
    fs.encryption_type = NcaFsHeader::EncryptionType::None;
    std::memcpy(bytes.data() + sizeof(header), &fs, sizeof(fs));
    std::memcpy(bytes.data() + sizeof(header) + sizeof(fs), &fs, sizeof(fs));

    const auto exefs = MakePfs0WithFiles({{"main", std::vector<u8>(0x10)}, {"main.npdm", {}}});
    const auto logo =
        MakePfs0WithFiles({{"NintendoLogo.png", std::vector<u8>(0x10)}, {"StartupMovie.gif", {}}});
    bytes.resize(size_t{LogoSector + 0x20} * 0x200);
    std::copy(exefs.begin(), exefs.end(), bytes.begin() + 0xC00);
    std::copy(logo.begin(), logo.end(), bytes.begin() + size_t{LogoSector} * 0x200);

    class FarthestRead final : public VectorVfsFile {
    public:
        explicit FarthestRead(std::vector<u8> raw) : VectorVfsFile(std::move(raw), "test.nca") {}
        std::size_t Read(u8* out, std::size_t size, std::size_t offset) const override {
            farthest = std::max(farthest, offset + size);
            return VectorVfsFile::Read(out, size, offset);
        }
        mutable std::size_t farthest{};
    };
    const auto file = std::make_shared<FarthestRead>(std::move(bytes));
    const NCA nca{file};
    REQUIRE(nca.GetStatus() == Loader::ResultStatus::Success);
    REQUIRE(nca.GetExeFS() != nullptr);
    CHECK(file->farthest <= size_t{LogoSector} * 0x200);

    REQUIRE(nca.GetLogoPartition() != nullptr);
    CHECK(file->farthest > size_t{LogoSector} * 0x200);
    CHECK(nca.GetSubdirectories().size() == 2);
}

// A card image whose root HFS0 holds empty partitions with the given names.
std::vector<u8> MakeXci(const std::vector<std::string>& partitions) {
    std::vector<u8> partition;
    Put(partition, 0, Common::MakeMagic('H', 'F', 'S', '0'));
    Put(partition, 8, u32{0});

    std::string strtab;
    std::vector<u8> root;
    Put(root, 0, Common::MakeMagic('H', 'F', 'S', '0'));
    Put(root, 4, static_cast<u32>(partitions.size()));
    root.resize(0x10 + partitions.size() * 0x40);
    for (size_t i = 0; i < partitions.size(); ++i) {
        Put(root, 0x10 + i * 0x40, static_cast<u64>(i * partition.size()));
        Put(root, 0x10 + i * 0x40 + 8, static_cast<u64>(partition.size()));
        Put(root, 0x10 + i * 0x40 + 0x10, static_cast<u32>(strtab.size()));
        strtab += partitions[i];
        strtab += '\0';
    }
    Put(root, 8, static_cast<u32>(strtab.size()));
    root.insert(root.end(), strtab.begin(), strtab.end());
    for (size_t i = 0; i < partitions.size(); ++i) {
        root.insert(root.end(), partition.begin(), partition.end());
    }

    std::vector<u8> out(0x200);
    Put(out, 0x100, Common::MakeMagic('H', 'E', 'A', 'D'));
    Put(out, 0x130, u64{0x200});
    Put(out, 0x138, static_cast<u64>(root.size()));
    out.insert(out.end(), root.begin(), root.end());
    return out;
}

TEST_CASE("XCI with a secure partition parses", "[core][file_sys]") {
    XCI xci{MakeFile(MakeXci({"update", "normal", "secure"}))};
    REQUIRE(xci.GetStatus() == Loader::ResultStatus::Success);
}

TEST_CASE("XCI discovery skips unreadable normal-partition NCAs",
          "[core][file_sys][nca_discovery]") {
    if (Core::Crypto::KeyManager::Instance().HasKey(Core::Crypto::S256KeyType::Header)) {
        SKIP("A header key is installed");
    }
    Tests::InitializeTestLog();
    Common::Log::SetRingCapacity(256);
    SCOPE_EXIT { Common::Log::SetRingCapacity(0); };

    auto bytes = MakeXci({"normal", "secure"});
    const auto normal = MakePfs0WithFiles({{"unreadable.nca", std::vector<u8>(0xC00, 0xA5)}});
    constexpr size_t RootEntries = 0x210;
    constexpr size_t RootData = RootEntries + 2 * 0x40 + sizeof("normal\0secure");
    const size_t original_size = bytes.size() - RootData;
    bytes.resize(RootData);
    Put(bytes, RootEntries + 8, static_cast<u64>(normal.size()));
    Put(bytes, RootEntries + 0x40, static_cast<u64>(normal.size()));
    bytes.insert(bytes.end(), normal.begin(), normal.end());
    bytes.resize(bytes.size() + original_size / 2);
    Put(bytes, RootData + normal.size(), Common::MakeMagic('H', 'F', 'S', '0'));
    Put(bytes, 0x138, static_cast<u64>(bytes.size() - 0x200));

    const XCI xci{MakeFile(std::move(bytes))};
    CHECK(xci.GetStatus() == Loader::ResultStatus::Success);
    for (const auto& line : Common::Log::ReadRing(0)) {
        INFO(line.text);
        CHECK(line.text.find("m_body_storage != nullptr") == std::string::npos);
    }
}

TEST_CASE("XCI rejects a card without a secure partition", "[core][file_sys]") {
    XCI xci{MakeFile(MakeXci({"update", "normal"}))};
    REQUIRE(xci.GetStatus() == Loader::ResultStatus::ErrorXCIMissingPartition);
}

TEST_CASE("XCI rejects an HFS0 offset past the end of the image", "[core][file_sys]") {
    auto bytes = MakeXci({"update", "normal", "secure"});
    Put(bytes, 0x130, u64{0x10'0000});
    XCI xci{MakeFile(std::move(bytes))};
    REQUIRE(xci.GetStatus() == Loader::ResultStatus::ErrorBadXCIHeader);
}

TEST_CASE("Integrity storage zeroes only the requested bytes past the data",
          "[core][file_sys]") {
    IntegrityVerificationStorage storage;
    storage.Initialize(MakeFile(std::vector<u8>(0x20)), MakeFile(std::vector<u8>(100, 0x11)),
                       0x200, IntegrityVerificationStorage::HashSize, true);

    std::vector<u8> buffer(48, 0xAA);
    REQUIRE(storage.Read(buffer.data(), 32, 80) == 20);
    REQUIRE(buffer[19] == 0x11);
    REQUIRE(buffer[20] == 0);
    REQUIRE(buffer[31] == 0);
    REQUIRE(buffer[32] == 0xAA);
    REQUIRE(buffer[47] == 0xAA);

    REQUIRE(storage.Read(buffer.data(), 1, 0x1000) == 0);
}

VirtualFile MakeText(std::string_view text) {
    return MakeFile(std::vector<u8>(text.begin(), text.end()));
}

// Applies an IPSwitch text patch to `size` bytes of `fill`.
std::vector<u8> ApplyIPSwitch(const IPSwitchCompiler& compiler, size_t size, u8 fill = 0) {
    return compiler.Apply(MakeFile(std::vector<u8>(size, fill)))->ReadAllBytes();
}

TEST_CASE("IPSwitch applies a record after an offset shift", "[core][file_sys]") {
    const IPSwitchCompiler compiler{MakeText("@flag offset_shift 0x10\n@enabled\n00000000 AB\n")};
    const auto out = ApplyIPSwitch(compiler, 0x40);
    REQUIRE(out[0] == 0);
    REQUIRE(out[0x10] == 0xAB);
}

TEST_CASE("IPSwitch build ID line shorter than @nsobid- names no build ID", "[core][file_sys]") {
    const IPSwitchCompiler compiler{MakeText("@nso\n@enabled\n00000000 AB\n")};
    REQUIRE(compiler.GetBuildID() == std::array<u8, 0x20>{});
    REQUIRE(ApplyIPSwitch(compiler, 0x10)[0] == 0xAB);
}

TEST_CASE("IPSwitch offset shift without a value does not read the next lines",
          "[core][file_sys]") {
    // Parsing the value from the raw line used to skip the line break and read "0x20".
    const IPSwitchCompiler compiler{
        MakeText("@flag offset_shift\n\n0x20\n@enabled\n00000000 AB\n")};
    const auto out = ApplyIPSwitch(compiler, 0x40);
    REQUIRE(out[0] == 0xAB);
    REQUIRE(out[0x20] == 0);
}

TEST_CASE("IPSwitch hex value of one digit is an empty record", "[core][file_sys]") {
    // Found by fuzz_ips: "4" converts to no bytes, and parsing copied them with memcpy from an
    // empty vector, a null pointer (undefined behaviour, reported by UBSan only). This pins what
    // such a line does: an empty record at its offset, which writes nothing and replaces a record
    // read before it at the same offset.
    const IPSwitchCompiler compiler{
        MakeText("@enabled\n00000004 AB\n00000004 4\n0000000a 4\n00000008 CD\n")};
    // Over 0xFF, so a record that wrote zeros would show.
    const auto out = ApplyIPSwitch(compiler, 0x10, 0xFF);
    REQUIRE(out.size() == 0x10);
    CHECK(out[4] == 0xFF);
    CHECK(out[0xa] == 0xFF);
    CHECK(out[8] == 0xCD);
}

TEST_CASE("IPSwitch empty string replacement leaves the bytes alone", "[core][file_sys]") {
    // Found by fuzz_ips: applying a record with no bytes called memcpy with its null data()
    // (undefined behaviour, reported by UBSan only). The test documents what applying it does.
    const IPSwitchCompiler compiler{MakeText("@enabled\n00000008 ''\n0000000C CD\n")};
    const auto out = ApplyIPSwitch(compiler, 0x10, 0xFF);
    REQUIRE(out.size() == 0x10);
    CHECK(std::all_of(out.begin(), out.begin() + 0xC, [](u8 byte) { return byte == 0xFF; }));
    CHECK(out[0xC] == 0xCD);
    CHECK(std::all_of(out.begin() + 0xD, out.end(), [](u8 byte) { return byte == 0xFF; }));
}

TEST_CASE("IPSwitch empty record past the end of the file changes nothing", "[core][file_sys]") {
    // Out of range records are only logged; an empty one there must not reach the copy either.
    const IPSwitchCompiler compiler{MakeText("@enabled\n00000040 ''\n00000044 4\n00000000 CD\n")};
    const auto out = ApplyIPSwitch(compiler, 0x10, 0xFF);
    REQUIRE(out.size() == 0x10);
    CHECK(out[0] == 0xCD);
    CHECK(std::all_of(out.begin() + 1, out.end(), [](u8 byte) { return byte == 0xFF; }));
}


// A small NPDM with its ACID at 0x100 and its ACI0 at `aci_offset`.
VirtualFile MakeNpdm(u32 aci_offset, u64 program_id = 0, bool switch2 = false) {
    const u32 shift = switch2 ? 0x100 : 0;
    std::vector<u8> bytes(0x480 + shift);
    std::memcpy(bytes.data(), "META", 4);
    Put(bytes, 0x70, aci_offset);
    Put(bytes, 0x74, u32{0x40});
    Put(bytes, 0x78, u32{0x100});
    Put(bytes, 0x7C, u32{0x240} + shift);
    std::memcpy(bytes.data() + 0x300 + shift, "ACID", 4);
    Put(bytes, 0x320 + shift, u32{0x240} + shift); // file access control, ACID-relative
    Put(bytes, 0x324 + shift, u32{0x2C});
    std::memcpy(bytes.data() + 0x400 + shift, "ACI0", 4);
    Put(bytes, 0x410 + shift, program_id);
    Put(bytes, 0x420 + shift, u32{0x40}); // file access header, ACI0-relative
    Put(bytes, 0x424 + shift, u32{0x1C});
    Put(bytes, 0x430 + shift, u32{0x60}); // kernel capabilities, ACI0-relative
    Put(bytes, 0x434 + shift, u32{8});
    return MakeFile(std::move(bytes));
}

TEST_CASE("NPDM with an ACI0 block loads", "[core][file_sys]") {
    ProgramMetadata npdm;
    REQUIRE(npdm.Load(MakeNpdm(0x400)) == Loader::ResultStatus::Success);
}

TEST_CASE("NPDM rejects an ACI0 offset that does not point at an ACI0 block",
          "[core][file_sys]") {
    // Offsets 0 and 1 used to load, with the ACI0 fields read from the NPDM header.
    for (const u32 offset : {0u, 1u, 0x100u}) {
        ProgramMetadata npdm;
        CHECK(npdm.Load(MakeNpdm(offset)) == Loader::ResultStatus::ErrorBadACIHeader);
    }
}

TEST_CASE("Game list platform detection reuses the selected loader",
          "[core][loader][game_list_platform]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Edition = 0x0100ABCD00020000ULL;
    std::vector<std::pair<std::string, std::vector<u8>>> files;
    for (const u64 id : {Base, Edition}) {
        const bool switch2 = id == Edition;
        CNMTHeader header{};
        header.title_id = id;
        header.type = TitleType::Application;
        header.table_offset = sizeof(OptionalHeader);
        header.number_content_entries = 1;
        ContentRecord record{};
        record.nca_id.fill(switch2 ? 0x22 : 0x11);
        record.type = ContentRecordType::Program;
        const CNMT cnmt{header, {}, {record}, {}};
        files.emplace_back(std::to_string(id) + ".cnmt.nca",
                           MakeDiscoveryNca(id, NcaHeader::ContentType::Meta,
                                            MakePfs0WithFiles({{"title.cnmt", cnmt.Serialize()}})));
        const auto npdm = MakeNpdm(switch2 ? 0x500 : 0x400, id, switch2);
        files.emplace_back(
            std::string(32, switch2 ? '2' : '1') + ".nca",
            MakeDiscoveryNca(id, NcaHeader::ContentType::Program,
                             MakePfs0WithFiles({{"main", {0}}, {"main.npdm", npdm->ReadAllBytes()}})));
    }

    const auto package = MakePfs0WithFiles(files);
    auto card = MakeXci({"normal", "secure"});
    constexpr size_t SecureEntry = 0x210 + 0x40;
    Put(card, SecureEntry + 8, static_cast<u64>(package.size()));
    card.resize(card.size() - 0xC);
    card.insert(card.end(), package.begin(), package.end());
    Put(card, 0x138, static_cast<u64>(card.size() - 0x200));

    Core::System system{Service::Account::ProfileStorage::Scratch};
    system.SetContentProvider(std::make_unique<ContentProviderUnion>());
    const auto check_probe = [&system](VirtualFile file, u64 id) {
        ReadCounter reads;
        auto counted = std::make_shared<CountingFile>(std::move(file), reads);
        auto loader = Loader::GetLoader(system, counted, id);
        REQUIRE(loader != nullptr);
        u64 resolved = 0;
        REQUIRE(loader->ReadProgramId(resolved) == Loader::ResultStatus::Success);
        REQUIRE(resolved == id);

        reads = {};
        const auto reference = Core::FindSwitch2Program(counted, id, 0);
        const auto reference_bytes = reads.total;
        const auto expected = id == Edition ? std::optional{id} : std::nullopt;
        REQUIRE(reference == expected);
        reads = {};
        CHECK(loader->ReadSwitch2ProgramId(id) == expected);
        CHECK(reads.total < reference_bytes);
    };
    for (size_t i = 0; i < 2; ++i) {
        const u64 id = i == 0 ? Base : Edition;
        CAPTURE(id);
        check_probe(std::make_shared<VectorVfsFile>(package, "test.nsp"), id);
        check_probe(std::make_shared<VectorVfsFile>(card, "test.xci"), id);
        check_probe(std::make_shared<VectorVfsFile>(files[2 * i + 1].second, "test.nca"), id);
    }
}

// One title for a NAND install: a metadata NCA (named meta_digit x32) whose CNMT lists one NCA
// (named content_digit x32).
std::vector<std::pair<std::string, std::vector<u8>>> MakeInstallTitle(u64 id, TitleType type,
                                                                      u32 version, char meta_digit,
                                                                      char content_digit) {
    CNMTHeader header{};
    header.title_id = id;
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
    return {{std::string(32, meta_digit) + ".cnmt.nca",
             MakeDiscoveryNca(id, NcaHeader::ContentType::Meta,
                              MakePfs0WithFiles({{"title.cnmt", cnmt.Serialize()}}))},
            {std::string(32, content_digit) + ".nca",
             MakeDiscoveryNca(id, content_type, MakePfs0WithFiles({{"main", {0}}}))}};
}

// A card image whose secure partition is the given PFS0.
std::vector<u8> MakeCardWithSecure(const std::vector<u8>& package) {
    auto card = MakeXci({"normal", "secure"});
    constexpr size_t SecureEntry = 0x210 + 0x40;
    Put(card, SecureEntry + 8, static_cast<u64>(package.size()));
    card.resize(card.size() - 0xC);
    card.insert(card.end(), package.begin(), package.end());
    Put(card, 0x138, static_cast<u64>(card.size() - 0x200));
    return card;
}

// A registered cache over a new directory, removed with it.
struct InstallCache {
    std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        fmt::format("lichii-nand-install-{}",
                    std::chrono::steady_clock::now().time_since_epoch().count());
    RealVfsFilesystem vfs;
    RegisteredCache cache{vfs.CreateDirectory(path.string(), OpenMode::ReadWrite)};
    ~InstallCache() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

TEST_CASE("NAND install takes the update and DLC a container carries, not its base game",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 Dlc = Base + 0x1001;
    std::vector<std::pair<std::string, std::vector<u8>>> files;
    for (auto&& title : {MakeInstallTitle(Base, TitleType::Application, 0, 'a', '1'),
                         MakeInstallTitle(Update, TitleType::Update, 0x10000, 'b', '2'),
                         MakeInstallTitle(Dlc, TitleType::AOC, 0, 'c', '3')}) {
        files.insert(files.end(), title.begin(), title.end());
    }
    const auto package = MakePfs0WithFiles(files);
    const auto card = MakeCardWithSecure(package);

    std::string name;
    std::vector<u8> bytes;
    SECTION("NSP") {
        name = "game.nsp";
        bytes = package;
    }
    SECTION("XCI") {
        name = "game.xci";
        bytes = card;
    }
    SECTION("XCI-shaped XCZ") {
        name = "game.xcz";
        bytes = card;
    }
    SECTION("PFS0-shaped XCZ") {
        name = "game.xcz";
        bytes = package;
    }
    CAPTURE(name);

    InstallCache nand;
    const auto file = std::make_shared<VectorVfsFile>(std::move(bytes), name);
    REQUIRE(ContentManager::InstallContainer(nand.cache, file, &VfsRawCopy) ==
            ContentManager::InstallResult::Success);
    CHECK(nand.cache.HasEntry(Update, ContentRecordType::Meta));
    CHECK(nand.cache.HasEntry(Update, ContentRecordType::Program));
    CHECK(nand.cache.HasEntry(Dlc, ContentRecordType::Meta));
    CHECK(nand.cache.HasEntry(Dlc, ContentRecordType::Data));
    CHECK_FALSE(nand.cache.HasEntry(Base, ContentRecordType::Meta));
}

TEST_CASE("NAND install reports a container whose later title fails after others installed",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 Dlc = Base + 0x1001;
    auto files = MakeInstallTitle(Update, TitleType::Update, 0x10000, 'b', '2');
    // The DLC's CNMT lists a data NCA the container doesn't hold.
    files.push_back(MakeInstallTitle(Dlc, TitleType::AOC, 0, 'c', '3').front());

    InstallCache nand;
    const auto file = std::make_shared<VectorVfsFile>(MakePfs0WithFiles(files), "game.nsp");
    CHECK(ContentManager::InstallContainer(nand.cache, file, &VfsRawCopy) ==
          ContentManager::InstallResult::PartialFailure);
    CHECK(nand.cache.HasEntry(Update, ContentRecordType::Program));
}

TEST_CASE("NAND install of a card image with only its base game reports the base install",
          "[core][file_sys][nand_install]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    InstallCache nand;
    const auto file = std::make_shared<VectorVfsFile>(
        MakeCardWithSecure(
            MakePfs0WithFiles(MakeInstallTitle(Base, TitleType::Application, 0, 'a', '1'))),
        "game.xci");
    CHECK(ContentManager::InstallContainer(nand.cache, file, &VfsRawCopy) ==
          ContentManager::InstallResult::BaseInstallAttempted);
    CHECK_FALSE(nand.cache.HasEntry(Base, ContentRecordType::Meta));
}

TEST_CASE("Standalone non-bootable NCAs are not bootable game containers",
          "[core][file_sys]") {
    constexpr u64 Base = 0x0100ABCD00010000ULL;
    constexpr u64 SubProgram = Base + 1;
    constexpr u64 Switch2Edition = 0x0400F2C0115B6001ULL;
    constexpr u64 Update = Base | 0x800;
    constexpr u64 Dlc = Base + 0x1001;
    constexpr u64 SysModule = 0x0100000000000001ULL;
    constexpr u64 QLaunch = 0x0100000000001000ULL;
    constexpr u64 Switch2Home = 0x0400000000001000ULL;

    CHECK(FileSys::IsBaseApplicationTitleID(Base));
    CHECK(FileSys::IsBaseApplicationTitleID(SubProgram));
    CHECK(FileSys::IsBaseApplicationTitleID(Switch2Edition));
    CHECK_FALSE(FileSys::IsBaseApplicationTitleID(0));
    CHECK_FALSE(FileSys::IsBaseApplicationTitleID(Update));
    CHECK_FALSE(FileSys::IsBaseApplicationTitleID(Dlc));
    CHECK_FALSE(FileSys::IsBaseApplicationTitleID(SysModule));
    CHECK_FALSE(FileSys::IsBaseApplicationTitleID(QLaunch));
    CHECK_FALSE(FileSys::IsBaseApplicationTitleID(Switch2Home));

    const auto exefs = MakePfs0WithFiles({{"main", {0}}, {"main.npdm", {0}}});
    const auto non_exefs = MakePfs0WithFiles({{"readme.txt", {0}}});

    const auto make_named = [](std::vector<u8> bytes, std::string name) -> VirtualFile {
        return std::make_shared<VectorVfsFile>(std::move(bytes), std::move(name));
    };

    const auto make_bktr = [&](u64 title_id) {
        auto bytes = MakeDiscoveryNca(title_id, NcaHeader::ContentType::Program, exefs);
        NcaFsHeader fs{};
        std::memcpy(&fs, bytes.data() + sizeof(NcaHeader), sizeof(fs));
        fs.encryption_type = NcaFsHeader::EncryptionType::AesCtrEx;
        Put(bytes, sizeof(NcaHeader), fs);
        return make_named(std::move(bytes), "update_bktr.nca");
    };

    const auto base_nca =
        make_named(MakeDiscoveryNca(Base, NcaHeader::ContentType::Program, exefs), "base.nca");
    const auto exe_update_nca =
        make_named(MakeDiscoveryNca(Update, NcaHeader::ContentType::Program, exefs), "update.nca");
    const auto bktr_update_nca = make_bktr(Update);
    const auto dlc_nca =
        make_named(MakeDiscoveryNca(Dlc, NcaHeader::ContentType::PublicData, non_exefs), "dlc.nca");
    const auto data_nca =
        make_named(MakeDiscoveryNca(Dlc, NcaHeader::ContentType::Data, non_exefs), "data.nca");
    const auto control_nca = make_named(
        MakeDiscoveryNca(Base, NcaHeader::ContentType::Control, non_exefs), "control.nca");
    const auto meta_nca =
        make_named(MakeDiscoveryNca(Base, NcaHeader::ContentType::Meta, non_exefs), "meta.cnmt.nca");
    const auto manual_nca =
        make_named(MakeDiscoveryNca(Base, NcaHeader::ContentType::Manual, non_exefs), "manual.nca");
    const auto sysmodule_nca = make_named(
        MakeDiscoveryNca(SysModule, NcaHeader::ContentType::Program, exefs), "sysmodule.nca");
    const auto qlaunch_nca =
        make_named(MakeDiscoveryNca(QLaunch, NcaHeader::ContentType::Program, exefs), "qlaunch.nca");
    const auto no_exefs_nca =
        make_named(MakeDiscoveryNca(Base, NcaHeader::ContentType::Program, non_exefs), "noexefs.nca");
    const auto corrupt_nca = make_named(std::vector<u8>(0xC00, 0xA5), "corrupt.nca");

    CHECK(Loader::IsBootableGameContainer(base_nca, Loader::FileType::NCA));
    for (const auto& rejected : {exe_update_nca, bktr_update_nca, dlc_nca, data_nca, control_nca,
                                 meta_nca, manual_nca, sysmodule_nca, qlaunch_nca, no_exefs_nca,
                                 corrupt_nca}) {
        CAPTURE(rejected->GetName());
        CHECK_FALSE(Loader::IsBootableGameContainer(rejected, Loader::FileType::NCA));
        CHECK(Loader::GetContainerProgramStatus(rejected, Loader::FileType::NCA) ==
              Loader::ResultStatus::ErrorNCANotProgram);
    }

    // Null-file NCA getters must not crash.
    const NCA null_nca{nullptr};
    CHECK(null_nca.GetStatus() == Loader::ResultStatus::ErrorNullFile);
    CHECK(null_nca.GetTitleId() == 0);
    CHECK(null_nca.GetSDKVersion() == 0);
    CHECK(null_nca.GetKeyGeneration() == 0);
}

} // namespace
