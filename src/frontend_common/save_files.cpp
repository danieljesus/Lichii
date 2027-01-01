// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include "common/fs/file.h"
#include "common/fs/host_path.h"
#include "common/fs/path_util.h"
#include "common/fs/symlink.h"
#include "common/logging.h"
#include "common/string_util.h"
#include "core/file_sys/savedata_factory.h"
#include "frontend_common/save_files.h"

namespace FrontendCommon::SaveFiles {

namespace fs = std::filesystem;
using Common::FS::NativePath;
using Common::FS::PathUsage;

namespace {

constexpr std::size_t OwnerDigits = 32;
constexpr std::string_view JournalSuffix = ".json";

std::function<void(std::string_view)> step_hook;
std::function<int(const fs::path&, bool)> sync_hook;

std::string Text(const fs::path& path) {
    return Common::FS::PathToUTF8String(path);
}

fs::path Host(const fs::path& path) {
    return NativePath(path, PathUsage::Tree);
}

/// The name in upper case if it is a hex number of this many digits, else empty.
std::string HexName(const fs::path& path, std::size_t digits) {
    const auto name = path.filename().native();
    if (name.size() != digits) {
        return {};
    }
    std::string hex;
    for (const auto c : name) {
        const bool digit = c >= '0' && c <= '9';
        const bool lower = c >= 'a' && c <= 'f';
        if (!digit && !lower && !(c >= 'A' && c <= 'F')) {
            return {};
        }
        hex += static_cast<char>(lower ? c - ('a' - 'A') : c);
    }
    return hex;
}

u64 ParseTitle(std::string_view hex) {
    u64 title{};
    std::from_chars(hex.data(), hex.data() + hex.size(), title, 16);
    return title;
}

/// The two layouts of the save directory write a profile's bytes in opposite order.
std::string Reversed(std::string_view hex) {
    std::string out;
    for (std::size_t i = hex.size(); i >= 2; i -= 2) {
        out += hex.substr(i - 2, 2);
    }
    return out;
}

template <typename F>
void ForEachFolder(const fs::path& parent, F&& visit) {
    std::error_code ec;
    for (fs::directory_iterator it(parent, ec), end; !ec && it != end; it.increment(ec)) {
        if (std::error_code type_ec; it->is_directory(type_ec)) {
            visit(it->path());
        }
    }
}

bool Exists(const fs::path& path) {
    std::error_code ec;
    return fs::exists(fs::symlink_status(NativePath(path), ec));
}

void RemoveAll(const fs::path& path) {
    std::error_code ec;
    const auto host = Host(path);
    fs::remove_all(host, ec);
    if (!ec) {
        return;
    }
    // Windows keeps read-only files.
    std::error_code walk;
    for (fs::recursive_directory_iterator it(host, walk), end; !walk && it != end;
         it.increment(walk)) {
        std::error_code type;
        if (!it->is_symlink(type) && !type) {
            fs::permissions(it->path(), fs::perms::owner_all, fs::perm_options::add, ec);
        }
    }
    fs::remove_all(host, ec);
    if (ec) {
        LOG_WARNING(Frontend, "Could not remove '{}': {}", Text(path), ec.message());
    }
}

bool Rename(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::rename(Host(from), Host(to), ec);
    if (ec) {
        LOG_ERROR(Frontend, "Could not rename '{}' to '{}': {}", Text(from), Text(to),
                  ec.message());
    }
    return !ec;
}

fs::path Sibling(const fs::path& live, std::string_view suffix) {
    auto name = fs::path{"."};
    name += live.filename();
    name += suffix;
    auto path = live.parent_path() / name;
    for (int number = 2; Exists(path); ++number) {
        path.replace_filename(name);
        path += fmt::format("-{}", number);
    }
    return path;
}

bool IsUtf8(const std::string& text) {
    const auto json =
        nlohmann::json(text).dump(-1, ' ', false, nlohmann::json::error_handler_t::ignore);
    return nlohmann::json::parse(json).get<std::string>() == text;
}

fs::path JournalFolder(const fs::path& state) {
    return state / "unfinished";
}

struct Journal {
    SaveKey key;
    fs::path live;
    fs::path staging;
    fs::path old;
    fs::path backup;
    Tree current;
    /// The old save turned out to be what the backup holds. Before that it must not go.
    bool checked = false;
    bool remove = false;
};

nlohmann::json ToJson(const Tree& tree) {
    auto files = nlohmann::json::array();
    for (const auto& file : tree.files) {
        files.push_back({file.path, file.size, file.modified});
    }
    return {{"files", std::move(files)}, {"folders", tree.folders}};
}

std::optional<Journal> ReadJournal(const fs::path& path) {
    const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read,
                                  Common::FS::FileType::BinaryFile};
    if (!file.IsOpen()) {
        return std::nullopt;
    }
    const auto json = nlohmann::json::parse(file.ReadString(file.GetSize()), nullptr, false);
    const auto text = [&json](const char* key) -> std::string {
        const auto it = json.find(key);
        return it != json.end() && it->is_string() ? it->get<std::string>() : std::string{};
    };
    if (!json.is_object() || text("live").empty() || text("staging").empty() ||
        text("old").empty()) {
        return std::nullopt;
    }
    Tree current;
    bool checked = false;
    try {
        checked = json.at("checked");
        current.folders = json.at("current").at("folders");
        for (const auto& entry : json.at("current").at("files")) {
            current.files.push_back(
                {entry.at(0).get<std::string>(), entry.at(1).get<u64>(), entry.at(2).get<s64>()});
        }
    } catch (...) {
        LOG_WARNING(Frontend, "Incomplete save change record '{}'", Text(path));
    }
    return Journal{
        .key = {ParseTitle(text("title")), text("owner")},
        .live = FromUtf8(text("live")),
        .staging = FromUtf8(text("staging")),
        .old = FromUtf8(text("old")),
        .backup = FromUtf8(text("backup")),
        .current = std::move(current),
        .checked = checked,
        .remove = text("action") == "remove",
    };
}

bool MarkChecked(const fs::path& path) {
    Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read,
                            Common::FS::FileType::BinaryFile};
    auto json = nlohmann::json::parse(file.ReadString(file.GetSize()), nullptr, false);
    if (!json.is_object()) {
        return false;
    }
    json["checked"] = true;
    file.Close();
    return WriteDurably(path, json.dump());
}

