// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <charconv>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <string_view>
#include <system_error>
#include <utility>

#ifndef SI_NO_CONVERSION
#define SI_NO_CONVERSION 1
#endif
#include <SimpleIni.h>
#undef LoadString
#undef CreateFile
#undef DeleteFile
#undef CopyFile
#undef CreateDirectory
#undef MoveFile

#include "common/fs/file_lock.h"
#include "common/fs/fs_paths.h"
#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scm_rev.h"
#include "frontend_common/settings_transfer.h"

namespace FrontendCommon::SettingsTransfer {

namespace {

namespace fs = std::filesystem;

constexpr char GlobalFile[] = "qt-config.ini";
constexpr char SwitchesFile[] = "nx2_switches.txt";
constexpr char ManifestFile[] = "manifest.ini";
constexpr char BackupDir[] = "settings_import_backup";
constexpr char TargetListFile[] = "targets";
constexpr char SnapshotManifestFile[] = "snapshot";
constexpr char LockFile[] = "settings_import.lock";
constexpr std::array FileDirs{"custom", "input"};

#ifdef _WIN32
constexpr char ThisOs[] = "Windows";
#elif defined(__ANDROID__)
constexpr char ThisOs[] = "Android";
#elif defined(__APPLE__)
constexpr char ThisOs[] = "macOS";
#elif defined(__linux__)
constexpr char ThisOs[] = "Linux";
#else
constexpr char ThisOs[] = "Other";
#endif

fs::path U8Path(std::string_view utf8) {
    return fs::path{Common::FS::ToU8String(utf8)};
}

fs::path ConfigDir() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
}

std::string Slashes(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    // A root ("/", "C:/") keeps its separator.
    while (path.size() > 1 && path.back() == '/' && !(path.size() == 3 && path[1] == ':')) {
        path.pop_back();
    }
    return path;
}

std::string Lower(std::string_view text) {
    std::string lower(text);
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower;
}

bool IsIni(std::string_view name) {
    return name.size() > 4 && name.ends_with(".ini");
}

bool IsSettingsFile(std::string_view name) {
    if (name == GlobalFile || name == SwitchesFile) {
        return true;
    }
    for (const std::string_view dir : FileDirs) {
        if (name.size() > dir.size() + 1 && name.starts_with(dir) && name[dir.size()] == '/') {
            const auto file = name.substr(dir.size() + 1);
            return IsIni(file) && file.front() != '.' &&
                   file.find_first_of("/\\:") == std::string_view::npos;
        }
    }
    return false;
}

std::optional<std::string> ReadFile(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        return std::nullopt;
    }
    std::string contents{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    if (file.bad()) {
        return std::nullopt;
    }
    return contents;
}

// Owner-only, as Config::WriteToIni writes the config: the files carry this install's tokens.
void MakePrivate([[maybe_unused]] const fs::path& path, [[maybe_unused]] bool directory) {
#ifndef _WIN32
    std::error_code ec;
    fs::permissions(
        path, directory ? fs::perms::owner_all : fs::perms::owner_read | fs::perms::owner_write,
        fs::perm_options::replace, ec);
#endif
}

// Replaces the file only after the whole of it is written.
bool WriteFile(const fs::path& path, const std::string& contents) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    fs::path temporary = path;
    temporary += ".import.tmp";
    fs::remove(temporary, ec);
    {
        // Created empty and made private before anything is written into it.
        std::ofstream create{temporary, std::ios::binary};
        if (!create) {
            return false;
        }
    }
    MakePrivate(temporary, false);
    {
        std::ofstream file{temporary, std::ios::binary | std::ios::trunc};
        file.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        file.close();
        if (!file) {
            fs::remove(temporary, ec);
            return false;
        }
    }
    fs::rename(temporary, path, ec);
    if (ec) {
        fs::remove(temporary, ec);
        return false;
    }
    return true;
}

// Where the settings files live: a config directory (or the import's copy of one), and the
// nx2_switches.txt that goes with it.
struct Location {
    fs::path root;
    fs::path switches;

    fs::path PathOf(const std::string& name) const {
        return name == SwitchesFile ? switches : root / U8Path(name);
    }
};

// The user's nx2_switches.txt, where LoadNx2Switches (lichii/nx2_switches.h) reads it: beside the
// config on Linux, in %APPDATA%\lichii on Windows, outside a portable install's folder in both.
fs::path SwitchesPath() {
#ifdef _WIN32
    const auto base = Common::FS::GetAppDataRoamingDirectory();
#else
    const auto base = Common::FS::GetDataDirectory("XDG_CONFIG_HOME");
#endif
    return base.is_absolute() ? base / EDEN_DIR / SwitchesFile : fs::path{};
}

Location Live() {
    return {ConfigDir(), SwitchesPath()};
}

fs::path BackupPath(std::string_view suffix = {}) {
    auto root = ConfigDir() / BackupDir;
    root += suffix;
    return root;
}

Location BackupAt(std::string_view suffix) {
    const auto root = BackupPath(suffix);
    return {root, root / SwitchesFile};
}

Location Backup() {
    return BackupAt({});
}

// Whether the path exists; nullopt when that can't be told (fs::exists clears ec on "not found").
std::optional<bool> Exists(const fs::path& path) {
    std::error_code ec;
    const bool exists = fs::exists(path, ec);
    if (ec) {
        LOG_ERROR(Config, "Could not check {}: {}", Common::FS::PathToUTF8String(path),
                  ec.message());
        return std::nullopt;
    }
    return exists;
}

