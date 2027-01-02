// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/decrypted_nca.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/romfs_factory.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/romfs.h"
#include "core/file_sys/submission_package.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/loader/loader.h"
#include "core/loader/nca.h"
#include "core/loader/nsp.h"
#include "core/loader/nx.h"
#include "core/loader/xci.h"
#include "tests/core/system_test_context.h"

namespace {

constexpr u64 ApplicationId = 0x0100123456780000;
constexpr std::size_t BigSize = (std::size_t{17} << 20) + 12345;
constexpr std::size_t RandomSize = 160 * 1024 + 77;

FileSys::VirtualFile OpenFixture(std::string_view name) {
    static const auto filesystem = std::make_shared<FileSys::RealVfsFilesystem>();
    return filesystem->OpenFile(std::string(LICHII_NX_FIXTURE_DIR) + "/" + std::string(name),
                                FileSys::OpenMode::Read);
}

void PutLe32(std::vector<u8>& out, std::size_t offset, u32 value) {
    std::memcpy(out.data() + offset, &value, sizeof(value));
}

void PutLe64(std::vector<u8>& out, std::size_t offset, u64 value) {
    std::memcpy(out.data() + offset, &value, sizeof(value));
}

// A gamecard image whose secure partition holds the NSP fixture's entries.
FileSys::VirtualFile MakeXci(FileSys::VirtualFile nsp) {
    std::vector<u8> normal(0x10, 0);
    std::memcpy(normal.data(), "PFS0", 4);
    const std::pair<std::string, std::vector<u8>> parts[] = {
        {"normal", std::move(normal)},
        {"secure", nsp->ReadAllBytes()},
    };
    constexpr std::size_t part_count = std::size(parts);
    std::string names;
    std::vector<u32> name_offsets;
    for (const auto& [name, data] : parts) {
        name_offsets.push_back(static_cast<u32>(names.size()));
        names += name;
        names.push_back('\0');
    }
    const std::size_t strtab_size = (names.size() + 0x1F) & ~std::size_t{0x1F};
    names.resize(strtab_size, 0);
    std::vector<u8> root(0x10 + part_count * 0x40 + strtab_size, 0);
    std::memcpy(root.data(), "HFS0", 4);
    PutLe32(root, 4, static_cast<u32>(part_count));
    PutLe32(root, 8, static_cast<u32>(strtab_size));
    u64 offset = 0;
    for (std::size_t i = 0; i < part_count; ++i) {
        const auto entry = 0x10 + i * 0x40;
        PutLe64(root, entry, offset);
        PutLe64(root, entry + 8, parts[i].second.size());
        PutLe32(root, entry + 16, name_offsets[i]);
        offset += parts[i].second.size();
    }
    std::memcpy(root.data() + 0x10 + part_count * 0x40, names.data(), names.size());
    for (const auto& [name, data] : parts) {
        root.insert(root.end(), data.begin(), data.end());
    }
    std::vector<u8> image(0x1000, 0);
    std::memcpy(image.data() + 0x100, "HEAD", 4);
    PutLe64(image, 0x130, 0x1000);
    image.insert(image.end(), root.begin(), root.end());
    return std::make_shared<FileSys::VectorVfsFile>(std::move(image), "packed_update.xci");
}

enum class PackedContainer { Nsp, Xci };

std::unique_ptr<Loader::AppLoader> OpenPackedLoader(Core::System& system, PackedContainer kind,
                                                    FileSys::VirtualFile file, u64 program_id) {
    if (kind == PackedContainer::Nsp) {
        return std::make_unique<Loader::AppLoader_NSP>(
            file, system.GetFileSystemController(), system.GetContentProvider(), program_id, 0);
    }
    return std::make_unique<Loader::AppLoader_XCI>(
        file, system.GetFileSystemController(), system.GetContentProvider(), program_id, 0);
}

std::optional<u32> PackedVersion(Core::System& system, PackedContainer kind,
                                 FileSys::VirtualFile file, u64 program_id) {
    const auto loader = OpenPackedLoader(system, kind, file, program_id);
    REQUIRE(loader != nullptr);
    return loader->ReadPackedUpdateVersion();
}

FileSys::VirtualFile BaseProgramRaw(FileSys::VirtualFile nsp_file, u64 program_id) {
    const FileSys::NSP nsp{nsp_file, program_id};
    return nsp.GetNCAFile(program_id, FileSys::ContentRecordType::Program);
}

FileSys::VirtualFile PackedUpdateRaw(FileSys::VirtualFile nsp_file, u64 program_id) {
    const FileSys::NSP nsp{nsp_file, program_id};
    return nsp.GetPackedUpdateFile(program_id);
}

struct PackedUpdateHarness {
    ScopedSystemTestContext environment;
    Core::System system;
    FileSys::ManualContentProvider provider;

    PackedUpdateHarness() {
        system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
        system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &provider);
    }

