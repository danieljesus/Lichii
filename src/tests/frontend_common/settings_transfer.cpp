// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <random>
#include <string>
#include <system_error>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include <csignal>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include "common/fs/file_lock.h"
#include "common/fs/path_util.h"
#include "frontend_common/settings_transfer.h"
#include "tests/common/restore_eden_path.h"

namespace ST = FrontendCommon::SettingsTransfer;
namespace fs = std::filesystem;
using Common::FS::EdenPath;

namespace {

// Where LoadNx2Switches reads the user's nx2_switches.txt from, under lichii/.
#ifdef _WIN32
constexpr char SwitchesBase[] = "EDEN_APPDATA_ROAMING";
#else
constexpr char SwitchesBase[] = "XDG_CONFIG_HOME";
#endif

void SetEnv(const char* name, const std::optional<std::string>& value) {
#ifdef _WIN32
    _putenv_s(name, value ? value->c_str() : "");
#else
    if (value) {
        setenv(name, value->c_str(), 1);
    } else {
        unsetenv(name);
    }
#endif
}

// A scratch install: its own data, config and cache directories.
class Install {
public:
    Install()
        : root{fs::temp_directory_path() /
               fmt::format("lichii-settings-transfer-{}", std::random_device{}())} {
        for (const auto& [dir, name] : Dirs) {
            previous.push_back(Common::FS::GetEdenPath(dir));
            fs::create_directories(root / name);
            Common::FS::SetEdenPath(dir, root / name);
        }
        if (const char* base = std::getenv(SwitchesBase)) {
            previous_switches_base = base;
        }
        SetEnv(SwitchesBase, (root / "switches").string());
    }