// Probes the existing folder that owns a settings path, or its nearest existing parent.
std::optional<bool> DirectoryCaseInsensitive(const fs::path& folder) {
    std::error_code ec;
    fs::path dir = folder;
    while (!dir.empty() && !fs::is_directory(dir, ec)) {
        if (ec) {
            return std::nullopt;
        }
        const auto parent = dir.parent_path();
        if (parent == dir) {
            return std::nullopt;
        }
        dir = parent;
    }
    if (dir.empty()) {
        return std::nullopt;
    }
    static std::atomic<unsigned long long> serial{};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    for (int attempt = 0; attempt < 64; ++attempt) {
        auto name = "lichii-case-probe-" + std::to_string(stamp) + "-" +
                    std::to_string(serial.fetch_add(1)) + "-a";
        auto alternate_name = name;
        alternate_name.back() = 'A';
        const auto probe = dir / name;
        const auto alternate = dir / alternate_name;
        const auto probe_exists = Exists(probe);
        const auto alternate_exists = Exists(alternate);
        if (!probe_exists || !alternate_exists) {
            return std::nullopt;
        }
        if (*probe_exists || *alternate_exists) {
            continue;
        }
        if (!fs::create_directory(probe, ec)) {
            if (ec && ec != std::errc::file_exists) {
                return std::nullopt;
            }
            continue;
        }
        const auto visible = Exists(alternate);
        std::error_code remove_ec;
        fs::remove(probe, remove_ec);
        if (remove_ec) {
            LOG_WARNING(Config, "Could not remove the case probe {}: {}",
                        Common::FS::PathToUTF8String(probe), remove_ec.message());
        }
        if (!visible) {
            return std::nullopt;
        }
        return *visible;
    }
    return std::nullopt;
}

// The settings files at a location; nullopt when one of them, or a folder of them, can't be read
// or can't be told absent.
std::optional<Files> ReadFiles(const Location& location) {
    Files files;
    std::error_code ec;
    for (const char* name : {GlobalFile, SwitchesFile}) {
        const auto path = location.PathOf(name);
        if (path.empty()) {
            continue;
        }
        const auto exists = Exists(path);
        if (!exists) {
            return std::nullopt;
        }
        if (!*exists) {
            continue;
        }
        auto contents = ReadFile(path);
        if (!contents) {
            LOG_ERROR(Config, "Could not read {}", Common::FS::PathToUTF8String(path));
            return std::nullopt;
        }
        files.emplace(name, std::move(*contents));
    }
    for (const char* dir : FileDirs) {
        const auto folder = location.root / dir;
        const auto exists = Exists(folder);
        if (!exists) {
            return std::nullopt;
        }
        if (!*exists) {
            continue;
        }
        fs::directory_iterator it{folder, ec};
        for (const fs::directory_iterator end; !ec && it != end; it.increment(ec)) {
            const auto relative =
                std::string(dir) + "/" + Common::FS::PathToUTF8String(it->path().filename());
            if (!IsSettingsFile(relative)) {
                continue;
            }
            auto contents = ReadFile(it->path());
            if (!contents) {
                LOG_ERROR(Config, "Could not read {}", Common::FS::PathToUTF8String(it->path()));
                return std::nullopt;
            }
            files.emplace(relative, std::move(*contents));
        }
        if (ec) {
            LOG_ERROR(Config, "Could not list {}", Common::FS::PathToUTF8String(folder));
            return std::nullopt;
        }
    }
    return files;
}

bool WriteFiles(const Location& location, const Files& files) {
    for (const auto& [name, contents] : files) {
        const auto path = location.PathOf(name);
        if (path.empty() || !WriteFile(path, contents)) {
            LOG_ERROR(Config, "Could not write {}", name);
            return false;
        }
    }
    return true;
}

bool RemoveSettingsFiles(const Location& location, const Files& files) {
    bool removed = true;
    for (const auto& [name, contents] : files) {
        std::error_code ec;
        fs::remove(location.PathOf(name), ec);
        if (ec) {
            LOG_ERROR(Config, "Could not remove {}: {}", name, ec.message());
            removed = false;
        }
    }
    return removed;
}

// The name of the existing live file that `name` refers to on this filesystem, or `name` when it
// is new. Filesystems that fold case return the existing entry, so callers never compare names
// that are aliases. nullopt when an existing target is not a readable settings file.
std::optional<std::string> DestinationName(const Location& live, const Files& current,
                                           const std::string& name) {
    if (current.contains(name)) {
        return name;
    }
    const auto target = live.PathOf(name);
    if (target.empty()) {
        LOG_ERROR(Config, "Could not locate {}", name);
        return std::nullopt;
    }
    const auto exists = Exists(target);
    if (!exists) {
        return std::nullopt;
    }
    if (!*exists) {
        return name;
    }
    const auto folder = target.parent_path();
    for (const auto& [live_name, unused] : current) {
        const auto candidate = live.PathOf(live_name);
        if (candidate.empty() || candidate.parent_path() != folder) {
            continue;
        }
        std::error_code ec;
        if (fs::equivalent(candidate, target, ec) && !ec) {
            return live_name;
        }
    }
    const auto insensitive = DirectoryCaseInsensitive(folder);
    if (insensitive && *insensitive) {
        const auto wanted = Lower(Common::FS::PathToUTF8String(target.filename()));
        for (const auto& [live_name, unused] : current) {
            const auto candidate = live.PathOf(live_name);
            if (candidate.empty() || candidate.parent_path() != folder) {
                continue;
            }
            if (Lower(Common::FS::PathToUTF8String(candidate.filename())) == wanted) {
                return live_name;
            }
        }
    }
    LOG_ERROR(Config, "Settings path {} exists but is not a readable settings file",
              Common::FS::PathToUTF8String(target));
    return std::nullopt;
}