    u8 DataByte(PackedContainer kind, FileSys::VirtualFile file, u64 program_id,
                FileSys::VirtualFile base_raw, FileSys::VirtualFile packed_raw,
                const std::vector<std::pair<u32, FileSys::VirtualFile>>& updates = {}) {
        provider.ClearAllEntries();
        provider.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                          program_id, base_raw);
        for (const auto& [version, update_raw] : updates) {
            provider.AddEntryWithVersion(FileSys::TitleType::Update,
                                         FileSys::ContentRecordType::Program,
                                         FileSys::GetUpdateTitleID(program_id), version, "",
                                         update_raw);
        }
        const auto loader = OpenPackedLoader(system, kind, file, program_id);
        REQUIRE(loader != nullptr);
        FileSys::RomFSFactory factory{*loader, system.GetContentProvider(),
                                      system.GetFileSystemController()};
        factory.SetPackedUpdate(packed_raw);
        const auto romfs = factory.OpenCurrentProcess(program_id);
        REQUIRE(romfs != nullptr);
        const auto tree = FileSys::ExtractRomFS(romfs);
        REQUIRE(tree != nullptr);
        const auto data = tree->GetFile("data.bin");
        REQUIRE(data != nullptr);
        const auto bytes = data->ReadAllBytes();
        REQUIRE(bytes.size() == 4096);
        return bytes.front();
    }
};

/// The fixture generator's xorshift64 byte stream (see nx_fixtures/README.md).
std::vector<u8> Xorshift(u64 x, std::size_t count) {
    std::vector<u8> out(count);
    for (auto& byte : out) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        byte = static_cast<u8>(x >> 32);
    }
    return out;
}

std::vector<u8> Expected(std::string_view file, std::size_t offset, std::size_t length) {
    static const auto period = Xorshift(0x9e3779b97f4a7c15, 1021);
    static const auto random = Xorshift(0x2545f4914f6cdd1d, RandomSize);
    std::vector<u8> out(length);
    for (std::size_t i = 0; i < length; ++i) {
        out[i] = file == "big.bin" ? period[(offset + i) % period.size()] : random[offset + i];
    }
    return out;
}

std::string ReadText(const FileSys::VirtualFile& file) {
    REQUIRE(file != nullptr);
    const auto bytes = file->ReadAllBytes();
    return std::string(bytes.begin(), bytes.end());
}

constexpr std::string_view ValidFixtures[] = {
    "minimal_valid.nx",
    "nested_vfs.nx",
    "zstd_single.nx",
    "shared_snapshots.nx",
    "deleted_between_versions.nx",
    "multiple_programs.nx",
    "jpeg_icon.nx",
    "localized_metadata_icons.nx",
    "dlc_with_program.nx",
    "empty_files.nx",
    "lost_header_page_0.nx",
    "appended_generation.nx",
    "interrupted_commit.nx",
};

constexpr std::string_view InvalidFixtures[] = {
    "corrupted_manifest.nx",
    "corrupted_hot_index.nx",
    "cyclic_directory.nx",
    "repeated_directory.nx",
    "repeated_file.nx",
    "invalid_path.nx",
    "truncated_archive.nx",
    "truncated_header_area.nx",
    "damaged_both_slots.nx",
    "unknown_mandatory_feature.nx",
    "slot_generation_conflict.nx",
};

} // Anonymous namespace

TEST_CASE("NX: archives are identified by either header slot", "[core][nx]") {
    CHECK(Loader::IdentifyFile(OpenFixture("lichii_synthetic.nx")) == Loader::FileType::NX);
    CHECK(Loader::AppLoader_NX::IdentifyType(OpenFixture("lost_header_page_0.nx")) ==
          Loader::FileType::NX);
    CHECK(Loader::GuessFromFilename("Game.NX") == Loader::FileType::NX);
    const auto zeros = std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>(8192), "x.nx");
    CHECK(Loader::AppLoader_NX::IdentifyType(zeros) == Loader::FileType::Error);
}

TEST_CASE("NX: catalog-only queries", "[core][nx]") {
    const auto file = OpenFixture("lichii_synthetic.nx");
    CHECK(Loader::AppLoader_NX::IsBootable(file));
    CHECK(Loader::IsBootableGameContainer(file, Loader::FileType::NX));
    CHECK(Loader::AppLoader_NX::ReadPlatform(file, 0) == 2);
    CHECK(Loader::AppLoader_NX::ReadPlatform(file, ApplicationId) == 2);
    const auto switch2 = Loader::AppLoader_NX::ReadProgramPlatform(file, 0);
    REQUIRE(switch2.has_value());
    CHECK(switch2->program_id == ApplicationId);
    CHECK(switch2->platform == 2);
    const auto switch1 =
        Loader::AppLoader_NX::ReadProgramPlatform(OpenFixture("native_external_base.nx"), 0);
    REQUIRE(switch1.has_value());
    CHECK(switch1->program_id == ApplicationId);
    CHECK(switch1->platform == 1);
    CHECK_FALSE(Loader::AppLoader_NX::ReadProgramPlatform(OpenFixture("damaged_both_slots.nx"), 0));
    // Header and Catalog only: Manifest damage is found when the loader mounts the archive.
    for (const auto name : {"damaged_both_slots.nx", "truncated_header_area.nx", "invalid_offsets.nx"}) {
        INFO(name);
        CHECK_FALSE(Loader::AppLoader_NX::IsBootable(OpenFixture(name)));
    }
}