    ~Install() {
        for (std::size_t i = 0; i < Dirs.size(); ++i) {
            Tests::RestoreEdenPath(Dirs[i].first, previous[i]);
        }
        SetEnv(SwitchesBase, previous_switches_base);
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    void Write(const std::string& name, const std::string& contents) const {
        fs::create_directories((Config() / name).parent_path());
        std::ofstream file{Config() / name, std::ios::binary};
        file << contents;
        REQUIRE(file.good());
    }

    std::string Read(const std::string& name) const {
        std::ifstream file{Config() / name, std::ios::binary};
        return {std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    }

    bool Has(const std::string& name) const {
        return fs::exists(Config() / name);
    }

    std::vector<std::string> Entries(const std::string& dir) const {
        std::vector<std::string> names;
        std::error_code ec;
        for (fs::directory_iterator it{Config() / dir, ec}, end; !ec && it != end;
             it.increment(ec)) {
            names.push_back(Common::FS::PathToUTF8String(it->path().filename()));
        }
        std::sort(names.begin(), names.end());
        return names;
    }

    fs::path Config() const {
        return root / "config";
    }

    fs::path Switches() const {
        return root / "switches" / "lichii" / "nx2_switches.txt";
    }

    std::string Data() const {
        return (root / "data").generic_string();
    }

    const fs::path root;

private:
    static constexpr std::array<std::pair<EdenPath, const char*>, 3> Dirs{{
        {EdenPath::EdenDir, "data"},
        {EdenPath::ConfigDir, "config"},
        {EdenPath::CacheDir, "cache"},
    }};
    std::vector<fs::path> previous;
    std::optional<std::string> previous_switches_base;
};

// A value as Config::AdjustOutputString writes it.
std::string Quoted(const std::string& value) {
    return value.find_first_of("!#$%^&*|;'\",<>?`~=") == std::string::npos ? value
                                                                           : '"' + value + '"';
}

// SimpleIni ends lines with \r\n on Windows.
bool Contains(std::string text, const std::string& part) {
    std::erase(text, '\r');
    return text.find(part) != std::string::npos;
}

ST::Bundle Import(const ST::Files& entries) {
    auto opened = ST::Unpack(entries);
    REQUIRE(opened.error == ST::OpenError::None);
    REQUIRE(opened.bundle);
    return std::move(*opened.bundle);
}

} // namespace

TEST_CASE("Settings export and import reproduce the settings on another install",
          "[settings_transfer]") {
    ST::Files entries;
    std::string game;
    std::string profile;
    {
        const Install source;
        source.Write("qt-config.ini",
                     "[Renderer]\nresolution_setup\\default=false\n"
                     "resolution_setup=3\n[WebService]\neden_token\\default=false\n"
                     "eden_token=source-token\n[UI]\n"
                     "steamgriddb_api_key=source-key\n");
        game = "[Cpu]\ncpu_accuracy\\use_global=false\ncpu_accuracy=1\n";
        profile = "[Controls]\nbutton_a=\"engine:keyboard,code:65\"\n";
        source.Write("custom/0100152000022000.ini", game);
        source.Write("input/Pro.ini", profile);
        source.Write("window_state.ini", "geometry=1\n");
        fs::create_directories(source.Switches().parent_path());
        std::ofstream{source.Switches()} << "EDEN_NX2_STUTTER_TRACE=1\n";
        source.Write("nx2_switches.txt", "EDEN_NX2_IGNORED=1\n");
        const auto bundle = ST::Collect();
        REQUIRE(bundle);
        entries = ST::Pack(*bundle);
    }
    REQUIRE(entries.contains("manifest.ini"));
    CHECK_FALSE(entries.contains("window_state.ini"));
    CHECK_FALSE(Contains(entries.at("qt-config.ini"), "source-token"));
    CHECK_FALSE(Contains(entries.at("qt-config.ini"), "source-key"));

    const Install target;
    target.Write("qt-config.ini", "[WebService]\neden_token\\default=false\neden_token=mine\n");
    const auto plan = ST::Plan(Import(entries));
    CHECK(plan.global);
    CHECK(plan.switches);
    CHECK(plan.games == 1);
    CHECK(plan.games_replaced == 0);
    CHECK(plan.input_profiles == 1);
    REQUIRE(ST::Apply(plan));

    CHECK(target.Read("custom/0100152000022000.ini") == game);
    CHECK(target.Read("input/Pro.ini") == profile);
    std::ifstream switches{target.Switches()};
    CHECK(std::string{std::istreambuf_iterator<char>{switches}, {}} ==
          "EDEN_NX2_STUTTER_TRACE=1\n");
    CHECK_FALSE(target.Has("nx2_switches.txt"));
    const auto global = target.Read("qt-config.ini");
    CHECK(Contains(global, "resolution_setup=3"));
    CHECK(Contains(global, "eden_token=mine"));
    CHECK_FALSE(Contains(global, "source-token"));
}

TEST_CASE("Settings import merges game settings and undo puts the previous ones back",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "[Renderer]\nvalue=1\n");
    install.Write("custom/A.ini", "[Cpu]\nvalue=1\n");
    install.Write("custom/B.ini", "[Cpu]\nvalue=2\n");

    ST::Bundle bundle;
    bundle.files = {{"qt-config.ini", "[Renderer]\nvalue=2\n"},
                    {"custom/A.ini", "[Cpu]\nvalue=9\n"},
                    {"custom/C.ini", "[Cpu]\nvalue=3\n"}};
    const auto plan = ST::Plan(Import(ST::Pack(bundle)));
    CHECK(plan.games == 2);
    CHECK(plan.games_replaced == 1);
    CHECK_FALSE(ST::HasBackup());
    REQUIRE(ST::Apply(plan));