// Resolves imported names to the live entries they replace, and refuses two imported files that
// would land on one existing entry on this filesystem.
std::optional<Files> ResolvePlan(const Location& live, const Files& current,
                                 const Files& planned) {
    Files resolved;
    for (const auto& [name, contents] : planned) {
        const auto destination = DestinationName(live, current, name);
        if (!destination) {
            return std::nullopt;
        }
        if (!resolved.emplace(*destination, contents).second) {
            LOG_ERROR(Config, "More than one imported file maps to {}", *destination);
            return std::nullopt;
        }
    }
    return resolved;
}

// Writes each resolved file, rechecking actual filesystem identity so two new names that alias
// each other are refused rather than one silently replacing the other. Settings are read once and
// the destination index is updated after each successful write.
bool WriteResolved(const Location& live, const Files& files) {
    auto current = ReadFiles(live);
    if (!current) {
        return false;
    }
    for (const auto& [name, contents] : files) {
        const auto destination = DestinationName(live, *current, name);
        if (!destination) {
            return false;
        }
        if (*destination != name) {
            LOG_ERROR(Config, "Imported file {} aliases existing {}", name, *destination);
            return false;
        }
        if (!WriteFile(live.PathOf(name), contents)) {
            LOG_ERROR(Config, "Could not write {}", name);
            return false;
        }
        current->insert_or_assign(name, contents);
    }
    return true;
}

// Puts `desired` back, removing live settings files that are not the same files as any desired
// one. Alias resolution keeps a restored original from being removed under another spelling.
bool RestoreAll(const Location& live, const Files& desired) {
    const auto current = ReadFiles(live);
    if (!current) {
        return false;
    }
    std::set<std::string> covered;
    for (const auto& [name, unused] : desired) {
        const auto actual = DestinationName(live, *current, name);
        if (!actual) {
            return false;
        }
        if (current->contains(*actual)) {
            covered.insert(*actual);
        }
    }
    if (!WriteFiles(live, desired)) {
        return false;
    }
    Files added;
    for (const auto& [name, unused] : *current) {
        if (!covered.contains(name)) {
            added.emplace(name, std::string{});
        }
    }
    return RemoveSettingsFiles(live, added);
}

std::unique_ptr<CSimpleIniA> LoadIni(const std::string& text) {
    auto ini = std::make_unique<CSimpleIniA>();
    ini->SetUnicode(true);
    ini->SetSpaces(false);
    ini->LoadData(text);
    return ini;
}

std::string SaveIni(const CSimpleIniA& ini) {
    std::string text;
    ini.Save(text);
    return text;
}

std::vector<std::pair<std::string, std::string>> Entries(const CSimpleIniA& ini) {
    std::vector<std::pair<std::string, std::string>> entries;
    CSimpleIniA::TNamesDepend sections;
    ini.GetAllSections(sections);
    sections.sort(CSimpleIniA::Entry::LoadOrder());
    for (const auto& section : sections) {
        CSimpleIniA::TNamesDepend keys;
        ini.GetAllKeys(section.pItem, keys);
        keys.sort(CSimpleIniA::Entry::LoadOrder());
        for (const auto& key : keys) {
            entries.emplace_back(section.pItem, key.pItem);
        }
    }
    return entries;
}

std::vector<std::string> Components(std::string_view key) {
    std::vector<std::string> components;
    std::size_t start = 0;
    for (std::size_t end; (end = key.find('\\', start)) != std::string_view::npos;
         start = end + 1) {
        components.emplace_back(key.substr(start, end - start));
    }
    components.emplace_back(key.substr(start));
    return components;
}

// Tokens, passwords and API keys, with their \default and \use_global flags.
bool IsSecret(std::string_view key) {
    for (const auto& component : Components(key)) {
        const auto lower = Lower(component);
        for (const std::string_view word : {"token", "password", "api_key", "secret"}) {
            if (lower.find(word) != std::string::npos) {
                return true;
            }
        }
    }
    return false;
}

bool RemoveSecrets(CSimpleIniA& ini) {
    bool removed = false;
    for (const auto& [section, key] : Entries(ini)) {
        if (IsSecret(key)) {
            removed |= ini.Delete(section.c_str(), key.c_str());
        }
    }
    return removed;
}

bool IsFlag(std::string_view key) {
    return key.ends_with("\\default") || key.ends_with("\\use_global");
}

// Values are written with '/' separators and quoted when they hold a special character
// (Config::AdjustOutputString).
std::string Unquote(std::string_view value) {
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        value = value.substr(1, value.size() - 2);
    }
    return std::string(value);
}

std::string Quote(std::string value) {
    if (value.find_first_of("!#$%^&*|;'\",<>?`~=") != std::string::npos) {
        return '"' + value + '"';
    }
    return value;
}

bool IsAbsolutePath(std::string_view value) {
    if (value.size() >= 2 && (value[0] == '/' || value[0] == '\\')) {
        return value[1] != ' ';
    }
    return value.size() >= 3 && std::isalpha(static_cast<unsigned char>(value[0])) &&
           value[1] == ':' && (value[2] == '/' || value[2] == '\\');
}

struct Root {
    std::string path;
    bool case_insensitive;