TEST_CASE("NX: tree snapshot loads the newest update", "[core][nx]") {
    ScopedSystemTestContext environment;
    Core::System system;
    Loader::AppLoader_NX loader{system, OpenFixture("lichii_synthetic.nx")};
    u64 program_id{};
    REQUIRE(loader.ReadProgramId(program_id) == Loader::ResultStatus::Success);
    CHECK(program_id == ApplicationId);
    std::string title;
    REQUIRE(loader.ReadTitle(title) == Loader::ResultStatus::Success);
    CHECK(title == "Synthetic Game");
    FileSys::NACP nacp;
    REQUIRE(loader.ReadControlData(nacp) == Loader::ResultStatus::Success);
    CHECK(nacp.GetApplicationName() == "Synthetic Game");
    CHECK_FALSE(loader.IsRomFSUpdatable());

    FileSys::VirtualFile romfs;
    REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
    const auto tree = FileSys::ExtractRomFS(romfs);
    REQUIRE(tree != nullptr);
    CHECK(ReadText(tree->GetFile("shadowed.bin")) == "update version");
    CHECK(ReadText(tree->GetFile("added.bin")) == "new in the update");
    CHECK(ReadText(tree->GetFile("common.bin")) == "base common data");
    const auto deep = tree->GetFileRelative("sub/deep.bin");
    REQUIRE(deep != nullptr);
    CHECK(deep->ReadAllBytes() == std::vector<u8>(5000, 7));
}

TEST_CASE("NX: reads span blocks, codecs and the reader's read limit", "[core][nx]") {
    ScopedSystemTestContext environment;
    Core::System system;
    // Through the VFS (no host path) and through the pinned host file.
    const auto real = OpenFixture("lichii_synthetic.nx");
    for (const auto& file :
         {real, FileSys::VirtualFile{std::make_shared<FileSys::VectorVfsFile>(real->ReadAllBytes())}}) {
        Loader::AppLoader_NX loader{system, file};
        FileSys::VirtualFile romfs;
        REQUIRE(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
        const auto tree = FileSys::ExtractRomFS(romfs);
        REQUIRE(tree != nullptr);
        const auto big = tree->GetFile("big.bin");
        const auto random = tree->GetFile("random.bin");
        REQUIRE(big != nullptr);
        REQUIRE(random != nullptr);
        REQUIRE(big->GetSize() == BigSize);
        REQUIRE(random->GetSize() == RandomSize);
        CHECK(big->ReadAllBytes() == Expected("big.bin", 0, BigSize));
        CHECK(random->ReadAllBytes() == Expected("random.bin", 0, RandomSize));

        std::mt19937_64 rng{1234};
        for (int i = 0; i < 100; ++i) {
            const auto& target = (i % 2) ? big : random;
            const std::size_t offset = rng() % target->GetSize();
            const std::size_t length =
                std::min<std::size_t>(rng() % (3 << 20), target->GetSize() - offset);
            std::vector<u8> out(length);
            REQUIRE(target->Read(out.data(), length, offset) == length);
            REQUIRE(out == Expected(target->GetName(), offset, length));
        }

        std::atomic<int> mismatches{0};
        std::vector<std::thread> threads;
        for (unsigned t = 0; t < 8; ++t) {
            threads.emplace_back([&, t] {
                std::mt19937_64 thread_rng{t};
                for (int i = 0; i < 25; ++i) {
                    const auto& target = (t + i) % 2 ? big : random;
                    const std::size_t offset = thread_rng() % target->GetSize();
                    const std::size_t length = std::min<std::size_t>(
                        thread_rng() % (1 << 21), target->GetSize() - offset);
                    std::vector<u8> out(length);
                    if (target->Read(out.data(), length, offset) != length ||
                        out != Expected(target->GetName(), offset, length)) {
                        ++mismatches;
                    }
                }
            });
        }
        for (auto& thread : threads) {
            thread.join();
        }
        CHECK(mismatches == 0);
    }
}

TEST_CASE("NX: upstream conformance fixtures", "[core][nx]") {
    ScopedSystemTestContext environment;
    Core::System system;
    // As every frontend does: the native loader reads the content provider.
    system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
    for (const auto name : InvalidFixtures) {
        INFO(name);
        Loader::AppLoader_NX loader{system, OpenFixture(name)};
        u64 program_id{};
        CHECK(loader.ReadProgramId(program_id) != Loader::ResultStatus::Success);
    }
    for (const auto name : ValidFixtures) {
        INFO(name);
        Loader::AppLoader_NX loader{system, OpenFixture(name)};
        std::vector<u8> icon;
        std::string title;
        loader.ReadIcon(icon);
        loader.ReadTitle(title);
        FileSys::VirtualFile romfs;
        loader.ReadRomFS(romfs);
        Loader::AppLoader::Modules modules;
        loader.ReadNSOModules(modules);
        CHECK(loader.VerifyIntegrity({}) == Loader::ResultStatus::Success);
    }
    Loader::AppLoader_NX corrupted{system, OpenFixture("corrupted_block_payload.nx")};
    CHECK(corrupted.VerifyIntegrity({}) == Loader::ResultStatus::ErrorIntegrityVerificationFailed);
}

TEST_CASE("NX: the program index selects a secondary program", "[core][nx]") {
    ScopedSystemTestContext environment;
    Core::System system;
    constexpr u64 Main = 0x0100000000000001;
    for (const auto& [index, expected] :
         {std::pair<std::size_t, u64>{0, Main}, std::pair<std::size_t, u64>{1, Main + 1}}) {
        INFO(index);
        Loader::AppLoader_NX loader{system, OpenFixture("multiple_programs.nx"), Main, index};
        u64 program_id{};
        REQUIRE(loader.ReadProgramId(program_id) == Loader::ResultStatus::Success);
        CHECK(program_id == expected);
    }
}

TEST_CASE("NX: a standalone update shows its version and can be disabled",
          "[core][nx][boot-version]") {
    ScopedSystemTestContext environment;
    Core::System system;
    const auto display_version = [&] {
        Loader::AppLoader_NX loader{system, OpenFixture("standalone_update.nx")};
        std::string version;
        REQUIRE(loader.ReadDisplayVersion(version) == Loader::ResultStatus::Success);
        return version;
    };
    // Added from a bare update folder: no display version, no base dependency.
    CHECK(display_version() == "v131072");
    Loader::AppLoader_NX loader{system, OpenFixture("standalone_update.nx")};
    CHECK(loader.ReadBootVersion(system, Loader::AppLoader::BootVersionFormat::DisplayOnly)
              .empty());
    Settings::values.disabled_addons[ApplicationId] = {"Update@131072"};
    const auto without = display_version();
    Settings::values.disabled_addons.erase(ApplicationId);
    CHECK(without != "v131072");
}

TEST_CASE("NX: an extracted add-on is listed as add-on content after Load", "[core][nx]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.Initialize();
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };
    FileSys::ManualContentProvider provider;
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &provider);
    Kernel::KProcess process{kernel};
    Kernel::KAutoObject::Create(&process);
    SCOPE_EXIT {
        kernel.UnregisterKernelObject(&process);
    };
    Loader::AppLoader_NX loader{system, OpenFixture("lichii_synthetic.nx")};
    REQUIRE(loader.Load(process, system).first == Loader::ResultStatus::Success);

    // As the AoC service lists add-ons and the FS service opens their data.
    constexpr u64 AddOnId = ApplicationId + 0x1001;
    const auto& content = system.GetContentProvider();
    const auto entries =
        content.ListEntriesFilter(FileSys::TitleType::AOC, FileSys::ContentRecordType::Data);
    REQUIRE(entries.size() == 1);
    CHECK(entries[0].title_id == AddOnId);
    const auto nca = content.GetEntry(AddOnId, FileSys::ContentRecordType::Data);
    REQUIRE(nca != nullptr);
    REQUIRE(nca->GetStatus() == Loader::ResultStatus::Success);
    CHECK(nca->GetTitleId() == AddOnId);
    const auto romfs = FileSys::ExtractRomFS(nca->GetRomFS());
    REQUIRE(romfs != nullptr);
    CHECK(ReadText(romfs->GetFile("dlc.bin")) == "dlc");
}

