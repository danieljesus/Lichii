// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <openssl/evp.h>

#include "core/core.h"
#include "core/file_sys/common_funcs.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/nup_container.h"
#include "core/file_sys/nup_convert.h"
#include "core/file_sys/nup_writer.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/loader/nup.h"

namespace {

namespace fs = std::filesystem;
using FileSys::NupContainer;

struct TempDir {
    fs::path path;

    TempDir() {
        static std::atomic<u64> sequence{};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        do {
            path = fs::temp_directory_path() /
                   ("nup-edition-test-" + std::to_string(stamp) + "-" +
                    std::to_string(sequence.fetch_add(1)));
        } while (!fs::create_directory(path));
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void Put(const fs::path& path, std::string_view value) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    REQUIRE(out.is_open());
    out.write(value.data(), static_cast<std::streamsize>(value.size()));
    out.close();
    REQUIRE_FALSE(out.fail());
}

std::string ReadAll(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.is_open());
    return {std::istreambuf_iterator<char>(in), {}};
}

std::string Read(const FileSys::VirtualFile& file) {
    if (file == nullptr) {
        return {};
    }
    std::string out(file->GetSize(), '\0');
    file->Read(reinterpret_cast<u8*>(out.data()), out.size(), 0);
    return out;
}

u64 Le(std::string_view bytes, std::size_t offset, std::size_t size) {
    REQUIRE(offset <= bytes.size());
    REQUIRE(size <= bytes.size() - offset);
    u64 value{};
    for (std::size_t i = 0; i < size; ++i) {
        value |= static_cast<u64>(static_cast<u8>(bytes[offset + i])) << (8 * i);
    }
    return value;
}

void SetLe(std::string& bytes, std::size_t offset, u64 value, std::size_t size) {
    REQUIRE(offset <= bytes.size());
    REQUIRE(size <= bytes.size() - offset);
    for (std::size_t i = 0; i < size; ++i) {
        bytes[offset + i] = static_cast<char>(value >> (8 * i));
    }
}

std::array<u8, 32> Sha256(std::string_view bytes) {
    std::array<u8, 32> hash{};
    unsigned int length{};
    REQUIRE(EVP_Digest(bytes.data(), bytes.size(), hash.data(), &length, EVP_sha256(),
                       nullptr) == 1);
    REQUIRE(length == hash.size());
    return hash;
}

// Enough of an NPDM for boot metadata: valid Switch 1 or Switch 2 ACID layout and ACI0.
std::string BootNpdm(u64 program_id, bool switch2) {
    const u32 shift = switch2 ? 0x100 : 0;
    std::string npdm(0x480 + shift, '\0');
    npdm.replace(0, 4, "META");
    SetLe(npdm, 0x70, 0x400 + shift, 4);
    SetLe(npdm, 0x74, 0x40, 4);
    SetLe(npdm, 0x78, 0x100, 4);
    SetLe(npdm, 0x7C, 0x240 + shift, 4);
    npdm.replace(0x300 + shift, 4, "ACID");
    SetLe(npdm, 0x320 + shift, 0x240 + shift, 4);
    SetLe(npdm, 0x324 + shift, 0x2C, 4);
    npdm.replace(0x400 + shift, 4, "ACI0");
    SetLe(npdm, 0x410 + shift, program_id, 8);
    SetLe(npdm, 0x420 + shift, 0x40, 4);
    SetLe(npdm, 0x424 + shift, 0x1C, 4);
    SetLe(npdm, 0x430 + shift, 0x60, 4);
    return npdm;
}

void WriteExeFS(const fs::path& dir, u64 program_id, bool switch2, char build) {
    std::string main(0x100, '\0');
    main.replace(0, 4, "NSO0");
    main[0x40] = build;
    Put(dir / "main", main);
    Put(dir / "main.npdm", BootNpdm(program_id, switch2));
}

std::string MakeNacp(u64 save_owner, std::string_view name, std::string_view publisher,
                     std::string_view version) {
    FileSys::NACP nacp;
    nacp.raw.save_data_owner_id = save_owner;
    const auto copy = [](auto& dst, std::string_view src) {
        const auto count = std::min(src.size(), dst.size() - 1);
        std::memcpy(dst.data(), src.data(), count);
        dst[count] = '\0';
    };
    copy(nacp.raw.language_entries.language_entries[0].application_name, name);
    copy(nacp.raw.language_entries.language_entries[0].developer_name, publisher);
    copy(nacp.raw.version_string, version);
    const auto bytes = nacp.GetRawBytes();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

FileSys::VirtualFile PackNup(const fs::path& root, const fs::path& archive) {
    REQUIRE(FileSys::Nup::PackDump(root, archive) == FileSys::Nup::PackResult::Success);
    const auto bytes = ReadAll(archive);
    return std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>(bytes.begin(), bytes.end()),
                                                    "fixture.nup");
}

template <typename Patch>
FileSys::VirtualFile PatchArchive(std::string nup, Patch&& patch) {
    const u64 toc = Le(nup, 0x08, 8);
    patch(nup, toc);
    const auto hash = Sha256(std::string_view{nup}.substr(toc, Le(nup, 0x10, 8)));
    std::copy(hash.begin(), hash.end(), nup.begin() + 0x18);
    return std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>(nup.begin(), nup.end()),
                                                    "fixture.nup");
}