    // What follows the root in the path ("" for the root itself), or nullopt outside it.
    std::optional<std::string> Rest(const std::string& value) const {
        if (path.empty() || value.size() < path.size()) {
            return std::nullopt;
        }
        const auto head = value.substr(0, path.size());
        if (case_insensitive ? Lower(head) != Lower(path) : head != path) {
            return std::nullopt;
        }
        if (value.size() > path.size() && value[path.size()] != '/') {
            return std::nullopt;
        }
        return value.substr(path.size());
    }
};

#ifdef _WIN32
constexpr bool HostCaseInsensitive = true;
#else
constexpr bool HostCaseInsensitive = false;
#endif

struct PathRules {
    // The source install's directories, longest first, each with this install's equivalent.
    std::vector<std::pair<Root, std::string>> moves;
    std::vector<Root> local;

    explicit PathRules(const Manifest& manifest) {
        using Common::FS::EdenPath;
        const bool windows = manifest.os == "Windows";
        const std::array<std::pair<std::string, EdenPath>, 3> dirs{{
            {manifest.data_dir, EdenPath::EdenDir},
            {manifest.config_dir, EdenPath::ConfigDir},
            {manifest.cache_dir, EdenPath::CacheDir},
        }};
        for (const auto& [source, dir] : dirs) {
            const auto here = Slashes(Common::FS::GetEdenPathString(dir));
            local.push_back({here, HostCaseInsensitive});
            if (IsAbsolutePath(source)) {
                moves.push_back({{Slashes(source), windows}, here});
            }
        }
        std::sort(moves.begin(), moves.end(), [](const auto& a, const auto& b) {
            return a.first.path.size() > b.first.path.size();
        });
    }

    std::optional<std::string> Move(const std::string& path) const {
        for (const auto& [source, here] : moves) {
            if (const auto rest = source.Rest(path)) {
                return here + *rest;
            }
        }
        return std::nullopt;
    }

    bool Keeps(const std::string& path) const {
        for (const auto& root : local) {
            if (root.Rest(path)) {
                return true;
            }
        }
        std::error_code ec;
        return fs::exists(U8Path(path), ec);
    }
};

// A config array index: 1-based, and far below anything a real config holds.
std::optional<int> Index(std::string_view text) {
    int index = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), index);
    if (error != std::errc{} || end != text.data() + text.size() || index < 1 || index > 1 << 20) {
        return std::nullopt;
    }
    return index;
}

// The element of a numbered config array (Config::BeginArray) the key belongs to: the array's key
// prefix, such as "gamedirs\\", and the element's 1-based index.
std::optional<std::pair<std::string, int>> ArrayElement(const CSimpleIniA& ini, const char* section,
                                                        std::string_view key) {
    const auto components = Components(key);
    for (std::size_t i = components.size() - 1; i-- > 0;) {
        const auto index = Index(components[i]);
        if (!index) {
            continue;
        }
        std::string prefix;
        for (std::size_t j = 0; j < i; ++j) {
            prefix.append(components[j]).push_back('\\');
        }
        if (ini.GetValue(section, (prefix + "size").c_str(), nullptr) != nullptr) {
            return std::make_pair(prefix, *index);
        }
    }
    return std::nullopt;
}

// Removes an array element and moves the ones after it down, as if it was never written.
void RemoveArrayElement(CSimpleIniA& ini, const char* section, const std::string& prefix,
                        int index) {
    std::vector<std::pair<int, std::pair<std::string, std::string>>> later;
    for (const auto& [entry_section, key] : Entries(ini)) {
        if (entry_section != section || !key.starts_with(prefix)) {
            continue;
        }
        const auto rest = std::string_view(key).substr(prefix.size());
        const auto slash = rest.find('\\');
        const auto element_index =
            slash == std::string_view::npos ? std::nullopt : Index(rest.substr(0, slash));
        if (!element_index) {
            continue;
        }
        const int element = *element_index;
        if (element == index) {
            ini.Delete(section, key.c_str());
        } else if (element > index) {
            later.push_back({element, {key, std::string(rest.substr(slash))}});
        }
    }
    std::sort(later.begin(), later.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& [element, names] : later) {
        const std::string value = ini.GetValue(section, names.first.c_str(), "");
        ini.Delete(section, names.first.c_str());
        ini.SetValue(section, (prefix + std::to_string(element - 1) + names.second).c_str(),
                     value.c_str());
    }
    const auto size_key = prefix + "size";
    const long size = ini.GetLongValue(section, size_key.c_str(), 0);
    ini.SetLongValue(section, size_key.c_str(), std::max(0L, size - 1));
}

void RemoveSetting(CSimpleIniA& ini, const char* section, const std::string& key) {
    for (const auto& [entry_section, entry_key] : Entries(ini)) {
        if (entry_section == section && (entry_key == key || entry_key.starts_with(key + "\\"))) {
            ini.Delete(section, entry_key.c_str());
        }
    }
}

// Moves the paths inside the source install's directories to this install's, and drops the paths
// this machine lacks. True when it changed the file.
// The paths of the recent files, which the launcher keeps as one value ("a, b").
std::optional<std::vector<std::string>> PathList(std::string_view key, const std::string& value) {
    if (!key.ends_with("recentFiles")) {
        return std::nullopt;
    }
    std::vector<std::string> paths;
    for (std::size_t start = 0, end; start < value.size(); start = end + 2) {
        end = std::min(value.find(", ", start), value.size());
        paths.push_back(Slashes(value.substr(start, end - start)));
    }
    return paths;
}