TEST_CASE("NX: a native base loads in a System nobody gave a content provider", "[core][nx]") {
    // System::GetContentProvider dereferenced a null provider until a frontend called
    // SetContentProvider, and AppLoader_NX keeps it for a native base's NSP loader. A System
    // starts with an empty one now.
    ScopedSystemTestContext environment;
    Core::System system;
    CHECK_FALSE(system.GetContentProvider().HasEntry(ApplicationId,
                                                     FileSys::ContentRecordType::Program));
    FileSys::ManualContentProvider provider;
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &provider);
    Loader::AppLoader_NX loader{system, OpenFixture("native_external_base.nx")};
    u64 program_id{};
    REQUIRE(loader.ReadProgramId(program_id) == Loader::ResultStatus::Success);
    CHECK(program_id == ApplicationId);
    loader.RegisterContent(provider);
    CHECK(system.GetContentProviderUnion().HasEntry(ApplicationId,
                                                    FileSys::ContentRecordType::Program));
    FileSys::VirtualFile romfs;
    CHECK(loader.ReadRomFS(romfs) == Loader::ResultStatus::Success);
}

TEST_CASE("NX: a snapshot package without a directory is not a loose ExeFS", "[core][nx]") {
    // A snapshot package starts with a header part that has no containing directory. Probing
    // the package as a loose ExeFS directory must report an error, not call into a null directory.
    const auto package = FileSys::BuildPartitionFile(
        "snapshot.nsp",
        {std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>{1, 2, 3}, "a.bin")});
    REQUIRE(package != nullptr);
    CHECK(package->GetContainingDirectory() == nullptr);
    CHECK(Loader::IdentifyFile(package) == Loader::FileType::Unknown);
    FileSys::ManualContentProvider provider;
    CHECK_FALSE(provider.AddEntriesFromContainer(package));
}