    CHECK(install.Read("qt-config.ini") == "[Renderer]\nvalue=2\n");
    CHECK(install.Read("custom/A.ini") == "[Cpu]\nvalue=9\n");
    CHECK(install.Read("custom/B.ini") == "[Cpu]\nvalue=2\n");
    CHECK(install.Read("custom/C.ini") == "[Cpu]\nvalue=3\n");
    REQUIRE(ST::HasBackup());

    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == "[Renderer]\nvalue=1\n");
    CHECK(install.Read("custom/A.ini") == "[Cpu]\nvalue=1\n");
    CHECK(install.Read("custom/B.ini") == "[Cpu]\nvalue=2\n");
    CHECK_FALSE(install.Has("custom/C.ini"));
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("Settings import resolves case-only aliases on the destination filesystem",
          "[settings_transfer]") {
    const Install install;
    install.Write("custom/Game.ini", "original");
    const bool aliases = install.Has("custom/game.ini");
    ST::ImportPlan plan;
    plan.files = {{"custom/game.ini", "replacement"}, {"input/pad.ini", "profile"}};

    SECTION("successful import and undo") {
        REQUIRE(ST::Apply(plan));
        if (aliases) {
            CHECK(install.Read("custom/Game.ini") == "replacement");
            CHECK(install.Entries("custom") == std::vector<std::string>{"Game.ini"});
        } else {
            CHECK(install.Read("custom/Game.ini") == "original");
            CHECK(install.Read("custom/game.ini") == "replacement");
            CHECK(install.Entries("custom") ==
                  std::vector<std::string>{"Game.ini", "game.ini"});
        }
        CHECK(install.Read("input/pad.ini") == "profile");
        REQUIRE(ST::RestoreBackup());
        CHECK(install.Read("custom/Game.ini") == "original");
        CHECK(install.Has("custom/game.ini") == aliases);
        CHECK(install.Entries("custom") == std::vector<std::string>{"Game.ini"});
        CHECK_FALSE(install.Has("input/pad.ini"));
        CHECK_FALSE(ST::HasBackup());
    }

    SECTION("rollback after the first write") {
        install.Write("input/pad.ini.import.tmp/block", "busy");
        REQUIRE_FALSE(ST::Apply(plan));
        CHECK(install.Read("custom/Game.ini") == "original");
        CHECK(install.Has("custom/game.ini") == aliases);
        CHECK(install.Entries("custom") == std::vector<std::string>{"Game.ini"});
        CHECK_FALSE(install.Has("input/pad.ini"));
        CHECK_FALSE(ST::HasBackup());
    }
}

TEST_CASE("Undo restores a case-only original without removing it", "[settings_transfer]") {
    const Install install;
    install.Write("custom/Game.ini", "original");
    const bool aliases = install.Has("custom/game.ini");
    if (aliases) {
        fs::remove(install.Config() / "custom/Game.ini");
        install.Write("custom/game.ini", "changed");
        REQUIRE(install.Entries("custom") == std::vector<std::string>{"game.ini"});
    } else {
        install.Write("custom/game.ini", "changed");
        REQUIRE(install.Entries("custom") ==
                std::vector<std::string>{"Game.ini", "game.ini"});
    }
    install.Write("settings_import_backup/custom/Game.ini", "original");

    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("custom/Game.ini") == "original");
    CHECK(install.Has("custom/game.ini") == aliases);
    CHECK(install.Entries("custom") == std::vector<std::string>{"Game.ini"});
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("Settings import refuses case-colliding files on case-insensitive storage",
          "[settings_transfer]") {
    const Install install;
    install.Write("custom/Probe.ini", "probe");
    const bool aliases = install.Has("custom/probe.ini");
    ST::ImportPlan plan;
    plan.files = {{"custom/New.ini", "upper"}, {"custom/new.ini", "lower"}};

    if (aliases) {
        CHECK_FALSE(ST::Apply(plan));
        CHECK_FALSE(install.Has("custom/New.ini"));
        CHECK_FALSE(install.Has("custom/new.ini"));
        CHECK_FALSE(ST::HasBackup());
    } else {
        REQUIRE(ST::Apply(plan));
        CHECK(install.Read("custom/New.ini") == "upper");
        CHECK(install.Read("custom/new.ini") == "lower");
        REQUIRE(ST::RestoreBackup());
        CHECK_FALSE(install.Has("custom/New.ini"));
        CHECK_FALSE(install.Has("custom/new.ini"));
        CHECK(install.Read("custom/Probe.ini") == "probe");
        CHECK_FALSE(ST::HasBackup());
    }
}

TEST_CASE("Recovery discards retired import cleanup without replaying it", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "current");
    install.Write("settings_import_backup.staging/qt-config.ini", "partial");
    REQUIRE(ST::RecoverInterruptedImport());
    CHECK(install.Read("qt-config.ini") == "current");
    CHECK_FALSE(fs::exists(install.Config() / "settings_import_backup.staging"));
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("A successful settings import replaces the earlier Undo copy", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "original");
    ST::ImportPlan first;
    first.files = {{"qt-config.ini", "first"}};
    REQUIRE(ST::Apply(first));
    ST::ImportPlan second;
    second.files = {{"qt-config.ini", "second"}};
    REQUIRE(ST::Apply(second));