FileSys::VirtualFile MakeSimpleNup(const fs::path& tmp_path, std::optional<u64> base_id,
                                   bool base_switch2, u64 update_executable_id,
                                   bool update_switch2, bool include_base_exefs = true) {
    const auto root = tmp_path / "Game";
    if (base_id) {
        if (include_base_exefs) {
            WriteExeFS(root / "base/exefs", *base_id, base_switch2, 'B');
        }
        Put(root / "base/romfs/base.bin", "base");
    }
    WriteExeFS(root / "updates/65536/exefs", update_executable_id, update_switch2, 'U');
    Put(root / "updates/65536/romfs/update.bin", "update");
    return PackNup(root, tmp_path / "Game.nup");
}

void CheckBoot(const FileSys::VirtualFile& file, u64 expected_program, char expected_build,
               std::optional<u64> expected_switch2) {
    NupContainer container{file};
    REQUIRE(container.GetStatus() == Loader::ResultStatus::Success);
    const auto selected = container.SelectProgram();
    REQUIRE(selected);
    CHECK(selected->program_id == expected_program);
    CHECK(Core::FindSwitch2Program(file, 0, 0) == expected_switch2);
    Loader::AppLoader_NUP loader{file};
    u64 program_id{};
    REQUIRE(loader.ReadProgramId(program_id) == Loader::ResultStatus::Success);
    CHECK(program_id == expected_program);
    CHECK(loader.ReadSwitch2ProgramId(program_id) == expected_switch2);
    Core::System system{Service::Account::ProfileStorage::Scratch};
    system.SetFilesystem(std::make_shared<FileSys::RealVfsFilesystem>());
    system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
    std::array<u8, 0x20> build_id{};
    REQUIRE(loader.ReadMainBuildId(system, build_id) == Loader::ResultStatus::Success);
    CHECK(build_id.front() == expected_build);
}

using Files = std::map<std::string, std::string>;

void ListFiles(const FileSys::VirtualDir& dir, const std::string& prefix, Files& out) {
    for (const auto& file : dir->GetFiles()) {
        out.emplace(prefix + file->GetName(), Read(file));
    }
    for (const auto& sub : dir->GetSubdirectories()) {
        ListFiles(sub, prefix + sub->GetName() + "/", out);
    }
}

// The files the booted program finds in its RomFS.
Files BootFiles(const FileSys::VirtualFile& file) {
    Loader::AppLoader_NUP loader{file};
    FileSys::VirtualFile romfs;
    REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
    const auto tree = FileSys::ExtractRomFS(romfs);
    REQUIRE(tree != nullptr);
    Files files;
    ListFiles(tree, "", files);
    return files;
}

void PutFiles(const fs::path& root, const Files& files) {
    for (const auto& [path, data] : files) {
        Put(root / path, data);
    }
}

FileSys::VirtualDir MemoryDir(const std::string& name, const Files& files) {
    std::vector<FileSys::VirtualFile> entries;
    for (const auto& [file_name, data] : files) {
        entries.push_back(std::make_shared<FileSys::VectorVfsFile>(
            std::vector<u8>(data.begin(), data.end()), file_name));
    }
    return std::make_shared<FileSys::VectorVfsDirectory>(
        std::move(entries), std::vector<FileSys::VirtualDir>{}, name);
}

void CheckRejected(const FileSys::VirtualFile& file) {
    NupContainer container{file};
    REQUIRE(container.GetStatus() == Loader::ResultStatus::Success);
    CHECK_FALSE(container.SelectProgram());
    CHECK_FALSE(Core::FindSwitch2Program(file, 0, 0));
    Loader::AppLoader_NUP loader{file};
    u64 program_id{};
    CHECK(loader.ReadProgramId(program_id) == Loader::ResultStatus::ErrorNotInitialized);
}

} // namespace