TEST_CASE("NX: a native base supports external updates and version disabling",
          "[core][nx][external]") {
    for (const auto archive : {"native_external_base.nx", "native_embedded_update.nx"}) {
        DYNAMIC_SECTION(archive) {
            ScopedSystemTestContext environment;
            Core::System system;
            system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
            FileSys::ManualContentProvider provider;
            system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual,
                                           &provider);
            Loader::AppLoader_NX loader{system, OpenFixture(archive)};
            u64 program_id{};
            REQUIRE(loader.ReadProgramId(program_id) == Loader::ResultStatus::Success);
            REQUIRE(program_id == ApplicationId);
            loader.RegisterContent(provider);
            const auto base = provider.GetEntry(ApplicationId, FileSys::ContentRecordType::Program);
            REQUIRE(base != nullptr);
            REQUIRE(base->GetStatus() == Loader::ResultStatus::Success);
            FileSys::RomFSFactory factory{loader, system.GetContentProvider(),
                                          system.GetFileSystemController()};
            const auto data = [&] {
                const auto romfs = factory.OpenCurrentProcess(ApplicationId);
                REQUIRE(romfs != nullptr);
                const auto tree = FileSys::ExtractRomFS(romfs);
                REQUIRE(tree != nullptr);
                const auto file = tree->GetFile("data.bin");
                REQUIRE(file != nullptr);
                return file->ReadAllBytes();
            };
            CHECK(data() ==
                  std::vector<u8>(
                      4096, std::string_view(archive) == "native_external_base.nx" ? 0x11 : 0x22));
            REQUIRE(provider.AddEntriesFromContainer(OpenFixture("external_update.nsp")));
            const FileSys::PatchManager patches{ApplicationId, system.GetFileSystemController(),
                                                system.GetContentProvider()};
            const auto build_byte = [&](bool apply_update) {
                const auto exefs = patches.PatchExeFS(base->GetExeFS(), apply_update);
                REQUIRE(exefs != nullptr);
                const auto main = exefs->GetFile("main");
                REQUIRE(main != nullptr);
                return main->ReadByte(64);
            };
            CHECK(data() == std::vector<u8>(4096, 0x33));
            CHECK(build_byte(true) == 0x33);
            CHECK(build_byte(false) == 0x11);
            const auto previous = Settings::values.disabled_addons[ApplicationId];
            SCOPE_EXIT {
                Settings::values.disabled_addons[ApplicationId] = previous;
            };
            Settings::values.disabled_addons[ApplicationId] = {"Update@2"};
            CHECK(data() ==
                  std::vector<u8>(
                      4096, std::string_view(archive) == "native_external_base.nx" ? 0x11 : 0x22));
            CHECK(build_byte(true) ==
                  (std::string_view(archive) == "native_external_base.nx" ? 0x11 : 0x22));

            const auto packed = provider.GetEntryForVersion(
                FileSys::GetUpdateTitleID(ApplicationId), FileSys::ContentRecordType::Program, 2);
            REQUIRE(packed);
            provider.ClearAllEntries();
            Settings::values.disabled_addons[ApplicationId] = {"Update@131072"};
            const auto patched = patches.PatchRomFS(base.get(), base->GetRomFS(),
                                                     FileSys::ContentRecordType::Program, packed);
            const auto tree = FileSys::ExtractRomFS(patched);
            REQUIRE(tree);
            REQUIRE(tree->GetFile("data.bin"));
            CHECK(tree->GetFile("data.bin")->ReadAllBytes() == std::vector<u8>(4096, 0x33));
            Settings::values.disabled_addons[ApplicationId] = {"Update"};
            CHECK(patches.PatchRomFS(base.get(), base->GetRomFS(),
                                     FileSys::ContentRecordType::Program, packed) ==
                  base->GetRomFS());
        }
    }
}

TEST_CASE("Packed update follows its version when disabled in Add-Ons",
          "[core][nx][external]") {
    for (const auto kind : {PackedContainer::Nsp, PackedContainer::Xci}) {
        DYNAMIC_SECTION((kind == PackedContainer::Nsp ? "NSP" : "XCI")) {
            PackedUpdateHarness harness;
            const auto nsp = OpenFixture("packed_update.nsp");
            const auto file = kind == PackedContainer::Nsp ? nsp : MakeXci(nsp);
            const auto base_raw = BaseProgramRaw(nsp, ApplicationId);
            const auto update_raw = PackedUpdateRaw(nsp, ApplicationId);
            REQUIRE(base_raw != nullptr);
            REQUIRE(update_raw != nullptr);
            CHECK(PackedVersion(harness.system, kind, file, ApplicationId) == 2);
            const auto previous = Settings::values.disabled_addons[ApplicationId];
            SCOPE_EXIT {
                Settings::values.disabled_addons[ApplicationId] = previous;
            };
            Settings::values.disabled_addons[ApplicationId].clear();
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, update_raw) == 0x33);
            Settings::values.disabled_addons[ApplicationId] = {"Update@2"};
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, update_raw) == 0x11);
            Settings::values.disabled_addons[ApplicationId] = {"Update@131072"};
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, update_raw) == 0x33);
            Settings::values.disabled_addons[ApplicationId] = {"Update"};
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, update_raw) == 0x11);
            Settings::values.disabled_addons[ApplicationId].clear();
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, update_raw,
                                   {{2, update_raw}}) == 0x33);
        }
    }
}