    CHECK(install.Read("qt-config.ini") == "second");
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == "first");
    CHECK_FALSE(ST::HasBackup());
    CHECK_FALSE(ST::RestoreBackup());
}

TEST_CASE("A failed settings import keeps the previous Undo copy", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "original");
    ST::ImportPlan first;
    first.files = {{"qt-config.ini", "committed"}};
    REQUIRE(ST::Apply(first));

    ST::ImportPlan next;
    next.files = {{"custom/new.ini", "partial"}, {"input/pad.ini", "blocked"}};
    install.Write("input/pad.ini.import.tmp/block", "busy");
    REQUIRE_FALSE(ST::Apply(next));
    CHECK(install.Read("qt-config.ini") == "committed");
    CHECK_FALSE(install.Has("custom/new.ini"));
    CHECK_FALSE(install.Has("input/pad.ini"));
    CHECK_FALSE(fs::exists(install.Config() / "settings_import_backup.pending"));
    REQUIRE(ST::HasBackup());
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == "original");
    CHECK_FALSE(install.Has("custom/new.ini"));
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("Startup recovery ignores the lock for a committed Undo copy", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "current");
    install.Write("settings_import_backup/qt-config.ini", "previous");
    {
        Common::FS::FileLock lock(install.Config() / "settings_import.lock");
        REQUIRE(lock.Held());
        CHECK(ST::RecoverInterruptedImport());
    }
    CHECK(ST::HasBackup());
    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == "previous");
    CHECK_FALSE(ST::HasBackup());
}

#ifdef __linux__
template <typename Action>
void ExpectChildSucceeds(Action action) {
    const auto child = fork();
    REQUIRE(child >= 0);
    if (child == 0) {
        _exit(action() ? 0 : 1);
    }
    int status{};
    REQUIRE(waitpid(child, &status, 0) == child);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 0);
}

TEST_CASE("An interrupted settings import rolls back on restart and keeps the prior Undo copy",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "original");
    ST::ImportPlan first;
    first.files = {{"qt-config.ini", "committed"}};
    REQUIRE(ST::Apply(first));

    ST::ImportPlan next;
    next.files = {{"input/pad.ini", std::string(4096, 'x')}};
    SECTION("before the first replacement") {}
    SECTION("after one replacement") {
        next.files.emplace("custom/new.ini", "partial");
    }
    const auto child = fork();
    REQUIRE(child >= 0);
    if (child == 0) {
        const rlimit limit{1024, 1024};
        std::signal(SIGXFSZ, SIG_DFL);
        if (setrlimit(RLIMIT_FSIZE, &limit) != 0) {
            _exit(1);
        }
        _exit(ST::Apply(next) ? 2 : 3);
    }
    int status{};
    REQUIRE(waitpid(child, &status, 0) == child);
    REQUIRE(WIFSIGNALED(status));
    REQUIRE(WTERMSIG(status) == SIGXFSZ);
    CHECK(install.Read("qt-config.ini") == "committed");
    CHECK(install.Has("custom/new.ini") == next.files.contains("custom/new.ini"));
    CHECK(fs::is_directory(install.Config() / "settings_import_backup.pending"));
    CHECK(fs::is_directory(install.Config() / "settings_import_backup"));

    ExpectChildSucceeds([] { return ST::RecoverInterruptedImport(); });
    CHECK_FALSE(install.Has("custom/new.ini"));
    CHECK_FALSE(install.Has("input/pad.ini"));
    CHECK_FALSE(install.Has("input/pad.ini.import.tmp"));
    CHECK(install.Read("qt-config.ini") == "committed");
    CHECK_FALSE(fs::exists(install.Config() / "settings_import_backup.pending"));
    CHECK_FALSE(fs::exists(install.Config() / "settings_import_backup.staging"));
    REQUIRE(ST::HasBackup());
    CHECK(install.Read("settings_import_backup/qt-config.ini") == "original");

    ExpectChildSucceeds([] { return ST::RestoreBackup(); });
    CHECK(install.Read("qt-config.ini") == "original");
    CHECK_FALSE(install.Has("custom/new.ini"));
    CHECK_FALSE(install.Has("input/pad.ini"));
    CHECK_FALSE(ST::HasBackup());
}