TEST_CASE("NUP boots same-slot Switch 2 Edition updates over Switch 1 bases",
          "[nup][boot-inputs][edition]") {
    struct Edition {
        std::string_view name;
        u64 switch1;
        u64 switch2;
        u64 update_package;
    };
    constexpr std::array<Edition, 3> editions{{
        {"Animal Crossing: New Horizons", 0x01006F8002326000ULL, 0x04006F8002326000ULL,
         0x04006F8002326800ULL},
        {"Pikmin 4", 0x0100B7C00933A000ULL, 0x0400B7C00933A000ULL, 0x0400B7C00933A800ULL},
        {"Pokémon Scarlet", 0x0100A3D008C5C000ULL, 0x0400A3D008C5C000ULL,
         0x0400A3D008C5C800ULL},
    }};

    for (const auto& edition : editions) {
        for (const bool patch_package_id : {false, true}) {
            INFO(edition.name << (patch_package_id ? " with update package ID" : ""));
            TempDir tmp;
            const auto root = tmp.path / "Game";
            WriteExeFS(root / "base/exefs", edition.switch1, false, 'B');
            Put(root / "base/romfs/base.bin", "base");
            Put(root / "base/control.nacp",
                MakeNacp(edition.switch1, "Synthetic Edition", "Synthetic publisher", "1.0.0"));
            Put(root / "base/icon_AmericanEnglish.dat", "base icon");
            WriteExeFS(root / "updates/65536/exefs", edition.switch2, true, 'U');
            Put(root / "updates/65536/romfs/update.bin", "update");
            Put(root / "updates/65536/control.nacp",
                MakeNacp(edition.switch1, "Synthetic Update", "Synthetic publisher", "3.0.3"));
            const auto addon_id = edition.switch1 + 0x1001;
            Put(root / "dlc" / fmt::format("{:016X}", addon_id) / "0/romfs/addon.bin",
                "addon data");
            const auto archive = tmp.path / "Game.nup";
            auto file = PackNup(root, archive);
            if (patch_package_id) {
                file = PatchArchive(ReadAll(archive), [&](std::string& bytes, u64 toc) {
                    SetLe(bytes, toc + 0x30 + 0x40, edition.update_package, 8);
                });
            }
            {
                NupContainer container{file};
                REQUIRE(container.GetStatus() == Loader::ResultStatus::Success);
                REQUIRE(container.GetPackages().size() == 3);
                CHECK(container.GetPackages()[0].title_id == edition.switch1);
                const auto selected = container.SelectProgram();
                REQUIRE(selected);
                CHECK(selected->program_id == edition.switch2);
                CHECK(selected->package_index == 1);
                CHECK(selected->embedded_program_path.empty());
            }
            CHECK(Core::FindSwitch2Program(file, 0, 0) == edition.switch2);
            Loader::AppLoader_NUP loader{file};
            u64 program_id{};
            REQUIRE(loader.ReadProgramId(program_id) == Loader::ResultStatus::Success);
            CHECK(program_id == edition.switch2);
            CHECK(loader.ReadSwitch2ProgramId(program_id) == edition.switch2);
            Core::System system{Service::Account::ProfileStorage::Scratch};
            system.SetFilesystem(std::make_shared<FileSys::RealVfsFilesystem>());
            system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
            std::array<u8, 0x20> build_id{};
            REQUIRE(loader.ReadMainBuildId(system, build_id) == Loader::ResultStatus::Success);
            CHECK(build_id.front() == 'U');
            std::string title;
            REQUIRE(loader.ReadTitle(title) == Loader::ResultStatus::Success);
            CHECK(title == "Synthetic Edition");
            std::vector<u8> icon;
            REQUIRE(loader.ReadIcon(icon) == Loader::ResultStatus::Success);
            CHECK(std::string(icon.begin(), icon.end()) == "base icon");
            FileSys::NACP control;
            REQUIRE(loader.ReadControlData(control) == Loader::ResultStatus::Success);
            CHECK(control.raw.save_data_owner_id == edition.switch1);
            std::string version;
            REQUIRE(loader.ReadDisplayVersion(version) == Loader::ResultStatus::Success);
            CHECK(version == "3.0.3");
            FileSys::VirtualFile romfs;
            REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
            const auto tree = FileSys::ExtractRomFS(romfs);
            REQUIRE(tree != nullptr);
            CHECK(tree->GetFile("base.bin") == nullptr);
            REQUIRE(tree->GetFile("update.bin") != nullptr);
            CHECK(Read(tree->GetFile("update.bin")) == "update");
            FileSys::ManualContentProvider provider;
            loader.RegisterContent(provider);
            const auto entries = provider.ListEntriesFilter(FileSys::TitleType::AOC,
                                                            FileSys::ContentRecordType::Data, {});
            REQUIRE(entries.size() == 1);
            CHECK(entries[0].title_id == addon_id);
        }
    }
}