TEST_CASE("Packed update version follows the selected program when CNMTs share an ID",
          "[core][nx][external]") {
    for (const auto kind : {PackedContainer::Nsp, PackedContainer::Xci}) {
        DYNAMIC_SECTION((kind == PackedContainer::Nsp ? "NSP" : "XCI")) {
            PackedUpdateHarness harness;
            const auto nsp = OpenFixture("packed_update_shared_id.nsp");
            const auto file = kind == PackedContainer::Nsp ? nsp : MakeXci(nsp);
            const auto base_raw = BaseProgramRaw(nsp, ApplicationId);
            const auto selected = PackedUpdateRaw(nsp, ApplicationId);
            REQUIRE(base_raw != nullptr);
            REQUIRE(selected != nullptr);
            CHECK(PackedVersion(harness.system, kind, file, ApplicationId) == 2);
            const auto previous = Settings::values.disabled_addons[ApplicationId];
            SCOPE_EXIT {
                Settings::values.disabled_addons[ApplicationId] = previous;
            };
            Settings::values.disabled_addons[ApplicationId].clear();
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, selected) == 0x22);
            Settings::values.disabled_addons[ApplicationId] = {"Update@2"};
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, selected) == 0x11);
            Settings::values.disabled_addons[ApplicationId] = {"Update@3"};
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, selected) == 0x22);
            Settings::values.disabled_addons[ApplicationId] = {"Update"};
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, selected) == 0x11);
        }
    }
}

TEST_CASE("Packed update with unknown version ignores Update@0 but honors Update",
          "[core][nx][external]") {
    for (const auto kind : {PackedContainer::Nsp, PackedContainer::Xci}) {
        DYNAMIC_SECTION((kind == PackedContainer::Nsp ? "NSP" : "XCI")) {
            PackedUpdateHarness harness;
            const auto nsp = OpenFixture("packed_update_zero.nsp");
            const auto file = kind == PackedContainer::Nsp ? nsp : MakeXci(nsp);
            const auto base_raw = BaseProgramRaw(nsp, ApplicationId);
            const auto update_raw = PackedUpdateRaw(nsp, ApplicationId);
            REQUIRE(base_raw != nullptr);
            REQUIRE(update_raw != nullptr);
            CHECK_FALSE(PackedVersion(harness.system, kind, file, ApplicationId).has_value());
            const auto previous = Settings::values.disabled_addons[ApplicationId];
            SCOPE_EXIT {
                Settings::values.disabled_addons[ApplicationId] = previous;
            };
            Settings::values.disabled_addons[ApplicationId].clear();
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, update_raw) == 0x33);
            Settings::values.disabled_addons[ApplicationId] = {"Update@0"};
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, update_raw) == 0x33);
            Settings::values.disabled_addons[ApplicationId] = {"Update@2"};
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, update_raw) == 0x33);
            Settings::values.disabled_addons[ApplicationId] = {"Update"};
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, update_raw) == 0x11);
        }
    }
}

TEST_CASE("Packed update versions stay with distinct program IDs", "[core][nx][external]") {
    constexpr u64 ChildId = ApplicationId + 1;
    for (const auto kind : {PackedContainer::Nsp, PackedContainer::Xci}) {
        DYNAMIC_SECTION((kind == PackedContainer::Nsp ? "NSP" : "XCI")) {
            PackedUpdateHarness harness;
            const auto nsp = OpenFixture("packed_update_distinct.nsp");
            const auto file = kind == PackedContainer::Nsp ? nsp : MakeXci(nsp);
            const auto base_raw = BaseProgramRaw(nsp, ApplicationId);
            const auto base_child = BaseProgramRaw(nsp, ChildId);
            const auto update_raw = PackedUpdateRaw(nsp, ApplicationId);
            const auto update_child = PackedUpdateRaw(nsp, ChildId);
            REQUIRE(base_raw != nullptr);
            REQUIRE(base_child != nullptr);
            REQUIRE(update_raw != nullptr);
            REQUIRE(update_child != nullptr);
            CHECK(PackedVersion(harness.system, kind, file, ApplicationId) == 2);
            CHECK(PackedVersion(harness.system, kind, file, ChildId) == 3);
            const auto previous = Settings::values.disabled_addons;
            SCOPE_EXIT {
                Settings::values.disabled_addons = previous;
            };
            Settings::values.disabled_addons.clear();
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, update_raw) == 0x22);
            Settings::values.disabled_addons[ApplicationId] = {"Update@2"};
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, update_raw) == 0x11);
            Settings::values.disabled_addons[ApplicationId] = {"Update@3"};
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, update_raw) == 0x22);
            Settings::values.disabled_addons[ApplicationId] = {"Update"};
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, update_raw) == 0x11);
            Settings::values.disabled_addons.clear();
            CHECK(harness.DataByte(kind, file, ChildId, base_child, update_child) == 0x33);
            Settings::values.disabled_addons[ChildId] = {"Update@3"};
            CHECK(harness.DataByte(kind, file, ChildId, base_child, update_child) == 0x44);
            Settings::values.disabled_addons[ChildId] = {"Update@2"};
            CHECK(harness.DataByte(kind, file, ChildId, base_child, update_child) == 0x33);
            Settings::values.disabled_addons[ChildId] = {"Update"};
            CHECK(harness.DataByte(kind, file, ChildId, base_child, update_child) == 0x44);
            Settings::values.disabled_addons.clear();
            CHECK(harness.DataByte(kind, file, ApplicationId, base_raw, update_raw,
                                   {{2, update_raw}}) == 0x22);
            CHECK(harness.DataByte(kind, file, ChildId, base_child, update_child,
                                   {{3, update_child}}) == 0x33);
        }
    }
}