static void CrashApply(const ST::ImportPlan& plan) {
    const auto child = fork();
    REQUIRE(child >= 0);
    if (child == 0) {
        const rlimit limit{1024, 1024};
        std::signal(SIGXFSZ, SIG_DFL);
        if (setrlimit(RLIMIT_FSIZE, &limit) != 0) {
            _exit(1);
        }
        _exit(ST::Apply(plan) ? 2 : 3);
    }
    int status{};
    REQUIRE(waitpid(child, &status, 0) == child);
    REQUIRE(WIFSIGNALED(status));
    REQUIRE(WTERMSIG(status) == SIGXFSZ);
}

TEST_CASE("Recovery skips unchanged targets when a temporary path is blocked",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "original");
    install.Write("custom/Game.ini", "original");
    ST::ImportPlan next;
    next.files = {{"custom/Game.ini", "original"}, {"input/pad.ini", std::string(4096, 'x')}};
    CrashApply(next);
    REQUIRE(fs::is_directory(install.Config() / "settings_import_backup.pending"));
    CHECK(install.Read("custom/Game.ini") == "original");
    CHECK_FALSE(install.Has("input/pad.ini"));

    install.Write("custom/Game.ini.import.tmp/block", "busy");
    REQUIRE(ST::RecoverInterruptedImport());
    CHECK(install.Read("custom/Game.ini") == "original");
    CHECK_FALSE(install.Has("input/pad.ini"));
    CHECK_FALSE(fs::exists(install.Config() / "settings_import_backup.pending"));
    CHECK_FALSE(ST::HasBackup());
}

TEST_CASE("Recovery refuses an incomplete pending snapshot and keeps live settings",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "original");
    ST::ImportPlan next;
    next.files = {{"custom/new.ini", std::string(4096, 'x')}};
    CrashApply(next);
    const auto pending = install.Config() / "settings_import_backup.pending";
    REQUIRE(fs::is_directory(pending));
    fs::remove(pending / "qt-config.ini");

    CHECK_FALSE(ST::RecoverInterruptedImport());
    CHECK(install.Read("qt-config.ini") == "original");
    CHECK(fs::is_directory(pending));

    install.Write("settings_import_backup.pending/qt-config.ini", "original");
    REQUIRE(ST::RecoverInterruptedImport());
    CHECK(install.Read("qt-config.ini") == "original");
    CHECK_FALSE(install.Has("custom/new.ini"));
    CHECK_FALSE(fs::exists(pending));
}

TEST_CASE("Recovery restores a snapshot over an unreadable live file", "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "original");
    ST::ImportPlan next;
    next.files = {{"qt-config.ini", std::string(4096, 'x')}};
    CrashApply(next);
    REQUIRE(fs::is_directory(install.Config() / "settings_import_backup.pending"));
    const auto live = install.Config() / "qt-config.ini";
    fs::permissions(live, fs::perms::none);
    if (!std::ifstream{live}) {
        CHECK(ST::RecoverInterruptedImport());
        CHECK(install.Read("qt-config.ini") == "original");
        CHECK_FALSE(fs::exists(install.Config() / "settings_import_backup.pending"));
        CHECK_FALSE(ST::HasBackup());
    }
    fs::permissions(live, fs::perms::owner_read | fs::perms::owner_write);
}
#endif