TEST_CASE("NUP Switch 2 Edition matching accepts same-slot and program index 1",
          "[nup][boot-inputs][edition]") {
    constexpr u64 Switch1Base = 0x0100ABCD00010000ULL;
    constexpr u64 Switch2SameSlot = 0x0400ABCD00010000ULL;
    constexpr u64 Switch2Program1 = 0x0400ABCD00010001ULL;

    SECTION("same-slot Edition update") {
        TempDir tmp;
        CheckBoot(MakeSimpleNup(tmp.path, Switch1Base, false, Switch2SameSlot, true),
                  Switch2SameSlot, 'U', Switch2SameSlot);
    }
    SECTION("program index 1 Edition update") {
        TempDir tmp;
        CheckBoot(MakeSimpleNup(tmp.path, Switch1Base, false, Switch2Program1, true),
                  Switch2Program1, 'U', Switch2Program1);
    }
    SECTION("legacy Switch 1 update over a Switch 1 base") {
        TempDir tmp;
        CheckBoot(MakeSimpleNup(tmp.path, Switch1Base, false, Switch1Base, false), Switch1Base,
                  'U', std::nullopt);
    }
    SECTION("Switch 2 base with its own Switch 2 update") {
        TempDir tmp;
        CheckBoot(MakeSimpleNup(tmp.path, Switch2SameSlot, true, Switch2SameSlot, true),
                  Switch2SameSlot, 'U', Switch2SameSlot);
    }
    SECTION("legacy Switch 1 update does not replace a program index 1 Edition base") {
        TempDir tmp;
        CheckBoot(MakeSimpleNup(tmp.path, Switch2Program1, true, Switch1Base, false),
                  Switch2Program1, 'B', Switch2Program1);
    }
    SECTION("standalone Switch 2 update without a base package") {
        TempDir tmp;
        CheckBoot(MakeSimpleNup(tmp.path, std::nullopt, false, Switch2SameSlot, true),
                  Switch2SameSlot, 'U', Switch2SameSlot);
    }
    SECTION("base packed without an executable claims no program") {
        TempDir tmp;
        CheckBoot(MakeSimpleNup(tmp.path, Switch1Base, false, Switch2SameSlot, true, false),
                  Switch2SameSlot, 'U', Switch2SameSlot);
    }
}

TEST_CASE("NUP Switch 2 Edition matching rejects unrelated and invalid pairs",
          "[nup][boot-inputs][edition]") {
    constexpr u64 Switch1Base = 0x0100ABCD00010000ULL;
    constexpr u64 Switch2SameSlot = 0x0400ABCD00010000ULL;
    constexpr u64 Switch2Program1 = 0x0400ABCD00010001ULL;

    SECTION("another application") {
        TempDir tmp;
        CheckRejected(MakeSimpleNup(tmp.path, Switch1Base, false, 0x0400BEEF00010000ULL, true));
    }
    SECTION("same application at program index 2") {
        TempDir tmp;
        CheckRejected(MakeSimpleNup(tmp.path, Switch1Base, false, 0x0400ABCD00010002ULL, true));
    }
    SECTION("update package ID used as the executable ID") {
        TempDir tmp;
        CheckRejected(MakeSimpleNup(tmp.path, Switch1Base, false, 0x0400ABCD00010800ULL, true));
    }
    SECTION("base metadata identifies a subprogram") {
        TempDir tmp;
        CheckRejected(MakeSimpleNup(tmp.path, 0x0100ABCD00010001ULL, false, Switch2Program1, true));
    }
    SECTION("base metadata identifies an update package") {
        TempDir tmp;
        CheckRejected(MakeSimpleNup(tmp.path, 0x0100ABCD00010800ULL, false, 0x0400ABCD00010800ULL,
                                    true));
    }
    SECTION("base metadata identifies a system title") {
        TempDir tmp;
        CheckRejected(MakeSimpleNup(tmp.path, 0x0100000000000000ULL, false,
                                    0x0400000000000000ULL, true));
    }
    SECTION("Switch 2 base does not claim a different Switch 2 program index") {
        TempDir tmp;
        CheckRejected(MakeSimpleNup(tmp.path, Switch2SameSlot, true, Switch2Program1, true));
    }
}