TEST_CASE("Boot version follows the enabled update source and version", "[boot-version]") {
    ScopedSystemTestContext environment;
    FileSys::ManualContentProvider fixture;
    REQUIRE(fixture.AddEntriesFromContainer(OpenFixture("external_update.nsp")));
    const auto update_file = fixture.GetEntryRaw(FileSys::GetUpdateTitleID(ApplicationId),
                                                 FileSys::ContentRecordType::Program);
    const auto control_file = fixture.GetEntryRaw(FileSys::GetUpdateTitleID(ApplicationId),
                                                  FileSys::ContentRecordType::Control);
    REQUIRE(update_file);
    REQUIRE(control_file);

    for (const u64 id : std::array<u64, 2>{ApplicationId, 0x0400C3F00006E000ULL}) {
        CAPTURE(id);
        Core::System system;
        FileSys::ManualContentProvider nand;
        FileSys::ManualContentProvider manual;
        system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
        system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::UserNAND, &nand);
        system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &manual);

        const auto update_id = FileSys::GetUpdateTitleID(id);
        const auto previous = Settings::values.disabled_addons[id];
        SCOPE_EXIT {
            Settings::values.disabled_addons[id] = previous;
        };
        Settings::values.disabled_addons[id].clear();
        nand.AddEntry(FileSys::TitleType::Update, FileSys::ContentRecordType::Program, update_id,
                      update_file);
        nand.AddEntry(FileSys::TitleType::Update, FileSys::ContentRecordType::Control, update_id,
                      control_file);
        Loader::AppLoader_NCA loader{update_file, id};
        CHECK(loader.ReadBootVersion(system) == "1.2");

        manual.AddEntryWithVersion(FileSys::TitleType::Update, FileSys::ContentRecordType::Program,
                                   update_id, 0x80000, "1.8.0", update_file);
        manual.AddEntryWithVersion(FileSys::TitleType::Update, FileSys::ContentRecordType::Program,
                                   update_id, 0x90000, "1.9.0", update_file);
        manual.AddEntryWithVersion(FileSys::TitleType::Update, FileSys::ContentRecordType::Program,
                                   update_id, 0xA0000, "", update_file);
        CHECK(loader.ReadBootVersion(system) == "v655360");
        CHECK(loader.ReadBootVersion(system, Loader::AppLoader::BootVersionFormat::DisplayOnly)
                  .empty());
        const FileSys::PatchManager pm{id, system.GetFileSystemController(),
                                       system.GetContentProvider()};
        CHECK(pm.GetEnabledUpdateDisplayVersion(false) == std::optional{std::string{}});
        Settings::values.disabled_addons[id] = {"Update@655360"};
        CHECK(loader.ReadBootVersion(system) == "1.9.0");
        Settings::values.disabled_addons[id].push_back("Update@589824");
        CHECK(loader.ReadBootVersion(system) == "1.8.0");
        Settings::values.disabled_addons[id].push_back("Update@524288");
        CHECK(loader.ReadBootVersion(system) == "1.2");
        Settings::values.disabled_addons[id].push_back("Update (NAND)");
        CHECK(loader.ReadBootVersion(system).empty());
        CHECK_FALSE(pm.GetEnabledUpdateDisplayVersion(false).has_value());
        nand.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Control, id,
                      control_file);
        CHECK(pm.GetBaseDisplayVersion() == "1.2");

        Loader::AppLoader_NX tree{system, OpenFixture("lichii_synthetic.nx")};
        REQUIRE(tree.ReadContainerUpdateVersion() == "1.2.0");
        Settings::values.disabled_addons[id].clear();
        CHECK(tree.ReadBootVersion(system) == "1.2.0");
    }
}

TEST_CASE("NX: registering an archive preserves an external NSP add-on", "[core][nx][external]") {
    for (const auto archive : {"lichii_synthetic.nx", "native_external_base.nx"}) {
        DYNAMIC_SECTION(archive) {
            ScopedSystemTestContext environment;
            Core::System system;
            system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
            FileSys::ManualContentProvider provider;
            system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual,
                                           &provider);
            REQUIRE(provider.AddEntriesFromContainer(OpenFixture("external_dlc.nsp")));
            Loader::AppLoader_NX loader{system, OpenFixture(archive)};
            loader.RegisterContent(provider);
            const auto entries = provider.ListEntriesFilter(
                FileSys::TitleType::AOC, FileSys::ContentRecordType::Data, std::nullopt);
            REQUIRE(entries.size() == (std::string_view(archive) == "lichii_synthetic.nx" ? 2U : 1U));
            const auto dlc =
                provider.GetEntry(ApplicationId + 0x1002, FileSys::ContentRecordType::Data);
            REQUIRE(dlc != nullptr);
            REQUIRE(dlc->GetStatus() == Loader::ResultStatus::Success);
            const auto tree = FileSys::ExtractRomFS(dlc->GetRomFS());
            REQUIRE(tree != nullptr);
            const auto file = tree->GetFile("dlc.bin");
            REQUIRE(file != nullptr);
            CHECK(file->ReadAllBytes() == std::vector<u8>(8192, 0x44));
        }
    }
}