// Moves the paths inside the source install's directories to this install's, and drops the paths
// this machine lacks. True when it changed the file.
bool MapPaths(CSimpleIniA& ini, const std::string& file, const PathRules& rules,
              const CSimpleIniA* local, ImportPlan& plan) {
    bool changed = false;
    for (const auto& [section, key] : Entries(ini)) {
        if (IsFlag(key)) {
            continue;
        }
        const auto raw = Unquote(ini.GetValue(section.c_str(), key.c_str(), ""));
        if (const auto paths = PathList(key, raw)) {
            // A history, so missing entries leave quietly.
            std::string kept;
            for (const auto& path : *paths) {
                const auto here = rules.Move(path).value_or(path);
                if (!IsAbsolutePath(here) || rules.Keeps(here)) {
                    kept.append(kept.empty() ? "" : ", ").append(here);
                }
            }
            if (kept != raw) {
                ini.SetValue(section.c_str(), key.c_str(), Quote(kept).c_str());
                changed = true;
            }
            continue;
        }
        const auto value = Slashes(raw);
        if (!IsAbsolutePath(value)) {
            continue;
        }
        if (auto moved = rules.Move(value); moved && *moved != value) {
            ini.SetValue(section.c_str(), key.c_str(), Quote(*moved).c_str());
            plan.moved.push_back({file, section + "/" + key, value, *moved});
            changed = true;
        }
    }
    // This install's own values are taken as they are, even when their folder is gone too.
    std::set<std::pair<std::string, std::string>> local_values;
    // Each removal can renumber an array, so look again from the start after every one.
    for (bool again = true; again;) {
        again = false;
        for (const auto& [section, key] : Entries(ini)) {
            if (IsFlag(key) || local_values.contains({section, key})) {
                continue;
            }
            const auto raw = Unquote(ini.GetValue(section.c_str(), key.c_str(), ""));
            const auto value = Slashes(raw);
            if (PathList(key, raw) || !IsAbsolutePath(value) || rules.Keeps(value)) {
                continue;
            }
            PathChange change{file, section + "/" + key, value, {}};
            if (const auto element = ArrayElement(ini, section.c_str(), key)) {
                RemoveArrayElement(ini, section.c_str(), element->first, element->second);
            } else {
                RemoveSetting(ini, section.c_str(), key);
                // A folder this install already uses, such as its own NAND, stays.
                const char* here =
                    local ? local->GetValue(section.c_str(), key.c_str(), nullptr) : nullptr;
                if (here != nullptr) {
                    change.to = Slashes(Unquote(here));
                    for (const auto& [local_section, local_key] : Entries(*local)) {
                        if (local_section == section &&
                            (local_key == key || local_key.starts_with(key + "\\"))) {
                            ini.SetValue(section.c_str(), local_key.c_str(),
                                         local->GetValue(section.c_str(), local_key.c_str(), ""));
                            local_values.insert({section, local_key});
                        }
                    }
                }
            }
            plan.dropped.push_back(std::move(change));
            changed = again = true;
            break;
        }
    }
    return changed;
}