TEST_CASE("A same-slot Switch 2 Edition update's RomFS replaces its Switch 1 base's",
          "[nup][boot-inputs][edition]") {
    constexpr u64 Switch1Base = 0x0100ABCD00010000ULL;
    constexpr u64 Switch2SameSlot = 0x0400ABCD00010000ULL;
    constexpr u64 Switch2Program1 = 0x0400ABCD00010001ULL;
    // An Unreal game: each platform's build has paks of its own, and the engine mounts every pak
    // it finds, a <project>- one over a pakchunk one.
    Files base_files{{"Game/Content/Paks/Game-Switch.pak", "switch 1 pak"},
                     {"Game/Content/Paks/global.utoc", "switch 1 toc"},
                     {"CommandLine.txt", "same"}};
    Files update_files{{"Game/Content/Paks/pakchunk0-Second.pak", "switch 2 pak"},
                       {"Game/Content/Paks/global.utoc", "switch 2 toc"},
                       {"CommandLine.txt", "same"}};
    Files layered = update_files;
    layered.insert(base_files.begin(), base_files.end());

    u64 base_id = Switch1Base;
    u64 update_id = Switch2SameSlot;
    bool update_has_romfs = true;
    Files expected = update_files;
    SECTION("the update's files only") {}
    SECTION("the update's files only when it shares none with the base") {
        update_files["CommandLine.txt"] = "switch 2";
        expected = update_files;
    }
    SECTION("the update's files only when it has fewer but repeats one") {
        update_files.erase("Game/Content/Paks/global.utoc");
        expected = update_files;
    }
    SECTION("an update converted without the files it shares is still layered") {
        update_files.erase("CommandLine.txt");
        base_files.emplace("Game/Content/shared.bin", "left out of the update");
        expected = update_files;
        expected.insert(base_files.begin(), base_files.end());
    }
    SECTION("the base's files when the update has none") {
        update_has_romfs = false;
        expected = base_files;
    }
    SECTION("a program index 1 Edition is still layered") {
        update_id = Switch2Program1;
        expected = layered;
    }
    SECTION("a Switch 1 update is still layered") {
        update_id = Switch1Base;
        expected = layered;
    }
    SECTION("a Switch 2 base's own update is still layered") {
        base_id = Switch2SameSlot;
        expected = layered;
    }

    TempDir tmp;
    const auto root = tmp.path / "Game";
    WriteExeFS(root / "base/exefs", base_id, base_id != Switch1Base, 'B');
    PutFiles(root / "base/romfs", base_files);
    WriteExeFS(root / "updates/65536/exefs", update_id, update_id != Switch1Base, 'U');
    if (update_has_romfs) {
        PutFiles(root / "updates/65536/romfs", update_files);
    }
    CHECK(BootFiles(PackNup(root, tmp.path / "Game.nup")) == expected);
}

TEST_CASE("Convert to NUP keeps a Switch 2 update of a Switch 1 base whole",
          "[nup][nup-convert][edition]") {
    constexpr u64 Switch1Base = 0x0100ABCD00010000ULL;
    constexpr u64 Switch2SameSlot = 0x0400ABCD00010000ULL;
    const Files update_files{{"a.bin", "update a"}, {"same.bin", "unchanged"}};
    const auto package = [](FileSys::Nup::SourceKind kind, u64 program_id, bool switch2,
                            u32 version, const Files& romfs) {
        FileSys::Nup::SourcePackage out{.kind = kind, .title_id = program_id, .version = version};
        out.exefs =
            MemoryDir("exefs", {{"main", "main"}, {"main.npdm", BootNpdm(program_id, switch2)}});
        out.romfs = MemoryDir("romfs", romfs);
        return out;
    };
    FileSys::Nup::GameSource source;
    source.packages.push_back(
        package(FileSys::Nup::SourceKind::Base, Switch1Base, false, 0,
                {{"a.bin", "base a"}, {"same.bin", "unchanged"}, {"dropped.bin", "base only"}}));
    source.packages.push_back(
        package(FileSys::Nup::SourceKind::Update, Switch2SameSlot, true, 65536, update_files));

    TempDir tmp;
    const auto archive = tmp.path / "Game.nup";
    std::string error;
    const auto result = FileSys::Nup::ConvertToNup(source, archive, {}, {}, nullptr, &error);
    INFO(error);
    REQUIRE(result == FileSys::Nup::PackResult::Success);
    const auto bytes = ReadAll(archive);
    const auto file = std::make_shared<FileSys::VectorVfsFile>(
        std::vector<u8>(bytes.begin(), bytes.end()), "Game.nup");
    Files stored;
    NupContainer container{file};
    REQUIRE(container.GetStatus() == Loader::ResultStatus::Success);
    ListFiles(container.GetRomFSDir(1), "", stored);
    CHECK(stored == update_files);
    CHECK(BootFiles(file) == update_files);
}