TEST_CASE("Guest control fallback respects the external update switch", "[external][boot-version]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
    auto directory = std::make_shared<FileSys::VectorVfsDirectory>();
    directory->AddFile(OpenFixture("external_update.nsp"));
    FileSys::ExternalContentProvider external{{directory}};
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::External, &external);

    auto& disabled = Settings::values.disabled_addons[ApplicationId];
    const auto previous = disabled;
    SCOPE_EXIT {
        disabled = previous;
    };
    const auto control = [&] {
        return FileSys::PatchManager::GetMetadataFromBaseOrUpdate(system, ApplicationId).first;
    };
    disabled = {"Update@1"};
    const auto enabled = control();
    REQUIRE(enabled);
    CHECK(enabled->GetVersionString() == "1.2");
    disabled = {"Update@2"};
    CHECK_FALSE(control());
    disabled = {"Update"};
    CHECK_FALSE(control());

    const auto update_id = FileSys::GetUpdateTitleID(ApplicationId);
    const auto raw = external.GetEntryRaw(update_id, FileSys::ContentRecordType::Control);
    REQUIRE(raw);
    external.ClearDirectories();
    FileSys::ManualContentProvider manual;
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &manual);
    manual.AddEntry(FileSys::TitleType::Update, FileSys::ContentRecordType::Control, update_id, raw);
    disabled.clear();
    const auto standalone = control();
    REQUIRE(standalone);
    CHECK(standalone->GetVersionString() == "1.2");
}

TEST_CASE("Guest control fallback follows each program's selected version",
          "[external][boot-version]") {
    ScopedSystemTestContext environment;
    Core::System system;
    system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
    FileSys::ManualContentProvider fixture;
    Loader::AppLoader_NX archive{system, OpenFixture("native_embedded_update.nx")};
    REQUIRE(archive.RegisterContent(fixture));
    REQUIRE(fixture.AddEntriesFromContainer(OpenFixture("external_update.nsp")));
    FileSys::ManualContentProvider provider;
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &provider);
    constexpr auto Sibling = ApplicationId + 1;
    constexpr auto Child = ApplicationId + 2;
    const auto base = fixture.GetEntryRaw(ApplicationId, FileSys::ContentRecordType::Program);
    const auto meta = fixture.GetEntryRaw(ApplicationId, FileSys::ContentRecordType::Meta);
    REQUIRE(base);
    REQUIRE(meta);
    for (const auto id : {ApplicationId, Sibling}) {
        provider.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Meta, id,
                          meta);
        for (auto type : {FileSys::ContentRecordType::Program, FileSys::ContentRecordType::Control}) {
            for (auto [version, revision] : {std::pair{1U, 262144U}, std::pair{2U, 393216U}}) {
                const auto file =
                    fixture.GetEntryForVersion(FileSys::GetUpdateTitleID(ApplicationId), type, version);
                REQUIRE(file);
                provider.AddEntryWithVersion(FileSys::TitleType::Update, type,
                                             FileSys::GetUpdateTitleID(id), revision, "", file);
            }
        }
    }
    provider.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program, Child,
                      base);
    REQUIRE_FALSE(provider.GetParentApplicationId(Sibling));
    REQUIRE(provider.GetParentApplicationId(Child) == ApplicationId);
    const auto previous = Settings::values.disabled_addons[ApplicationId];
    const auto sibling_previous = Settings::values.disabled_addons[Sibling];
    SCOPE_EXIT {
        Settings::values.disabled_addons[ApplicationId] = previous;
        Settings::values.disabled_addons[Sibling] = sibling_previous;
    };
    const auto check_version = [&](u64 id, std::string_view expected) {
        CAPTURE(id);
        Loader::AppLoader_NCA loader{base, id};
        CHECK(loader.ReadBootVersion(system) == expected);
        const auto control = FileSys::PatchManager::GetMetadataFromBaseOrUpdate(system, id).first;
        REQUIRE(control);
        CHECK(control->GetVersionString() == expected);
    };
    Settings::values.disabled_addons[ApplicationId] = {"Update@262144"};
    Settings::values.disabled_addons[Sibling] = {"Update@393216"};
    check_version(ApplicationId, "1.2");
    check_version(Sibling, "1.1");
    Settings::values.disabled_addons[ApplicationId].push_back("Update@393216");
    CHECK_FALSE(FileSys::PatchManager::GetMetadataFromBaseOrUpdate(system, ApplicationId).first);
    CHECK_FALSE(FileSys::PatchManager::GetMetadataFromBaseOrUpdate(system, Child).first);
    check_version(Sibling, "1.1");
    provider.AddEntryWithVersion(FileSys::TitleType::Update, FileSys::ContentRecordType::Program,
                                 FileSys::GetUpdateTitleID(Sibling), 458752, "", base);
    CHECK_FALSE(FileSys::PatchManager::GetMetadataFromBaseOrUpdate(system, Sibling).first);
}