TEST_CASE("Settings import moves the source install's folders and drops missing ones",
          "[settings_transfer]") {
    const Install install;
    const auto games = (install.root / "games").generic_string();
    const auto sd = (install.root / "sd").generic_string();
    fs::create_directories(games);
    fs::create_directories(sd);
    install.Write("qt-config.ini", fmt::format("[Data%20Storage]\nsdmc_directory\\default=false\n"
                                               "sdmc_directory={}\n",
                                               sd));

    ST::Bundle bundle;
    bundle.manifest.os = "Windows";
    bundle.manifest.data_dir = "C:/Users/Old/AppData/Roaming/lichii";
    bundle.manifest.config_dir = "C:/Users/Old/AppData/Roaming/lichii/config";
    bundle.manifest.cache_dir = "C:/Users/Old/AppData/Roaming/lichii/cache";
    bundle.files = {
        {"qt-config.ini",
         fmt::format("[Data%20Storage]\nnand_directory\\default=false\nnand_directory=E:/nand\n"
                     "sdmc_directory\\default=false\nsdmc_directory=E:/sd\n"
                     "[UI]\nPaths\\gamedirs\\1\\path=SDMC\n"
                     "Paths\\gamedirs\\2\\path=D:/Missing/Games\n"
                     "Paths\\gamedirs\\2\\deep_scan=true\nPaths\\gamedirs\\3\\path={}\n"
                     "Paths\\gamedirs\\3\\deep_scan=false\nPaths\\gamedirs\\size=3\n"
                     "Screenshots\\screenshot_path=c:/users/old/appdata/roaming/lichii/"
                     "screenshots\n",
                     games)},
    };
    const auto plan = ST::Plan(Import(ST::Pack(bundle)));

    REQUIRE(plan.moved.size() == 1);
    CHECK(plan.moved[0].to == install.Data() + "/screenshots");
    REQUIRE(plan.dropped.size() == 3);
    CHECK(plan.dropped[0].from == "E:/nand");
    CHECK(plan.dropped[0].to.empty());
    CHECK(plan.dropped[1].from == "E:/sd");
    CHECK(plan.dropped[1].to == sd);
    CHECK(plan.dropped[2].from == "D:/Missing/Games");
    CHECK(plan.dropped[2].to.empty());

    REQUIRE(ST::Apply(plan));
    const auto global = install.Read("qt-config.ini");
    CHECK(Contains(global, "Paths\\gamedirs\\1\\path=SDMC\n"));
    CHECK(Contains(global, fmt::format("Paths\\gamedirs\\2\\path={}\n", games)));
    CHECK(Contains(global, "Paths\\gamedirs\\2\\deep_scan=false\n"));
    CHECK(Contains(global, "Paths\\gamedirs\\size=2\n"));
    CHECK_FALSE(Contains(global, "Paths\\gamedirs\\3"));
    CHECK_FALSE(Contains(global, "Missing"));
    CHECK_FALSE(Contains(global, "nand_directory"));
    CHECK(Contains(global, fmt::format("sdmc_directory={}\n", sd)));
    // Quoted where the path holds a special character, such as the ~ of a short Windows name.
    CHECK(Contains(global, fmt::format("Screenshots\\screenshot_path={}\n",
                                       Quoted(install.Data() + "/screenshots"))));
}