std::string Now() {
    const std::time_t now = std::time(nullptr);
    std::tm utc{};
#ifdef _WIN32
    gmtime_s(&utc, &now);
#else
    gmtime_r(&now, &utc);
#endif
    std::array<char, 32> text{};
    const auto length = std::strftime(text.data(), text.size(), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return std::string(text.data(), length);
}

std::string PackTargets(const Files& resolved) {
    std::string text;
    for (const auto& [name, unused] : resolved) {
        text += name;
        text.push_back('\0');
    }
    return text;
}

std::optional<std::vector<std::string>> UnpackTargets(const std::string& text) {
    std::vector<std::string> targets;
    std::set<std::string> seen;
    std::size_t start = 0;
    while (start < text.size()) {
        const auto end = text.find('\0', start);
        if (end == std::string::npos) {
            return std::nullopt;
        }
        auto name = text.substr(start, end - start);
        if (!IsSettingsFile(name) || !seen.emplace(name).second) {
            return std::nullopt;
        }
        targets.push_back(std::move(name));
        start = end + 1;
    }
    return targets;
}

std::uint64_t Checksum(std::string_view data) {
    std::uint64_t hash = 1469598103934665603ull;
    for (const unsigned char c : data) {
        hash ^= c;
        hash *= 1099511628211ull;
    }
    return hash;
}

std::string PackSnapshot(const Files& files) {
    std::string text;
    for (const auto& [name, contents] : files) {
        text += name;
        text.push_back('\0');
        text += std::to_string(contents.size());
        text.push_back('\0');
        text += std::to_string(Checksum(contents));
        text.push_back('\0');
    }
    return text;
}

struct SnapshotEntry {
    std::size_t size;
    std::uint64_t checksum;
};

std::optional<std::map<std::string, SnapshotEntry>> UnpackSnapshot(std::string_view text) {
    std::map<std::string, SnapshotEntry> entries;
    std::size_t start = 0;
    const auto field = [&](std::string_view& out) {
        const auto end = text.find('\0', start);
        if (end == std::string_view::npos) {
            return false;
        }
        out = text.substr(start, end - start);
        start = end + 1;
        return true;
    };
    while (start < text.size()) {
        std::string_view name;
        std::string_view size_text;
        std::string_view checksum_text;
        if (!field(name) || !field(size_text) || !field(checksum_text)) {
            return std::nullopt;
        }
        if (!IsSettingsFile(std::string{name}) || entries.contains(std::string{name})) {
            return std::nullopt;
        }
        std::size_t size = 0;
        std::uint64_t checksum = 0;
        const auto [size_end, size_error] =
            std::from_chars(size_text.data(), size_text.data() + size_text.size(), size);
        const auto [checksum_end, checksum_error] =
            std::from_chars(checksum_text.data(), checksum_text.data() + checksum_text.size(),
                            checksum);
        if (size_error != std::errc{} || size_end != size_text.data() + size_text.size() ||
            checksum_error != std::errc{} ||
            checksum_end != checksum_text.data() + checksum_text.size()) {
            return std::nullopt;
        }
        entries.emplace(std::string{name}, SnapshotEntry{size, checksum});
    }
    return entries;
}

bool HasRecoveryArtifacts() {
    for (const std::string_view suffix : {".pending", ".staging", ".previous"}) {
        const auto exists = Exists(BackupPath(suffix));
        if (!exists || *exists) {
            return true;
        }
    }
    return false;
}

bool HasPublishedBackup() {
    const auto exists = Exists(BackupPath());
    return !exists || *exists;
}

// Reverses only the files named in the journal, using the pre-import copy in the pending folder.
// The pending folder stays until every file is restored, so an interrupted rollback can retry.
bool ReversePending(const Location& live) {
    const auto pending = BackupAt(".pending");
    const auto snapshot = ReadFiles(pending);
    if (!snapshot) {
        LOG_ERROR(Config, "Could not read the pending settings import copy");
        return false;
    }
    const auto manifest_text = ReadFile(pending.root / SnapshotManifestFile);
    if (!manifest_text) {
        LOG_ERROR(Config, "The pending settings import snapshot is incomplete");
        return false;
    }
    const auto manifest = UnpackSnapshot(*manifest_text);
    if (!manifest || manifest->size() != snapshot->size()) {
        LOG_ERROR(Config, "The pending settings import snapshot is incomplete or damaged");
        return false;
    }
    for (const auto& [name, entry] : *manifest) {
        const auto found = snapshot->find(name);
        if (found == snapshot->end() || found->second.size() != entry.size ||
            Checksum(found->second) != entry.checksum) {
            LOG_ERROR(Config, "The pending settings import snapshot for {} is incomplete", name);
            return false;
        }
    }
    const auto target_text = ReadFile(pending.root / TargetListFile);
    if (!target_text) {
        LOG_ERROR(Config, "Could not read the pending settings import journal");
        return false;
    }
    const auto targets = UnpackTargets(*target_text);
    if (!targets) {
        LOG_ERROR(Config, "The pending settings import journal is damaged");
        return false;
    }
    for (const auto& name : *targets) {
        const auto original = snapshot->find(name);
        if (original == snapshot->end()) {
            continue;
        }
        const auto path = live.PathOf(name);
        if (path.empty()) {
            LOG_ERROR(Config, "Could not restore {} while rolling back the import", name);
            return false;
        }
        if (const auto live_contents = ReadFile(path);
            live_contents && *live_contents == original->second) {
            continue;
        }
        if (!WriteFile(path, original->second)) {
            LOG_ERROR(Config, "Could not restore {} while rolling back the import", name);
            return false;
        }
    }
    for (const auto& name : *targets) {
        if (snapshot->contains(name)) {
            continue;
        }
        const auto path = live.PathOf(name);
        if (path.empty()) {
            return false;
        }
        std::error_code ec;
        fs::remove(path, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            LOG_ERROR(Config, "Could not remove {} while rolling back the import: {}", name,
                      ec.message());
            return false;
        }
    }
    for (const auto& name : *targets) {
        const auto path = live.PathOf(name);
        if (path.empty()) {
            continue;
        }
        auto temporary = path;
        temporary += ".import.tmp";
        std::error_code ec;
        fs::remove(temporary, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            LOG_WARNING(Config, "Could not remove temporary settings file {}: {}",
                        Common::FS::PathToUTF8String(temporary), ec.message());
        }
    }
    return true;
}

// Finishes or reverses an uncommitted import and keeps the previous Undo copy active.
bool RecoverLocked() {
    const auto live = Live();
    const auto pending = BackupPath(".pending");
    const auto published = BackupPath();
    const auto previous = BackupPath(".previous");
    const auto staging = BackupPath(".staging");
    const auto pending_exists = Exists(pending);
    const auto published_exists = Exists(published);
    const auto previous_exists = Exists(previous);
    const auto staging_exists = Exists(staging);
    if (!pending_exists || !published_exists || !previous_exists || !staging_exists) {
        return false;
    }
    bool cleanup_staging = *staging_exists;
    if (*pending_exists) {
        if (!ReversePending(live)) {
            return false;
        }
        std::error_code ec;
        if (*staging_exists) {
            fs::remove_all(staging, ec);
            if (ec) {
                LOG_ERROR(Config, "Could not clear the settings import staging copy: {}",
                          ec.message());
                return false;
            }
        }
        // Retire the journal atomically before deleting it. A crash during cleanup then leaves
        // only a staging folder, which is never replayed as a recovery snapshot.
        fs::rename(pending, staging, ec);
        if (ec) {
            LOG_ERROR(Config, "Could not retire the recovered settings import: {}", ec.message());
            return false;
        }
        cleanup_staging = true;
        LOG_INFO(Config, "Rolled back an interrupted settings import");
    }
    if (!*published_exists && *previous_exists) {
        std::error_code ec;
        fs::rename(previous, published, ec);
        if (ec) {
            LOG_ERROR(Config, "Could not restore the previous settings copy: {}", ec.message());
            return false;
        }
    } else if (*published_exists && *previous_exists) {
        std::error_code ec;
        fs::remove_all(previous, ec);
        if (ec) {
            LOG_WARNING(Config, "Could not remove the superseded settings copy: {}", ec.message());
        }
    }
    if (cleanup_staging) {
        std::error_code ec;
        fs::remove_all(staging, ec);
        if (ec) {
            LOG_WARNING(Config, "Could not remove the stale settings import staging copy: {}",
                        ec.message());
        }
    }
    return true;
}

bool CommitPending() {
    const auto published = BackupPath();
    const auto pending = BackupPath(".pending");
    const auto previous = BackupPath(".previous");
    const auto published_exists = Exists(published);
    if (!published_exists) {
        return false;
    }
    std::error_code ec;
    if (*published_exists) {
        fs::remove_all(previous, ec);
        if (ec) {
            LOG_ERROR(Config, "Could not clear the old settings copy: {}", ec.message());
            return false;
        }
        fs::rename(published, previous, ec);
        if (ec) {
            LOG_ERROR(Config, "Could not move the old settings copy aside: {}", ec.message());
            return false;
        }
    }
    fs::rename(pending, published, ec);
    if (ec) {
        LOG_ERROR(Config, "Could not publish the imported settings copy: {}", ec.message());
        if (*published_exists) {
            std::error_code restore_ec;
            fs::rename(previous, published, restore_ec);
            if (restore_ec) {
                LOG_ERROR(Config, "Could not put the old settings copy back: {}",
                          restore_ec.message());
            }
        }
        return false;
    }
    if (*published_exists) {
        std::error_code cleanup_ec;
        fs::remove_all(previous, cleanup_ec);
        if (cleanup_ec) {
            LOG_WARNING(Config, "Could not remove the superseded settings copy: {}",
                        cleanup_ec.message());
        }
    }
    return true;
}

} // namespace