/// True once the save is whole and in its place, and nothing is left beside it.
bool RepairOne(const fs::path& state, const fs::path& path, const Journal& journal) {
    std::error_code ec;
    if (!fs::is_directory(NativePath(journal.live.parent_path()), ec)) {
        // The drive with the saves is not there now.
        return false;
    }
    const bool has_old = Exists(journal.old);
    const bool has_new = Exists(journal.staging);
    bool has_live = Exists(journal.live);
    LOG_WARNING(Frontend, "Finishing a stopped save change of '{}': live={} new={} old={}",
                Text(journal.live), has_live, has_new, has_old);

    bool in_backup = journal.checked;
    if (has_old && !in_backup) {
        Tree tree;
        in_backup = !Scan(journal.old, tree) && tree.files == journal.current.files &&
                    tree.folders == journal.current.folders;
    }
    if (has_live && has_old && (has_new || !in_backup)) {
        // It stopped between the two renames, and something made a save since. A fresh folder
        // makes room for the real save again.
        Tree tree;
        if (!Scan(journal.live, tree) && tree.IsEmpty()) {
            RemoveAll(journal.live);
            has_live = Exists(journal.live);
        }
    }
    // Only a checked delete goes on. Half of `old` may be gone by then.
    const bool put_back = !has_live && has_old && !(journal.remove && journal.checked);
    // Nobody removes the backup between the look at it and the end of the old save.
    FileLock versions;
    if (put_back) {
        if (!Rename(journal.old, journal.live)) {
            return false;
        }
    } else if (has_old) {
        Tree tree;
        const bool had_progress = Scan(journal.old, tree) || !tree.IsEmpty();
        if (had_progress && LockVersions(state, journal.key, versions, std::chrono::seconds(3))) {
            return false;
        }
        if (had_progress && !(in_backup && Exists(journal.backup))) {
            LOG_ERROR(Frontend, "Keeping '{}': no backup has it", Text(journal.old));
            return false;
        }
    }
    // The renames must last before anything that could undo them goes.
    const auto parent = journal.live.parent_path();
    if (!Sync(parent, true)) {
        return false;
    }
    if (has_old && !put_back) {
        // A stop from here on leaves a part of it, which is no longer what the backup holds.
        if (!journal.checked && !MarkChecked(path)) {
            return false;
        }
        ReachedStep("repair removes the old save");
        RemoveAll(journal.old);
    }
    RemoveAll(journal.staging);
    if (Exists(journal.old) || Exists(journal.staging) || !Sync(parent, true)) {
        return false;
    }
    fs::remove(path, ec);
    Sync(path.parent_path(), true);
    return !ec;
}