TEST_CASE("Settings files from a newer format or without a manifest are refused",
          "[settings_transfer]") {
    ST::Bundle bundle;
    bundle.manifest.build = "Lichii | build-9999";
    bundle.manifest.format_version = ST::FormatVersion + 1;
    bundle.files = {{"qt-config.ini", "[Renderer]\nvalue=2\n"}};
    const auto newer = ST::Unpack(ST::Pack(bundle));
    CHECK(newer.error == ST::OpenError::NewerFormat);
    CHECK_FALSE(newer.bundle);
    CHECK(newer.manifest.build == "Lichii | build-9999");
    CHECK(newer.manifest.format_version == ST::FormatVersion + 1);

    const auto plain = ST::Unpack({{"qt-config.ini", "[Renderer]\nvalue=2\n"}});
    CHECK(plain.error == ST::OpenError::NotSettingsFile);
    CHECK_FALSE(plain.bundle);

    bundle.manifest.format_version = ST::FormatVersion;
    auto entries = ST::Pack(bundle);
    entries.emplace("custom/../../escape.ini", "x");
    entries.emplace("input/sub/profile.ini", "x");
    entries.emplace("keys/prod.keys", "x");
    const auto opened = ST::Unpack(entries);
    REQUIRE(opened.bundle);
    CHECK(opened.bundle->files.size() == 1);
}

TEST_CASE("Settings import filters path lists and keeps this install's missing folders",
          "[settings_transfer]") {
    const Install install;
    const auto rom = (install.root / "game.nsp").generic_string();
    std::ofstream{install.root / "game.nsp"} << "x";
    install.Write("qt-config.ini", "[Data%20Storage]\nnand_directory\\default=false\n"
                                   "nand_directory=/missing/here/nand\n");

    ST::Bundle bundle;
    bundle.files = {
        {"qt-config.ini",
         fmt::format("[Data%20Storage]\nnand_directory\\default=false\n"
                     "nand_directory=/missing/there/nand\n"
                     "[UI]\nPaths\\recentFiles=\"/missing/a.nsp, {}, /missing/b.xci\"\n",
                     rom)},
    };
    const auto plan = ST::Plan(Import(ST::Pack(bundle)));
    REQUIRE(plan.dropped.size() == 1);
    CHECK(plan.dropped[0].from == "/missing/there/nand");
    CHECK(plan.dropped[0].to == "/missing/here/nand");
    const auto& global = plan.files.at("qt-config.ini");
    CHECK(Contains(global, "nand_directory=/missing/here/nand\n"));
    CHECK(Contains(global, fmt::format("Paths\\recentFiles={}\n", Quoted(rom))));
}

TEST_CASE("Settings import checks drive roots, odd folder names and odd array indices",
          "[settings_transfer]") {
    const Install install;
    const auto odd = (install.root / "Roms, Switch").generic_string();
    fs::create_directories(install.root / "Roms, Switch");

    // A drive root that does not exist here: the import must drop it rather than keep a root
    // that resolves nowhere (some machines do have a Z: drive).
    std::string missing_root{"Z:/"};
#ifdef _WIN32
    // Probing an empty removable drive (a card-reader slot, say) must not pop
    // the system "no disk in drive" dialog; the error code alone is enough.
    DWORD previous_error_mode{};
    SetThreadErrorMode(SEM_FAILCRITICALERRORS, &previous_error_mode);
#endif
    for (char letter = 'A'; letter <= 'Z'; ++letter) {
        const std::string candidate{letter, ':', '/'};
        std::error_code ec;
        if (!fs::exists(candidate, ec) && !ec) {
            missing_root = candidate;
            break;
        }
    }
#ifdef _WIN32
    SetThreadErrorMode(previous_error_mode, nullptr);
#endif

    ST::Bundle bundle;
    bundle.files = {
        {"qt-config.ini",
         fmt::format("[UI]\nPaths\\gamedirs\\1\\path={}\nPaths\\gamedirs\\2\\path={}\n"
                     "Paths\\gamedirs\\size=2\n"
                     "Paths\\external\\99999999999999999999\\path=/definitely/missing\n"
                     "Paths\\external\\size=1\n",
                     missing_root, Quoted(odd))},
    };
    ST::ImportPlan plan;
    REQUIRE_NOTHROW(plan = ST::Plan(Import(ST::Pack(bundle))));
    REQUIRE(plan.dropped.size() == 2);
    CHECK(plan.dropped[0].from == missing_root);
    CHECK(plan.dropped[1].from == "/definitely/missing");
    const auto& global = plan.files.at("qt-config.ini");
    CHECK(Contains(global, fmt::format("Paths\\gamedirs\\1\\path={}\n", Quoted(odd))));
    CHECK(Contains(global, "Paths\\gamedirs\\size=1\n"));
}