std::optional<Bundle> Collect() {
    using Common::FS::EdenPath;
    Bundle bundle;
    bundle.manifest.build = Common::g_build_fullname;
    while (!bundle.manifest.build.empty() && bundle.manifest.build.back() == ' ') {
        bundle.manifest.build.pop_back();
    }
    bundle.manifest.revision = Common::g_scm_rev;
    bundle.manifest.os = ThisOs;
    bundle.manifest.created = Now();
    bundle.manifest.data_dir = Slashes(Common::FS::GetEdenPathString(EdenPath::EdenDir));
    bundle.manifest.config_dir = Slashes(Common::FS::GetEdenPathString(EdenPath::ConfigDir));
    bundle.manifest.cache_dir = Slashes(Common::FS::GetEdenPathString(EdenPath::CacheDir));
    auto files = ReadFiles(Live());
    if (!files) {
        return std::nullopt;
    }
    bundle.files = std::move(*files);
    for (auto& [name, contents] : bundle.files) {
        if (IsIni(name)) {
            auto ini = LoadIni(contents);
            if (RemoveSecrets(*ini)) {
                contents = SaveIni(*ini);
            }
        }
    }
    return bundle;
}

Files Pack(const Bundle& bundle) {
    const auto& manifest = bundle.manifest;
    CSimpleIniA ini;
    ini.SetUnicode(true);
    ini.SetSpaces(false);
    ini.SetLongValue("Lichii", "format_version", manifest.format_version);
    ini.SetValue("Lichii", "build", manifest.build.c_str());
    ini.SetValue("Lichii", "revision", manifest.revision.c_str());
    ini.SetValue("Lichii", "os", manifest.os.c_str());
    ini.SetValue("Lichii", "created", manifest.created.c_str());
    ini.SetValue("Paths", "data_dir", manifest.data_dir.c_str());
    ini.SetValue("Paths", "config_dir", manifest.config_dir.c_str());
    ini.SetValue("Paths", "cache_dir", manifest.cache_dir.c_str());
    Files entries = bundle.files;
    entries[ManifestFile] = SaveIni(ini);
    return entries;
}

Opened Unpack(const Files& entries) {
    Opened opened;
    const auto found = entries.find(ManifestFile);
    if (found == entries.end()) {
        opened.error = OpenError::NotSettingsFile;
        return opened;
    }
    const auto ini = LoadIni(found->second);
    auto& manifest = opened.manifest;
    manifest.format_version = static_cast<int>(ini->GetLongValue("Lichii", "format_version", 0));
    manifest.build = ini->GetValue("Lichii", "build", "");
    manifest.revision = ini->GetValue("Lichii", "revision", "");
    manifest.os = ini->GetValue("Lichii", "os", "");
    manifest.created = ini->GetValue("Lichii", "created", "");
    manifest.data_dir = ini->GetValue("Paths", "data_dir", "");
    manifest.config_dir = ini->GetValue("Paths", "config_dir", "");
    manifest.cache_dir = ini->GetValue("Paths", "cache_dir", "");
    if (manifest.format_version <= 0) {
        opened.error = OpenError::NotSettingsFile;
        return opened;
    }
    if (manifest.format_version > FormatVersion) {
        opened.error = OpenError::NewerFormat;
        return opened;
    }
    Bundle bundle{manifest, {}};
    for (const auto& [name, contents] : entries) {
        if (IsSettingsFile(name)) {
            bundle.files.emplace(name, contents);
        }
    }
    opened.bundle = std::move(bundle);
    return opened;
}