bool IsMissing(const Journal& journal) {
    return !Exists(journal.live) && !(journal.remove && journal.checked);
}

template <typename F>
void ForEachJournal(const fs::path& state, F&& visit) {
    std::vector<fs::path> paths;
    std::error_code ec;
    for (fs::directory_iterator it(JournalFolder(state), ec), end; !ec && it != end;
         it.increment(ec)) {
        if (it->path().extension() == JournalSuffix) {
            paths.push_back(it->path());
        }
    }
    for (const auto& path : paths) {
        if (const auto journal = ReadJournal(path)) {
            visit(path, *journal);
        } else {
            LOG_ERROR(Frontend, "Unreadable save change record '{}'", Text(path));
        }
    }
}

fs::path LockPath(const fs::path& state, u64 title_id, std::string_view kind) {
    return state / "locks" / fmt::format("{:016X}.{}", BaseTitle(title_id), kind);
}

Error LockError(FileLock::Outcome outcome, ErrorCode held, const fs::path& path) {
    return outcome == FileLock::Outcome::Held ? Error{held} : Error{ErrorCode::WriteFailed, path};
}

} // Anonymous namespace

bool SaveKey::IsShared() const {
    return owner.find_first_not_of('0') == std::string::npos;
}

bool Tree::IsEmpty() const {
    return std::ranges::all_of(
        files, [](const auto& file) { return file.path == FileSys::GetSaveDataSizeFileName(); });
}

fs::path StateFolder() {
    return Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir) / "save_manager";
}

std::string OwnerOf(u128 user_id) {
    return fmt::format("{:016X}{:016X}", user_id[1], user_id[0]);
}

u64 BaseTitle(u64 title_id) {
    return title_id & ~u64{0xFF};
}