#ifndef _WIN32
TEST_CASE("Settings import keeps written settings private and refuses an incomplete copy",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "[WebService]\neden_token=mine\n");
    install.Write("custom/A.ini", "[Cpu]\nvalue=1\n");

    ST::Bundle bundle;
    bundle.files = {{"qt-config.ini", "[Renderer]\nvalue=2\n"},
                    {"custom/A.ini", "[Cpu]\nvalue=9\n"}};
    const auto plan = ST::Plan(Import(ST::Pack(bundle)));

    const auto others = fs::perms::group_all | fs::perms::others_all;
    fs::permissions(install.Config() / "custom/A.ini", fs::perms::none);
    if (!std::ifstream{install.Config() / "custom/A.ini"}) {
        CHECK_FALSE(ST::Apply(plan));
        CHECK_FALSE(ST::HasBackup());
        CHECK(install.Read("qt-config.ini") == "[WebService]\neden_token=mine\n");
    }
    fs::permissions(install.Config() / "custom/A.ini",
                    fs::perms::owner_read | fs::perms::owner_write);

    REQUIRE(ST::Apply(plan));
    CHECK((fs::status(install.Config() / "qt-config.ini").permissions() & others) ==
          fs::perms::none);
    CHECK((fs::status(install.Config() / "settings_import_backup").permissions() & others) ==
          fs::perms::none);
    CHECK((fs::status(install.Config() / "settings_import_backup/qt-config.ini").permissions() &
           others) == fs::perms::none);
}

TEST_CASE("Settings import and undo refuse files they can't tell are absent",
          "[settings_transfer]") {
    const Install install;
    install.Write("qt-config.ini", "[Renderer]\nvalue=1\n");
    fs::create_directories(install.Switches().parent_path());
    std::ofstream{install.Switches(), std::ios::binary} << "mine\n";

    ST::Bundle bundle;
    bundle.files = {{"qt-config.ini", "[Renderer]\nvalue=2\n"}};
    const auto plan = ST::Plan(Import(ST::Pack(bundle)));

    // Unsearchable folders: fs::exists fails with EACCES (not as root, which these checks skip).
    const auto unknown = [](const fs::path& path) {
        std::error_code ec;
        return !fs::exists(path, ec) && ec;
    };
    const auto switches_dir = install.Switches().parent_path();
    fs::permissions(switches_dir, fs::perms::none);
    if (unknown(install.Switches())) {
        CHECK_FALSE(ST::Apply(plan));
        CHECK_FALSE(ST::HasBackup());
        CHECK(install.Read("qt-config.ini") == "[Renderer]\nvalue=1\n");
    }
    fs::permissions(switches_dir, fs::perms::owner_all);

    REQUIRE(ST::Apply(plan));
    const auto backup = install.Config() / "settings_import_backup";
    fs::permissions(backup, fs::perms::none);
    if (unknown(backup / "qt-config.ini")) {
        CHECK_FALSE(ST::RestoreBackup());
        CHECK(install.Read("qt-config.ini") == "[Renderer]\nvalue=2\n");
        CHECK(fs::exists(install.Switches()));
    }
    fs::permissions(backup, fs::perms::owner_all);

    REQUIRE(ST::RestoreBackup());
    CHECK(install.Read("qt-config.ini") == "[Renderer]\nvalue=1\n");
    std::ifstream switches{install.Switches(), std::ios::binary};
    CHECK(std::string{std::istreambuf_iterator<char>{switches}, {}} == "mine\n");
}
#endif