ImportPlan Plan(const Bundle& bundle) {
    ImportPlan plan;
    const PathRules rules{bundle.manifest};
    const auto config_dir = ConfigDir();
    const auto here = LoadIni(ReadFile(config_dir / GlobalFile).value_or(std::string{}));
    for (const auto& [name, contents] : bundle.files) {
        std::string written = contents;
        if (IsIni(name)) {
            auto ini = LoadIni(contents);
            const bool global = name == GlobalFile;
            bool changed = MapPaths(*ini, name, rules, global ? here.get() : nullptr, plan);
            if (global) {
                changed |= RemoveSecrets(*ini);
                for (const auto& [section, key] : Entries(*here)) {
                    if (IsSecret(key)) {
                        ini->SetValue(section.c_str(), key.c_str(),
                                      here->GetValue(section.c_str(), key.c_str(), ""));
                        changed = true;
                    }
                }
            }
            if (changed) {
                written = SaveIni(*ini);
            }
        }
        std::error_code ec;
        if (name == GlobalFile) {
            plan.global = true;
        } else if (name == SwitchesFile) {
            plan.switches = true;
        } else if (name.starts_with("custom/")) {
            ++plan.games;
            plan.games_replaced += fs::exists(config_dir / U8Path(name), ec) ? 1 : 0;
        } else {
            ++plan.input_profiles;
        }
        plan.files.emplace(name, std::move(written));
    }
    return plan;
}

bool RecoverInterruptedImport() {
    if (!HasRecoveryArtifacts()) {
        return true;
    }
    const auto config = ConfigDir();
    Common::FS::FileLock lock(config / LockFile, std::chrono::milliseconds{10000});
    if (!lock.Held()) {
        LOG_ERROR(Config, "Could not lock settings to recover an interrupted import");
        return false;
    }
    return RecoverLocked();
}

bool Apply(const ImportPlan& plan) {
    const auto config = ConfigDir();
    std::error_code ec;
    fs::create_directories(config, ec);
    if (ec) {
        LOG_ERROR(Config, "Could not create the settings directory: {}", ec.message());
        return false;
    }
    Common::FS::FileLock lock(config / LockFile);
    if (!lock.Held()) {
        LOG_ERROR(Config, "Could not lock settings for the import");
        return false;
    }
    if (!RecoverLocked()) {
        LOG_ERROR(Config, "Could not recover the previous settings state; nothing was imported");
        return false;
    }
    const auto live = Live();
    // Every current settings file goes into the copy, or nothing is imported.
    const auto current = ReadFiles(live);
    if (!current) {
        LOG_ERROR(Config, "Could not keep a copy of the current settings; nothing was imported");
        return false;
    }
    const auto resolved = ResolvePlan(live, *current, plan.files);
    if (!resolved) {
        LOG_ERROR(Config, "Could not prepare the settings import; nothing was imported");
        return false;
    }
    const auto staging = BackupAt(".staging");
    const auto pending = BackupAt(".pending");
    fs::remove_all(staging.root, ec);
    if (ec) {
        LOG_ERROR(Config, "Could not clear the settings import staging copy: {}", ec.message());
        return false;
    }
    if (!fs::create_directory(staging.root, ec)) {
        LOG_ERROR(Config, "Could not keep a copy of the current settings; nothing was imported");
        return false;
    }
    MakePrivate(staging.root, true);
    bool staged = WriteFiles(staging, *current) &&
                  WriteFile(staging.root / SnapshotManifestFile, PackSnapshot(*current)) &&
                  WriteFile(staging.root / TargetListFile, PackTargets(*resolved));
    if (!staged) {
        LOG_ERROR(Config, "Could not keep a copy of the current settings; nothing was imported");
        fs::remove_all(staging.root, ec);
        return false;
    }
    fs::rename(staging.root, pending.root, ec);
    if (ec) {
        LOG_ERROR(Config, "Could not publish the settings import journal: {}", ec.message());
        fs::remove_all(staging.root, ec);
        return false;
    }
    if (!WriteResolved(live, *resolved)) {
        LOG_ERROR(Config, "Could not write the imported settings; rolling back");
        if (!RecoverLocked()) {
            LOG_ERROR(Config,
                      "Could not roll back the import now; recovery files were kept for restart");
        }
        return false;
    }
    if (!CommitPending()) {
        LOG_ERROR(Config, "Could not commit the imported settings; rolling back");
        if (!RecoverLocked()) {
            LOG_ERROR(Config,
                      "Could not roll back the import now; recovery files were kept for restart");
        }
        return false;
    }
    LOG_INFO(Config, "Imported {} settings files; the previous ones are in {}", plan.files.size(),
             Common::FS::PathToUTF8String(Backup().root));
    return true;
}

bool HasBackup() {
    std::error_code ec;
    return fs::is_directory(BackupPath(), ec) || fs::is_directory(BackupPath(".previous"), ec);
}

bool RestoreBackup() {
    if (!HasRecoveryArtifacts() && !HasPublishedBackup()) {
        return false;
    }
    const auto config = ConfigDir();
    Common::FS::FileLock lock(config / LockFile);
    if (!lock.Held()) {
        LOG_ERROR(Config, "Could not lock settings for Undo");
        return false;
    }
    if (!RecoverLocked()) {
        LOG_ERROR(Config, "Could not recover the previous settings state; nothing was undone");
        return false;
    }
    if (!HasBackup()) {
        return false;
    }
    const auto live = Live();
    const auto files = ReadFiles(Backup());
    if (!files) {
        return false;
    }
    // The copy's files go back first, then the files the import added leave, so a failed write
    // leaves every setting in place.
    if (!RestoreAll(live, *files)) {
        return false;
    }
    std::error_code ec;
    fs::remove_all(Backup().root, ec);
    if (ec) {
        LOG_WARNING(Config, "Could not remove the restored settings copy: {}", ec.message());
    }
    LOG_INFO(Config, "Restored the {} settings files from before the import", files->size());
    return true;
}

} // namespace FrontendCommon::SettingsTransfer