bool IsGame(u64 title_id) {
    // Super Mario Odyssey has the lowest id of all games.
    return (title_id & 0x00FF'FFFF'FFFF'FFFF) >= 0x1'0000;
}

std::vector<Save> FindSaves(const fs::path& save_root) {
    const auto root = Host(save_root) / "user" / "save";
    std::map<std::pair<u64, std::string>, fs::path> found;

    const auto future_title = [&found](const fs::path& title, const std::string& owner) {
        const auto id = HexName(title, 16);
        std::error_code ec;
        if (!id.empty() && fs::is_directory(title / "0", ec)) {
            found.emplace(std::pair{ParseTitle(id), owner}, title / "0");
        }
    };
    ForEachFolder(root / "account", [&](const fs::path& profile) {
        if (const auto owner = HexName(profile, OwnerDigits); !owner.empty()) {
            ForEachFolder(profile,
                          [&](const fs::path& title) { future_title(title, Reversed(owner)); });
        }
    });
    ForEachFolder(root / "device", [&](const fs::path& title) {
        future_title(title, std::string(OwnerDigits, '0'));
    });
    const auto newer = found;
    ForEachFolder(root / "0000000000000000", [&](const fs::path& profile) {
        const auto owner = HexName(profile, OwnerDigits);
        if (owner.empty()) {
            return;
        }
        ForEachFolder(profile, [&](const fs::path& title) {
            const auto id = HexName(title, 16);
            // Lichii prefers the newer layout where both exist.
            if (!id.empty() && !newer.contains({BaseTitle(ParseTitle(id)), owner})) {
                found.emplace(std::pair{ParseTitle(id), owner}, title);
            }
        });
    });

    std::vector<Save> saves;
    saves.reserve(found.size());
    for (auto& [key, path] : found) {
        saves.push_back({{key.first, key.second}, std::move(path)});
    }
    return saves;
}

fs::path FindSave(const fs::path& save_root, const SaveKey& key) {
    for (auto& save : FindSaves(save_root)) {
        if (save.key == key ||
            (save.key.owner == key.owner && save.key.title_id == BaseTitle(key.title_id) &&
             save.path.filename() == "0")) {
            return std::move(save.path);
        }
    }
    const auto root = Host(save_root) / "user" / "save";
    // Deleting a save in the newer layout leaves the folder of its title.
    const auto newer = (key.IsShared() ? root / "device"
                                       : root / "account" / Common::ToLower(Reversed(key.owner))) /
                       fmt::format("{:016X}", BaseTitle(key.title_id));
    std::error_code ec;
    if (fs::is_directory(newer, ec)) {
        return newer / "0";
    }
    return root / "0000000000000000" / key.owner / fmt::format("{:016X}", key.title_id);
}

Error Scan(const fs::path& root, Tree& out) {
    out = {};
    const auto host = Host(root);
    std::error_code ec;
    if (!fs::is_directory(host, ec)) {
        return {ErrorCode::SaveFolderMissing, root};
    }
    fs::recursive_directory_iterator it(host, ec);
    for (const fs::recursive_directory_iterator end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        const auto status = it->symlink_status(entry_ec);
        if (entry_ec) {
            return {ErrorCode::ReadFailed, it->path()};
        }
        if (Common::FS::IsSymlink(it->path()) ||
            (!fs::is_directory(status) && !fs::is_regular_file(status))) {
            return {ErrorCode::Unsupported, it->path()};
        }
        std::string relative;
        try {
            const auto name = it->path().lexically_relative(host).generic_u8string();
            relative.assign(name.begin(), name.end());
        } catch (...) {
            return {ErrorCode::Unsupported, it->path()};
        }
        if (!IsUtf8(relative)) {
            return {ErrorCode::Unsupported, it->path()};
        }
        if (fs::is_directory(status)) {
            out.folders.push_back(std::move(relative));
            continue;
        }
        FileEntry file{.path = std::move(relative)};
        file.size = it->file_size(entry_ec);
        if (!entry_ec) {
            file.modified = ToUnixNanoseconds(it->last_write_time(entry_ec));
        }
        if (entry_ec) {
            return {ErrorCode::ReadFailed, it->path()};
        }
        out.size += file.size;
        if (file.path != FileSys::GetSaveDataSizeFileName()) {
            out.modified = std::max(out.modified, file.modified);
        }
        out.files.push_back(std::move(file));
    }
    if (ec) {
        return {ErrorCode::ReadFailed, root};
    }
    std::ranges::sort(out.files, {}, &FileEntry::path);
    std::ranges::sort(out.folders);
    return {};
}

s64 ToUnixNanoseconds(fs::file_time_type time) {
#ifdef _MSC_VER
    const auto system = std::chrono::clock_cast<std::chrono::system_clock>(time);
#else
    const auto system = fs::file_time_type::clock::to_sys(time);
#endif
    return std::chrono::duration_cast<std::chrono::nanoseconds>(system.time_since_epoch()).count();
}

fs::file_time_type FromUnixNanoseconds(s64 time) {
    // In the file clock's own steps: Windows counts from 1601, which nanoseconds can't reach.
    const std::chrono::sys_time<fs::file_time_type::duration> system{
        std::chrono::duration_cast<fs::file_time_type::duration>(std::chrono::nanoseconds{time})};
#ifdef _MSC_VER
    return std::chrono::clock_cast<std::chrono::file_clock>(system);
#else
    return std::chrono::time_point_cast<fs::file_time_type::duration>(
        fs::file_time_type::clock::from_sys(system));
#endif
}

fs::path FromUtf8(std::string_view path) {
    return fs::path{std::u8string{path.begin(), path.end()}};
}

bool IsSafeRelative(std::string_view path) {
    if (path.empty() || path.size() > 4096 || path.find('\0') != std::string_view::npos) {
        return false;
    }
#ifdef _WIN32
    if (path.find_first_of("\\:") != std::string_view::npos) {
        return false;
    }
#endif
    for (std::size_t begin = 0; begin <= path.size();) {
        const auto end = std::min(path.find('/', begin), path.size());
        const auto part = path.substr(begin, end - begin);
        if (part.empty() || part == "." || part == "..") {
            return false;
        }
        begin = end + 1;
    }
    return true;
}

bool Sync(const fs::path& path, bool folder) {
    // Some network and FUSE file systems can't sync a folder, and some folders can't be opened.
    // Backups still work there, but nothing can promise that they outlast a power cut.
    const auto unsupported = [&path, folder](int error) {
        if (!folder || (error != EINVAL && error != ENOTSUP && error != EOPNOTSUPP &&
                        error != ENOSYS && error != EACCES && error != EPERM)) {
            return false;
        }
        static std::once_flag told;
        std::call_once(told, [&path] {
            LOG_WARNING(Frontend,
                        "Folders can't be synced here, so a power cut right after a save change "
                        "may undo it: '{}'",
                        Text(path));
        });
        return true;
    };
    if (sync_hook) {
        if (const int error = sync_hook(path, folder); error != 0) {
            return unsupported(error);
        }
    }
#ifdef _WIN32
    if (folder) {
        // NTFS keeps the order of renames in its own journal.
        return true;
    }
    const auto handle = CreateFileW(NativePath(path).c_str(), GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    const bool synced = FlushFileBuffers(handle) != 0;
    CloseHandle(handle);
    return synced;
#else
    const int file = open(path.c_str(), O_RDONLY | O_CLOEXEC | (folder ? O_DIRECTORY : 0));
    if (file < 0) {
        return unsupported(errno);
    }
    int result;
    do {
        result = fsync(file);
    } while (result != 0 && errno == EINTR);
    const int error = errno;
    close(file);
    return result == 0 || unsupported(error);
#endif
}

bool SyncFolders(fs::path folder, int above) {
    std::error_code ec;
    folder = fs::absolute(folder, ec);
    if (ec) {
        return false;
    }
    for (; above >= 0; --above) {
        if (!Sync(folder, true)) {
            return false;
        }
        folder = folder.parent_path();
    }
    return true;
}

bool WriteDurably(const fs::path& path, std::string_view text) {
    auto temporary = path;
    temporary += ".new";
    {
        const Common::FS::IOFile file{temporary, Common::FS::FileAccessMode::Write,
                                      Common::FS::FileType::BinaryFile};
        if (!file.IsOpen() || file.WriteString(text) != text.size() || !file.Commit()) {
            return false;
        }
    }
    std::error_code ec;
    fs::rename(NativePath(temporary), NativePath(path), ec);
    if (ec) {
        fs::remove(NativePath(temporary), ec);
        return false;
    }
    return Sync(path.parent_path(), true);
}

FileLock::~FileLock() {
    Unlock();
}

FileLock::FileLock(FileLock&& other) noexcept : FileLock() {
    std::swap(handle, other.handle);
}

FileLock& FileLock::operator=(FileLock&& other) noexcept {
    std::swap(handle, other.handle);
    return *this;
}

FileLock::Outcome FileLock::Try(const fs::path& path, bool exclusive) {
    Unlock();
    std::error_code ec;
    fs::create_directories(NativePath(path.parent_path()), ec);
#ifdef _WIN32
    const auto file = CreateFileW(NativePath(path).c_str(), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return Outcome::Failed;
    }
    OVERLAPPED range{};
    if (!LockFileEx(file, LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0), 0,
                    1, 0, &range)) {
        const auto error = GetLastError();
        CloseHandle(file);
        return error == ERROR_LOCK_VIOLATION || error == ERROR_IO_PENDING ? Outcome::Held
                                                                          : Outcome::Failed;
    }
#else
    const int file = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
    if (file < 0) {
        return Outcome::Failed;
    }
    if (flock(file, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) != 0) {
        const int error = errno;
        close(file);
        return error == EWOULDBLOCK ? Outcome::Held : Outcome::Failed;
    }
#endif
    handle = file;
    return Outcome::Locked;
}

FileLock::Outcome FileLock::TryFor(const fs::path& path, bool exclusive,
                                   std::chrono::milliseconds wait, const std::atomic_bool* cancel) {
    const auto until = std::chrono::steady_clock::now() + wait;
    for (;;) {
        const auto outcome = Try(path, exclusive);
        if (outcome != Outcome::Held || std::chrono::steady_clock::now() >= until ||
            (cancel != nullptr && *cancel)) {
            return outcome;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

void FileLock::Unlock() {
#ifdef _WIN32
    if (handle != nullptr) {
        CloseHandle(std::exchange(handle, nullptr));
    }
#else
    if (handle >= 0) {
        close(std::exchange(handle, -1));
    }
#endif
}

Error TakeGameLock(const fs::path& state, u64 title_id, GameLock& out,
                   std::chrono::milliseconds wait, const std::atomic_bool* cancel) {
    const auto working = LockPath(state, title_id, "working");
    const auto running = LockPath(state, title_id, "running");
    if (const auto outcome = out.working.TryFor(working, true, wait, cancel);
        outcome != FileLock::Outcome::Locked) {
        return LockError(outcome, ErrorCode::Busy, working);
    }
    // Nobody else takes the second lock while the first one is held.
    out.alone = out.running.Try(running, true) == FileLock::Outcome::Locked;
    if (const auto outcome = out.running.Try(running, false);
        outcome != FileLock::Outcome::Locked) {
        out.working.Unlock();
        return LockError(outcome, ErrorCode::Busy, running);
    }
    return {};
}

Error HoldForGame(const fs::path& state, u64 title_id, GameLock& out) {
    if (const auto error = TakeGameLock(state, title_id, out, std::chrono::seconds(10))) {
        return error.code == ErrorCode::WriteFailed ? Error{} : error;
    }
    const auto error = out.alone ? RepairTitle(state, title_id) : Error{};
    out.working.Unlock();
    return error;
}

Error TakeChangeLock(const fs::path& state, u64 title_id, ChangeLock& out) {
    const auto working = LockPath(state, title_id, "working");
    const auto running = LockPath(state, title_id, "running");
    if (const auto outcome = out.working.TryFor(working, true, std::chrono::seconds(3));
        outcome != FileLock::Outcome::Locked) {
        return LockError(outcome, ErrorCode::Busy, working);
    }
    if (const auto outcome = out.running.Try(running, true); outcome != FileLock::Outcome::Locked) {
        out.working.Unlock();
        return LockError(outcome, ErrorCode::GameRunning, running);
    }
    return {};
}

Error LockVersions(const fs::path& state, const SaveKey& key, FileLock& out,
                   std::chrono::milliseconds wait, const std::atomic_bool* cancel) {
    const auto path = state / "locks" / fmt::format("{:016X}-{}.versions", key.title_id, key.owner);
    const auto outcome = out.TryFor(path, true, wait, cancel);
    if (outcome == FileLock::Outcome::Locked) {
        return {};
    }
    return {cancel != nullptr && *cancel ? ErrorCode::Cancelled : ErrorCode::Busy, path};
}

Replacement::~Replacement() {
    if (!active) {
        return;
    }
    if (Exists(old)) {
        // The save could not be put back: the record lets the next start do it.
        return;
    }
    RemoveAll(staging);
    if (!Exists(staging)) {
        std::error_code ec;
        fs::remove(journal, ec);
    }
}

bool Replacement::WriteRecord(bool checked) const {
    const nlohmann::json record{
        {"action", remove ? "remove" : "replace"},
        {"title", fmt::format("{:016X}", key.title_id)},
        {"owner", key.owner},
        {"live", Text(live)},
        {"staging", Text(staging)},
        {"old", Text(old)},
        {"backup", Text(backup)},
        {"current", ToJson(current)},
        {"checked", checked},
    };
    return WriteDurably(journal, record.dump());
}

Error Replacement::Begin(const fs::path& state, const Save& save, const fs::path& backup_,
                         const Tree& current_, bool remove_) {
    std::error_code ec;
    backup = backup_;
    key = save.key;
    current = current_;
    live = Host(save.path);
    remove = remove_;
    if (Exists(live)) {
        // A save linked to Ryujinx changes in Ryujinx's folder, and the link stays.
        live = fs::canonical(live, ec);
        if (ec) {
            return {ErrorCode::SaveFolderMissing, save.path};
        }
    } else {
        const auto parent = live.parent_path();
        int missing = 0;
        for (auto at = parent; at.has_relative_path() && !Exists(at); at = at.parent_path()) {
            ++missing;
        }
        fs::create_directories(parent, ec);
        if (ec) {
            return {ErrorCode::WriteFailed, save.path};
        }
        if (missing > 0 && !SyncFolders(parent, missing)) {
            for (auto at = parent; missing > 0; --missing, at = at.parent_path()) {
                fs::remove(at, ec);
            }
            return {ErrorCode::WriteFailed, save.path};
        }
    }
    staging = Sibling(live, ".lichii-new");
    old = Sibling(live, ".lichii-old");
    journal = JournalFolder(state) /
              fmt::format("{:016X}-{}{}", save.key.title_id, save.key.owner, JournalSuffix);
    if (Exists(journal)) {
        return {ErrorCode::Unfinished, save.path};
    }

    fs::create_directories(NativePath(journal.parent_path()), ec);
    if (!SyncFolders(state, 1) || !WriteRecord(false)) {
        return {ErrorCode::WriteFailed, journal};
    }
    active = true;
    ReachedStep("recorded");
    if (!remove && !fs::create_directory(staging, ec)) {
        return {ErrorCode::WriteFailed, staging};
    }
    return {};
}

Error Replacement::PutBack(const Error& error) {
    if (Exists(old) && !Rename(old, live)) {
        return {ErrorCode::Unfinished, live};
    }
    if (!Sync(live.parent_path(), true)) {
        // The disk may still have any of the renames: the record stays for the next start.
        active = false;
    }
    return error;
}

Error Replacement::Commit() {
    const auto parent = live.parent_path();
    if (Exists(live)) {
        if (!Rename(live, old)) {
            return {ErrorCode::SaveInUse, live};
        }
        ReachedStep("moved the old save");
        // Nobody finds the save under its new name, so what is there now stays the same.
        Tree tree;
        if (const auto error = Scan(old, tree); error || tree != current) {
            return PutBack(error ? error : Error{ErrorCode::SaveChanged, live});
        }
        if (!WriteRecord(true)) {
            return PutBack({ErrorCode::WriteFailed, journal});
        }
        ReachedStep("checked the old save");
    } else if (!current.files.empty()) {
        return {ErrorCode::SaveChanged, live};
    }
    if (!remove && !Rename(staging, live)) {
        return PutBack({ErrorCode::WriteFailed, live});
    }
    if (!Sync(parent, true)) {
        if (!remove && !Rename(live, staging)) {
            return {ErrorCode::Unfinished, live};
        }
        return PutBack({ErrorCode::WriteFailed, live});
    }
    ReachedStep("swapped");
    active = false;
    RemoveAll(old);
    ReachedStep("removed the old save");
    // What could not be removed yet goes at the next start.
    if (!Exists(old) && Sync(parent, true)) {
        std::error_code ec;
        fs::remove(journal, ec);
    }
    return {};
}

std::vector<u64> Repair(const fs::path& state) {
    std::vector<u64> unfinished;
    ForEachJournal(state, [&](const fs::path& path, const Journal& journal) {
        ReachedStep("found a record");
        ChangeLock lock;
        if (TakeChangeLock(state, journal.key.title_id, lock)) {
            return;
        }
        // Another window may have finished this change and stopped in a new one meanwhile.
        const auto now = ReadJournal(path);
        if (now && !RepairOne(state, path, *now) && IsMissing(*now)) {
            unfinished.push_back(now->key.title_id);
        }
    });
    return unfinished;
}

Error RepairTitle(const fs::path& state, u64 title_id) {
    Error error;
    ForEachJournal(state, [&](const fs::path& path, const Journal& journal) {
        if (BaseTitle(journal.key.title_id) == BaseTitle(title_id) &&
            !RepairOne(state, path, journal) && IsMissing(journal)) {
            error = {ErrorCode::Unfinished, journal.live};
        }
    });
    return error;
}

void SetStepHookForTest(std::function<void(std::string_view step)> hook) {
    step_hook = std::move(hook);
}

void SetSyncHookForTest(std::function<int(const fs::path& path, bool folder)> hook) {
    sync_hook = std::move(hook);
}

void ReachedStep(std::string_view step) {
    if (step_hook) {
        step_hook(step);
    }
}

} // namespace FrontendCommon::SaveFiles
