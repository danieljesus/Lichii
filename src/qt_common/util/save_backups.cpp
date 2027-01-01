// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <charconv>
#include <span>
#include <system_error>

#include <QBuffer>
#include <QDateTime>
#include <QFile>
#include <QTimeZone>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <quazip.h>
#include <quazipfile.h>

#include "common/fs/file.h"
#include "common/fs/host_path.h"
#include "common/fs/path_util.h"
#include "common/fs/symlink.h"
#include "common/logging.h"
#include "common/random.h"
#include "common/scope_exit.h"
#include "qt_common/util/save_archive.h"
#include "qt_common/util/save_backups.h"

namespace QtCommon::SaveBackups {

namespace fs = std::filesystem;
namespace Files = FrontendCommon::SaveFiles;
using Common::FS::IOFile;
using Common::FS::NativePath;
using Common::FS::PathUsage;
using Cancel = const std::atomic_bool*;

namespace {

constexpr qint64 MaxListSize = 64 * 1024 * 1024;
constexpr u64 SpareRoom = 1024 * 1024;
constexpr std::string_view WorkPrefix = ".work-";
const QString ListName = QStringLiteral("backup.json");
const QString SaveFolder = QStringLiteral("save/");

constexpr std::array KindNames{
    std::pair{Kind::BeforePlay, std::string_view{"before-play"}},
    std::pair{Kind::AfterPlay, std::string_view{"after-play"}},
    std::pair{Kind::Manual, std::string_view{"manual"}},
    std::pair{Kind::BeforeRestore, std::string_view{"before-restore"}},
    std::pair{Kind::BeforeDelete, std::string_view{"before-delete"}},
    std::pair{Kind::Synced, std::string_view{"synced"}},
};

std::string_view NameOf(Kind kind) {
    return std::ranges::find(KindNames, kind, &decltype(KindNames)::value_type::first)->second;
}

bool Exists(const fs::path& path) {
    std::error_code ec;
    return fs::exists(fs::symlink_status(NativePath(path), ec));
}

s64 Now() {
    return QDateTime::currentMSecsSinceEpoch();
}

bool IsCancelled(Cancel cancel) {
    return cancel != nullptr && cancel->load(std::memory_order_relaxed);
}

/// A save's files with their SHA-256, in the order of `tree.files`.
struct Contents {
    Tree tree;
    std::vector<std::string> hashes;

    std::string Fingerprint() const {
        Sha256 sha;
        for (const auto& folder : tree.folders) {
            sha.Add(folder);
        }
        for (std::size_t i = 0; i < hashes.size(); ++i) {
            sha.Add(tree.files[i].path);
            sha.Add(hashes[i]);
        }
        return sha.Hex();
    }
};

struct Stored {
    Version version;
    Contents contents;
};

fs::path VersionsOf(const Folders& folders, const SaveKey& key) {
    return folders.backups / fmt::format("{:016X}", key.title_id) / key.owner;
}

fs::path ArchiveOf(const Folders& folders, const SaveKey& key, const std::string& id) {
    return VersionsOf(folders, key) / (id + ".zip");
}

fs::path NoteOf(const Folders& folders, const SaveKey& key, const std::string& id) {
    return VersionsOf(folders, key) / (id + ".json");
}

/// "000012-20261231T134205Z-after-play"
struct Id {
    u64 number = 0;
    s64 created = 0;
    Kind kind = Kind::Manual;
};

std::optional<Id> ParseId(std::string_view id) {
    const auto first = id.find('-');
    const auto second = first == std::string_view::npos ? first : id.find('-', first + 1);
    if (second == std::string_view::npos) {
        return std::nullopt;
    }
    Id out;
    const auto parsed = std::from_chars(id.data(), id.data() + first, out.number);
    if (parsed.ec != std::errc{} || parsed.ptr != id.data() + first) {
        return std::nullopt;
    }
    auto time = QDateTime::fromString(Text(id.substr(first + 1, second - first - 1)),
                                      QStringLiteral("yyyyMMdd'T'HHmmss'Z'"));
    const auto kind = std::ranges::find(KindNames, id.substr(second + 1),
                                        &decltype(KindNames)::value_type::second);
    if (!time.isValid() || kind == KindNames.end()) {
        return std::nullopt;
    }
    time.setTimeZone(QTimeZone::UTC);
    out.created = time.toMSecsSinceEpoch();
    out.kind = kind->first;
    return out;
}

/// The ids of a save's versions, the newest first.
std::vector<std::string> Ids(const Folders& folders, const SaveKey& key) {
    std::vector<std::pair<u64, std::string>> found;
    std::error_code ec;
    for (fs::directory_iterator it(NativePath(VersionsOf(folders, key), PathUsage::Tree), ec), end;
         !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".zip") {
            continue;
        }
        auto id = Common::FS::PathToUTF8String(it->path().stem());
        if (const auto parsed = ParseId(id)) {
            found.emplace_back(parsed->number, std::move(id));
        }
    }
    std::ranges::sort(found, std::greater{});
    std::vector<std::string> ids;
    for (auto& [number, id] : found) {
        ids.push_back(std::move(id));
    }
    return ids;
}

void ReadNote(const fs::path& path, Version& version) {
    if (!Exists(path)) {
        return;
    }
    const IOFile file{path, Common::FS::FileAccessMode::Read, Common::FS::FileType::BinaryFile};
    const auto json = nlohmann::json::parse(file.ReadString(file.GetSize()), nullptr, false);
    try {
        version.name = json.at("name");
        version.pinned = json.at("pinned");
    } catch (...) {
        LOG_WARNING(Frontend, "Unreadable save backup note '{}'",
                    Common::FS::PathToUTF8String(path));
    }
}

/// Without a key the save can be any. Whoever asks then checks the contents.
bool ReadList(QuaZip& zip, const SaveKey* key, Stored& out) {
    QuaZipFile file(&zip);
    if (!zip.goToFirstFile() || zip.getCurrentFileName() != ListName ||
        !file.open(QIODevice::ReadOnly) || file.usize() > MaxListSize) {
        return false;
    }
    const auto data = file.readAll();
    file.close();
    if (file.getZipError() != UNZ_OK) {
        return false;
    }
    const auto json = nlohmann::json::parse(data.begin(), data.end(), nullptr, false);
    try {
        if (json.at("format") != 1 ||
            (key && (json.at("title") != fmt::format("{:016X}", key->title_id) ||
                     json.at("owner") != key->owner))) {
            return false;
        }
        auto& version = out.version;
        auto& tree = out.contents.tree;
        version.created = json.at("created");
        version.name = json.at("name");
        version.pinned = json.at("pinned");
        for (const auto& folder : json.at("folders")) {
            tree.folders.push_back(folder);
        }
        for (const auto& entry : json.at("files")) {
            auto& added = tree.files.emplace_back();
            added.path = entry.at("path");
            added.size = entry.at("size");
            added.modified = entry.at("modified");
            tree.size += added.size;
            out.contents.hashes.push_back(entry.at("sha256"));
        }
        tree.modified = json.at("saved");
        const auto safe = [](const std::string& path) { return Files::IsSafeRelative(path); };
        if (!std::ranges::all_of(tree.folders, safe) ||
            !std::ranges::all_of(tree.files, safe, &Files::FileEntry::path) ||
            !std::ranges::is_sorted(tree.files, std::less_equal{}, &Files::FileEntry::path)) {
            return false;
        }
        version.saved = tree.modified / 1'000'000;
        version.size = tree.size;
        version.files = static_cast<u32>(tree.files.size());
        version.contents = out.contents.Fingerprint();
        return json.at("contents") == version.contents;
    } catch (...) {
        return false;
    }
}

Stored ReadStored(const Folders& folders, const SaveKey& key, const std::string& id) {
    Stored stored;
    const auto path = ArchiveOf(folders, key, id);
    QuaZip zip(PathText(path));
    if (!zip.open(QuaZip::mdUnzip) || !ReadList(zip, &key, stored)) {
        stored = {};
        stored.version.damaged = true;
    }
    const auto parsed = ParseId(id);
    stored.version.id = id;
    stored.version.kind = parsed ? parsed->kind : Kind::Manual;
    if (stored.version.damaged && parsed) {
        stored.version.created = parsed->created;
    }
    std::error_code ec;
    stored.version.archive_size = fs::file_size(NativePath(path), ec);
    if (ec) {
        stored.version.archive_size = 0;
    }
    ReadNote(NoteOf(folders, key, id), stored.version);
    return stored;
}

/// The names of the work folders of one save start with this. A number follows.
std::string WorkName(const SaveKey& key) {
    return fmt::format("{}{:016X}-{}-", WorkPrefix, key.title_id, key.owner);
}

/// The number for a copy that is about to be taken. Copies of one save are never taken at the same
/// time, but an earlier one may still be waiting in its work folder to become a version.
u64 NextNumber(const Folders& folders, const SaveKey& key) {
    u64 last = 0;
    std::error_code ec;
    const auto prefix = WorkName(key);
    for (fs::directory_iterator it(NativePath(folders.backups, PathUsage::Tree), ec), end;
         !ec && it != end; it.increment(ec)) {
        const auto name = Common::FS::PathToUTF8String(it->path().filename());
        u64 number = 0;
        if (name.starts_with(prefix) &&
            std::from_chars(name.data() + prefix.size(), name.data() + name.size(), number).ec ==
                std::errc{}) {
            last = std::max(last, number);
        }
    }
    // Read after the work folders: a copy leaves its work folder only once it is a version.
    if (const auto ids = Ids(folders, key); !ids.empty()) {
        last = std::max(last, ParseId(ids.front())->number);
    }
    return last + 1;
}

std::optional<Stored> LatestStored(const Folders& folders, const SaveKey& key) {
    for (const auto& id : Ids(folders, key)) {
        if (auto stored = ReadStored(folders, key, id); !stored.version.damaged) {
            return stored;
        }
    }
    return std::nullopt;
}

Error CheckRoom(const fs::path& folder, u64 needed) {
    std::error_code ec;
    const auto space = fs::space(NativePath(folder), ec);
    if (!ec && space.available < needed) {
        return {ErrorCode::NoRoom, folder, needed, space.available};
    }
    return {};
}

/// Says why a write failed. A disk that filled up reads better than "could not write".
Error WriteError(const fs::path& path, u64 needed) {
    if (const auto room = CheckRoom(path.parent_path(), needed)) {
        return room;
    }
    return {ErrorCode::WriteFailed, path};
}

/// A folder in the backup folder that goes away with this object, or at the next start.
class WorkFolder final {
public:
    WorkFolder() = default;
    WorkFolder(const WorkFolder&) = delete;
    WorkFolder& operator=(const WorkFolder&) = delete;

    ~WorkFolder() {
        if (!path.empty()) {
            lock.Unlock();
            std::error_code ec;
            fs::remove_all(NativePath(path, PathUsage::Tree), ec);
        }
    }

    Error Make(const Folders& folders, const std::string& name) {
        std::error_code ec;
        if (!fs::is_directory(NativePath(folders.backups), ec)) {
            return {ErrorCode::BackupFolderMissing, folders.backups};
        }
        path = folders.backups / fmt::format("{}-{:016x}", name, Common::Random::Random64(0));
        if (lock.Try(path / "lock", true) != Files::FileLock::Outcome::Locked) {
            return {ErrorCode::WriteFailed, folders.backups};
        }
        return {};
    }

    fs::path path;

private:
    Files::FileLock lock;
};

/// A copy of a save, taken while nothing writes to it.
struct Copy {
    WorkFolder folder;
    Contents contents;
    /// Orders the versions by when they were copied, not by when they were finished.
    u64 number = 0;
    /// Milliseconds since 1970, from before the first file was read.
    s64 taken = Now();

    fs::path Files() const {
        return folder.path / "save";
    }
};

Error CopyFile(const fs::path& from, const fs::path& to, u64 size, std::string& hash,
               std::vector<u8>& buffer, Cancel cancel) {
    const IOFile in{from, Common::FS::FileAccessMode::Read, Common::FS::FileType::BinaryFile};
    if (!in.IsOpen()) {
        return {ErrorCode::ReadFailed, from};
    }
    IOFile out{to, Common::FS::FileAccessMode::Write, Common::FS::FileType::BinaryFile};
    if (!out.IsOpen()) {
        return WriteError(to, size);
    }
    Sha256 sha;
    u64 total = 0;
    for (;;) {
        if (IsCancelled(cancel)) {
            return {ErrorCode::Cancelled};
        }
        const auto read = in.ReadSpan<u8>(buffer);
        if (read == 0) {
            break;
        }
        sha.Add(buffer.data(), read);
        if (out.WriteSpan<u8>(std::span{buffer.data(), read}) != read) {
            return WriteError(to, size - std::min(total, size));
        }
        total += read;
    }
    if (in.HasError()) {
        return {ErrorCode::ReadFailed, from};
    }
    if (!out.Flush() || !out.Close()) {
        return WriteError(to, size);
    }
    if (total != size) {
        return {ErrorCode::SaveChanged, from};
    }
    hash = sha.Hex();
    return {};
}

Error TakeCopy(const Folders& folders, const Save& save, const Tree& tree, Copy& copy,
               Cancel cancel) {
    copy.number = NextNumber(folders, save.key);
    if (const auto error =
            copy.folder.Make(folders, fmt::format("{}{}", WorkName(save.key), copy.number))) {
        return error;
    }
    // Once as a copy and once as a ZIP, which may not get any smaller.
    if (const auto error = CheckRoom(folders.backups, tree.size * 2 + SpareRoom)) {
        return error;
    }
    const auto from = NativePath(save.path, PathUsage::Tree);
    const auto to = NativePath(copy.Files(), PathUsage::Tree);
    std::error_code ec;
    fs::create_directory(to, ec);
    for (const auto& folder : tree.folders) {
        fs::create_directories(to / Files::FromUtf8(folder).make_preferred(), ec);
        if (ec) {
            return WriteError(to / Files::FromUtf8(folder), SpareRoom);
        }
    }
    std::vector<u8> buffer(ChunkSize);
    copy.contents.tree = tree;
    for (const auto& file : tree.files) {
        const auto relative = Files::FromUtf8(file.path).make_preferred();
        if (const auto error = CopyFile(from / relative, to / relative, file.size,
                                        copy.contents.hashes.emplace_back(), buffer, cancel)) {
            return error;
        }
    }
    Files::ReachedStep("copied");
    Tree after;
    if (const auto error = Files::Scan(save.path, after)) {
        return error;
    }
    return after == tree ? Error{} : Error{ErrorCode::SaveChanged, save.path};
}

/// Whether the save has not changed since this version, by the dates and sizes of its files.
bool IsUnchanged(const Stored& stored, const Tree& tree) {
    const auto& files = tree.files;
    if (files != stored.contents.tree.files || tree.folders != stored.contents.tree.folders) {
        return false;
    }
    // A write right after the copy can get the same date as the one before it. FAT rounds dates to
    // two seconds, Linux to a few milliseconds.
    const bool coarse = std::ranges::all_of(
        files, [](const auto& file) { return file.modified % 1'000'000'000 == 0; });
    const s64 last_safe = stored.version.created - (coarse ? 2'000 : 50);
    return std::ranges::all_of(
        files, [last_safe](const auto& file) { return file.modified / 1'000'000 < last_safe; });
}

Error WriteArchive(const Copy& copy, const SaveKey& key, Kind kind, const std::string& name,
                   bool pinned, const fs::path& path, Cancel cancel) {
    const auto& tree = copy.contents.tree;
    const auto failed = [&] {
        return IsCancelled(cancel) ? Error{ErrorCode::Cancelled}
                                   : WriteError(path, tree.size + SpareRoom);
    };
    QuaZip zip(PathText(path));
    zip.setUtf8Enabled(true);
    zip.setZip64Enabled(tree.size >= 0x7000'0000);
    if (!zip.open(QuaZip::mdCreate)) {
        return failed();
    }
    auto files = nlohmann::json::array();
    for (std::size_t i = 0; i < tree.files.size(); ++i) {
        files.push_back({{"path", tree.files[i].path},
                         {"size", tree.files[i].size},
                         {"modified", tree.files[i].modified},
                         {"sha256", copy.contents.hashes[i]}});
    }
    const nlohmann::json list{
        {"format", 1},
        {"title", fmt::format("{:016X}", key.title_id)},
        {"owner", key.owner},
        {"kind", NameOf(kind)},
        {"created", copy.taken},
        {"saved", tree.modified},
        {"name", name},
        {"pinned", pinned},
        {"folders", tree.folders},
        {"files", std::move(files)},
        {"contents", copy.contents.Fingerprint()},
    };
    const auto text = QByteArray::fromStdString(list.dump(1));
    QBuffer list_source;
    list_source.setData(text);
    list_source.open(QIODevice::ReadOnly);
    if (!AddToZip(zip, ListName, Now() * 1'000'000, &list_source, cancel)) {
        return failed();
    }
    for (const auto& folder : tree.folders) {
        if (!AddToZip(zip, SaveFolder + Text(folder) + QLatin1Char('/'), tree.modified, nullptr,
                      cancel)) {
            return failed();
        }
    }
    for (const auto& file : tree.files) {
        QFile source(PathText(copy.Files() / Files::FromUtf8(file.path).make_preferred()));
        if (!source.open(QIODevice::ReadOnly)) {
            return {ErrorCode::ReadFailed, copy.Files() / Files::FromUtf8(file.path)};
        }
        if (!AddToZip(zip, SaveFolder + Text(file.path), file.modified, &source, cancel)) {
            return failed();
        }
    }
    zip.close();
    if (zip.getZipError() != ZIP_OK || !Files::Sync(path, false)) {
        return failed();
    }
    return {};
}

/// QuaZip can't look up names above 256 characters, so the entries are read in the order in which
/// WriteArchive made them: the list, the folders, the files.
bool GoToFirstSaveFile(QuaZip& zip, const Tree& tree) {
    if (static_cast<std::size_t>(zip.getEntriesCount()) !=
            1 + tree.folders.size() + tree.files.size() ||
        !zip.goToFirstFile()) {
        return false;
    }
    for (std::size_t i = 0; i < tree.folders.size(); ++i) {
        if (!zip.goToNextFile()) {
            return false;
        }
    }
    return true;
}

/// Reads every file of a version and compares it with the list. With `to`, writes them there.
Error ReadArchive(const fs::path& path, const Contents& expected, const fs::path& to,
                  Cancel cancel) {
    const auto& files = expected.tree.files;
    const auto root = NativePath(to, PathUsage::Tree);
    QuaZip zip(PathText(path));
    if (!zip.open(QuaZip::mdUnzip) || !GoToFirstSaveFile(zip, expected.tree)) {
        return {ErrorCode::Damaged, path, files.size(), files.size()};
    }
    std::error_code ec;
    if (!to.empty()) {
        for (const auto& folder : expected.tree.folders) {
            fs::create_directories(root / Files::FromUtf8(folder).make_preferred(), ec);
            if (ec) {
                return WriteError(root / Files::FromUtf8(folder), SpareRoom);
            }
        }
    }
    u64 damaged = 0;
    QByteArray buffer(ChunkSize, Qt::Uninitialized);
    for (std::size_t i = 0; i < files.size(); ++i) {
        const auto& file = files[i];
        QuaZipFile in(&zip);
        if (!zip.goToNextFile() || !in.open(QIODevice::ReadOnly)) {
            ++damaged;
            continue;
        }
        IOFile out;
        const auto target = root / Files::FromUtf8(file.path).make_preferred();
        if (!to.empty()) {
            fs::create_directories(target.parent_path(), ec);
            out.Open(target, Common::FS::FileAccessMode::Write, Common::FS::FileType::BinaryFile);
            if (!out.IsOpen()) {
                return WriteError(target, file.size);
            }
        }
        Sha256 sha;
        u64 total = 0;
        while (total <= file.size) {
            if (IsCancelled(cancel)) {
                return {ErrorCode::Cancelled};
            }
            const auto read = in.read(buffer.data(), buffer.size());
            if (read <= 0) {
                break;
            }
            const std::span data{reinterpret_cast<const u8*>(buffer.constData()),
                                 static_cast<std::size_t>(read)};
            sha.Add(data.data(), data.size());
            total += data.size();
            if (out.IsOpen() && out.WriteSpan<u8>(data) != data.size()) {
                return WriteError(target, file.size);
            }
        }
        in.close();
        if (total != file.size || in.getZipError() != UNZ_OK || sha.Hex() != expected.hashes[i]) {
            ++damaged;
            continue;
        }
        if (out.IsOpen()) {
            if (!out.Commit() || !out.Close()) {
                return WriteError(target, file.size);
            }
            // Keeps "last saved" true, and the next start sees that nothing changed.
            fs::last_write_time(target, Files::FromUnixNanoseconds(file.modified), ec);
        }
    }
    if (damaged != 0) {
        return {ErrorCode::Damaged, path, damaged, files.size()};
    }
    if (!to.empty()) {
        for (const auto& folder : expected.tree.folders) {
            const auto target = root / Files::FromUtf8(folder).make_preferred();
            if (!Files::Sync(target, true)) {
                return WriteError(target, SpareRoom);
            }
        }
        if (!Files::Sync(root, true)) {
            return WriteError(root, SpareRoom);
        }
    }
    return {};
}

/// Take LockFolder first.
Error LockVersions(const Folders& folders, const SaveKey& key, Files::FileLock& out,
                   Cancel cancel = nullptr) {
    return Files::LockVersions(folders.state, key, out, std::chrono::seconds(30), cancel);
}

/// Shared while something uses the backup folder, and exclusive to move it.
Error LockFolder(const Folders& folders, bool move, Files::FileLock& out) {
    const auto path = folders.state / "locks" / "backup-folder";
    const auto outcome = out.TryFor(path, move, std::chrono::seconds(3));
    return outcome == Files::FileLock::Outcome::Locked ? Error{} : Error{ErrorCode::Busy, path};
}

bool RemoveFiles(const Folders& folders, const SaveKey& key, const std::string& id) {
    std::error_code ec;
    fs::remove(NativePath(ArchiveOf(folders, key, id)), ec);
    if (ec) {
        LOG_WARNING(Frontend, "Could not remove save backup {}: {}", id, ec.message());
        return false;
    }
    fs::remove(NativePath(NoteOf(folders, key, id)), ec);
    return true;
}

/// Whether the disk has the versions of a save and the backup folder itself.
bool SyncVersions(const Folders& folders, const SaveKey& key) {
    return Files::SyncFolders(VersionsOf(folders, key), 3);
}

/// Whether every file of a version can be read back. A readable list says nothing about the files.
bool IsWhole(const Folders& folders, const SaveKey& key, const std::string& id) {
    const auto stored = ReadStored(folders, key, id);
    return !stored.version.damaged &&
           !ReadArchive(ArchiveOf(folders, key, id), stored.contents, {}, nullptr);
}

/// Removes the oldest versions that are neither pinned nor in `protect`. The newest one always
/// stays.
void Prune(const Folders& folders, const SaveKey& key, std::size_t keep,
           const std::vector<std::string>& protect) {
    std::size_t counted = 0;
    bool newest = true;
    for (const auto& id : Ids(folders, key)) {
        const bool is_newest = std::exchange(newest, false);
        const auto version = ReadStored(folders, key, id).version;
        if (version.pinned || version.damaged) {
            continue;
        }
        if (++counted > std::max<std::size_t>(keep, 1) && !is_newest &&
            std::ranges::find(protect, id) == protect.end()) {
            RemoveFiles(folders, key, id);
        }
    }
}

/// `lock` keeps the new version from being removed until the caller lets it go.
Outcome MakeVersion(const Folders& folders, const SaveKey& key, const Copy& copy, Kind kind,
                    const std::string& name, bool pinned, Cancel cancel, Files::FileLock& lock) {
    const auto archive = copy.folder.path / "backup.zip";
    if (const auto error = WriteArchive(copy, key, kind, name, pinned, archive, cancel)) {
        return {error, {}};
    }
    Files::ReachedStep("wrote the backup");
    if (const auto error = ReadArchive(archive, copy.contents, {}, cancel)) {
        return {error, {}};
    }
    if (const auto error = LockVersions(folders, key, lock, cancel)) {
        return {error, {}};
    }
    const auto versions = VersionsOf(folders, key);
    std::error_code ec;
    fs::create_directories(NativePath(versions), ec);
    const auto time = QDateTime::currentDateTimeUtc()
                          .toString(QStringLiteral("yyyyMMdd'T'HHmmss'Z'"))
                          .toStdString();
    const auto id = fmt::format("{:06}-{}-{}", copy.number, time, NameOf(kind));
    const auto path = ArchiveOf(folders, key, id);
    fs::rename(NativePath(archive), NativePath(path), ec);
    if (ec) {
        return {WriteError(path, SpareRoom), {}};
    }
    if (!SyncVersions(folders, key)) {
        return {WriteError(path, SpareRoom), {}};
    }
    auto stored = ReadStored(folders, key, id);
    if (stored.version.damaged) {
        return {Error{ErrorCode::Damaged, path}, {}};
    }
    Files::ReachedStep("published the backup");
    LOG_INFO(Frontend, "Backed up save {:016X} as {} ({} files, {} bytes)", key.title_id, id,
             stored.version.files, stored.version.size);
    return {{}, std::move(stored.version)};
}

Error Scan(const Save& save, Tree& tree) {
    if (!Exists(save.path)) {
        return {ErrorCode::SaveFolderMissing, save.path};
    }
    return Files::Scan(save.path, tree);
}

/// Makes a version unless the last one is the same. The two halves run with and without the lock.
class ChangedBackup final {
public:
    ChangedBackup(const Folders& folders_, Save save_, Cancel cancel_)
        : folders{folders_}, save{std::move(save_)}, cancel{cancel_} {}

    /// While nothing writes to the save.
    void TakeCopy() {
        Tree tree;
        if ((outcome.error = Scan(save, tree)) || tree.IsEmpty()) {
            return;
        }
        const auto latest = LatestStored(folders, save.key);
        if (latest && IsUnchanged(*latest, tree)) {
            return;
        }
        copy = std::make_unique<Copy>();
        outcome.error = SaveBackups::TakeCopy(folders, save, tree, *copy, cancel);
        if (outcome.error) {
            copy.reset();
        }
    }

    Outcome Finish(Kind kind, std::size_t keep) {
        if (!copy) {
            return std::move(outcome);
        }
        const auto latest = LatestStored(folders, save.key);
        if (latest && latest->version.contents == copy->contents.Fingerprint()) {
            return {};
        }
        Files::FileLock lock;
        outcome = MakeVersion(folders, save.key, *copy, kind, {}, false, cancel, lock);
        if (!outcome.error) {
            Prune(folders, save.key, keep, {});
        }
        return std::move(outcome);
    }

    const Save& Of() const {
        return save;
    }

private:
    const Folders& folders;
    Save save;
    Cancel cancel;
    std::unique_ptr<Copy> copy;
    Outcome outcome;
};

/// Runs `change` with the saves of the title to itself.
template <typename F>
Outcome WithSave(const Folders& folders, const Save& save, F&& change) {
    try {
        Files::ChangeLock lock;
        Files::FileLock folder;
        if (const auto error = Files::TakeChangeLock(folders.state, save.key.title_id, lock)) {
            return {error, {}};
        }
        if (const auto error = LockFolder(folders, false, folder)) {
            return {error, {}};
        }
        if (const auto error = Files::RepairTitle(folders.state, save.key.title_id)) {
            return {error, {}};
        }
        return change();
    } catch (...) {
        LOG_ERROR(Frontend, "Save change of {:016X} failed", save.key.title_id);
        return {Error{ErrorCode::WriteFailed, save.path}, {}};
    }
}

/// A checked version of the save as it is now. `current` is what that version holds, and `lock`
/// keeps it from being removed until the caller has changed the save.
Outcome SafetyCopy(const Folders& folders, const Save& save, Kind kind, Tree& current,
                   Files::FileLock& lock) {
    Tree tree;
    if (const auto error = Scan(save, tree)) {
        return {error, {}};
    }
    Copy copy;
    if (const auto error = TakeCopy(folders, save, tree, copy, nullptr)) {
        return {error, {}};
    }
    current = tree;
    const auto contents = copy.contents.Fingerprint();
    if (const auto error = LockVersions(folders, save.key, lock)) {
        return {error, {}};
    }
    for (const auto& id : Ids(folders, save.key)) {
        auto stored = ReadStored(folders, save.key, id);
        const auto archive = ArchiveOf(folders, save.key, id);
        // It may be there although an earlier sync of it failed.
        if (stored.version.contents == contents &&
            !ReadArchive(archive, copy.contents, {}, nullptr) && Files::Sync(archive, false) &&
            SyncVersions(folders, save.key)) {
            return {{}, std::move(stored.version)};
        }
    }
    lock.Unlock();
    return MakeVersion(folders, save.key, copy, kind, {}, false, nullptr, lock);
}

Error SyncTree(const fs::path& root) {
    Tree tree;
    if (const auto error = Files::Scan(root, tree)) {
        return error;
    }
    const auto host = NativePath(root, PathUsage::Tree);
    const auto sync = [&host](const std::string& relative, bool folder) {
        const auto path = host / Files::FromUtf8(relative).make_preferred();
        return Files::Sync(path, folder) ? Error{} : WriteError(path, SpareRoom);
    };
    for (const auto& file : tree.files) {
        if (const auto error = sync(file.path, false)) {
            return error;
        }
    }
    for (const auto& folder : tree.folders) {
        if (const auto error = sync(folder, true)) {
            return error;
        }
    }
    return Files::Sync(root, true) ? Error{} : WriteError(root, SpareRoom);
}

/// Puts what `fill` writes in the place of the save, once the save as it is now has a checked
/// version. `fill` also makes sure that the disk has it. The caller holds the save.
template <typename F>
Outcome Swap(const Folders& folders, const Save& save, u64 size, F&& fill,
             std::vector<std::string> protect, std::size_t keep,
             const std::optional<std::string>& replaces = {}) {
    Files::FileLock lock;
    Outcome safety;
    Tree current;
    if (Exists(save.path)) {
        if (const auto error = Files::Scan(save.path, current)) {
            return {error, {}};
        }
        if (!current.IsEmpty()) {
            safety = SafetyCopy(folders, save, Kind::BeforeRestore, current, lock);
            if (safety.error) {
                return safety;
            }
        }
    }
    if (replaces && *replaces != (safety.version ? safety.version->contents : std::string{})) {
        return {Error{ErrorCode::SaveChanged, save.path}, {}};
    }

    Files::Replacement replacement;
    const auto backup =
        safety.version ? ArchiveOf(folders, save.key, safety.version->id) : fs::path{};
    if (const auto error = replacement.Begin(folders.state, save, backup, current, false)) {
        return {error, {}};
    }
    if (const auto error = CheckRoom(replacement.Staging(), size + SpareRoom)) {
        return {error, {}};
    }
    if (const auto error = fill(replacement.Staging())) {
        return {error, {}};
    }
    Files::ReachedStep("unpacked the version");
    if (const auto error = replacement.Commit()) {
        return {error, {}};
    }
    if (!LockVersions(folders, save.key, lock)) {
        if (safety.version) {
            protect.push_back(safety.version->id);
        }
        Prune(folders, save.key, keep, protect);
    }
    return safety;
}

template <typename F>
void ForEachKey(const Folders& folders, F&& visit) {
    std::error_code ec;
    const auto root = NativePath(folders.backups, PathUsage::Tree);
    for (fs::directory_iterator title(root, ec), end; !ec && title != end; title.increment(ec)) {
        const auto name = Common::FS::PathToUTF8String(title->path().filename());
        u64 title_id{};
        const auto parsed = std::from_chars(name.data(), name.data() + name.size(), title_id, 16);
        if (name.size() != 16 || parsed.ec != std::errc{} ||
            parsed.ptr != name.data() + name.size()) {
            continue;
        }
        std::error_code owner_ec;
        for (fs::directory_iterator owner(title->path(), owner_ec); !owner_ec && owner != end;
             owner.increment(owner_ec)) {
            visit(SaveKey{title_id, Common::FS::PathToUTF8String(owner->path().filename())});
        }
    }
}

/// The unpinned versions before the newest one. `check` reads that one first, and takes an older
/// one if it is damaged.
template <typename F>
void ForEachRemovable(const Folders& folders, const SaveKey& key, bool check, F&& visit) {
    bool kept = false;
    for (const auto& id : Ids(folders, key)) {
        const auto version = ReadStored(folders, key, id).version;
        if (version.damaged) {
            continue;
        }
        if (!kept) {
            kept = !check || IsWhole(folders, key, id);
        } else if (!version.pinned) {
            visit(version);
        }
    }
}

bool HashFile(const fs::path& path, std::string& hash) {
    const IOFile file{path, Common::FS::FileAccessMode::Read, Common::FS::FileType::BinaryFile};
    if (!file.IsOpen()) {
        return false;
    }
    Sha256 sha;
    std::vector<u8> buffer(ChunkSize);
    while (const auto read = file.ReadSpan<u8>(buffer)) {
        sha.Add(buffer.data(), read);
    }
    hash = sha.Hex();
    return !file.HasError();
}

/// The contents of a save, as a version of it would have them.
Error HashSave(const Save& save, const Tree& tree, std::string& contents) {
    Contents read{.tree = tree, .hashes = {}};
    for (const auto& file : tree.files) {
        const auto path =
            NativePath(save.path, PathUsage::Tree) / Files::FromUtf8(file.path).make_preferred();
        if (!HashFile(path, read.hashes.emplace_back())) {
            return {ErrorCode::ReadFailed, path};
        }
    }
    contents = read.Fingerprint();
    return {};
}

} // Anonymous namespace

std::vector<SaveKey> Keys(const Folders& folders) {
    std::vector<SaveKey> keys;
    ForEachKey(folders, [&](const SaveKey& key) {
        if (!Ids(folders, key).empty()) {
            keys.push_back(key);
        }
    });
    return keys;
}

std::vector<Version> List(const Folders& folders, const SaveKey& key) {
    std::vector<Version> versions;
    for (const auto& id : Ids(folders, key)) {
        versions.push_back(ReadStored(folders, key, id).version);
    }
    return versions;
}

std::optional<Version> Latest(const Folders& folders, const SaveKey& key) {
    auto stored = LatestStored(folders, key);
    return stored ? std::optional{std::move(stored->version)} : std::nullopt;
}

Error ReadContents(const Folders& folders, const Save& save, std::string& contents) {
    Tree tree;
    if (const auto error = Scan(save, tree)) {
        return error;
    }
    for (const auto& id : Ids(folders, save.key)) {
        const auto stored = ReadStored(folders, save.key, id);
        if (!stored.version.damaged && IsUnchanged(stored, tree)) {
            contents = stored.version.contents;
            return {};
        }
    }
    return HashSave(save, tree, contents);
}

bool IsBackedUp(const Folders& folders, const Save& save, const Tree& tree) {
    const auto latest = LatestStored(folders, save.key);
    if (!latest) {
        return false;
    }
    if (IsUnchanged(*latest, tree)) {
        return true;
    }
    // Only a save with the same files can still be the same with other dates.
    const auto& stored = latest->contents.tree;
    const auto same_file = [](const Files::FileEntry& a, const Files::FileEntry& b) {
        return a.path == b.path && a.size == b.size;
    };
    std::string contents;
    return tree.folders == stored.folders &&
           std::ranges::equal(tree.files, stored.files, same_file) &&
           !HashSave(save, tree, contents) && contents == latest->version.contents;
}

Outcome BackUp(const Folders& folders, const Save& save, const std::string& name) {
    return WithSave(folders, save, [&]() -> Outcome {
        Tree tree;
        if (const auto error = Scan(save, tree)) {
            return {error, {}};
        }
        Copy copy;
        if (const auto error = TakeCopy(folders, save, tree, copy, nullptr)) {
            return {error, {}};
        }
        Files::FileLock lock;
        return MakeVersion(folders, save.key, copy, Kind::Manual, name, true, nullptr, lock);
    });
}

Outcome BackUpChanged(const Folders& folders, const Save& save, std::size_t keep, Kind kind) {
    return WithSave(folders, save, [&] {
        ChangedBackup backup{folders, save, nullptr};
        backup.TakeCopy();
        return backup.Finish(kind, keep);
    });
}

Outcome BackUpWhole(const Folders& folders, const Save& save, std::size_t keep, Kind kind) {
    return WithSave(folders, save, [&] {
        Files::FileLock lock;
        Tree tree;
        auto outcome = SafetyCopy(folders, save, kind, tree, lock);
        if (!outcome.error) {
            Prune(folders, save.key, keep, {outcome.version->id});
        }
        return outcome;
    });
}

Outcome Restore(const Folders& folders, const Save& save, const std::string& id, std::size_t keep,
                const std::optional<std::string>& replaces) {
    return WithSave(folders, save, [&]() -> Outcome {
        const auto archive = ArchiveOf(folders, save.key, id);
        if (!Exists(archive)) {
            return {Error{ErrorCode::NoSuchVersion, archive}, {}};
        }
        const auto target = ReadStored(folders, save.key, id);
        if (target.version.damaged) {
            return {Error{ErrorCode::Damaged, archive}, {}};
        }
        if (const auto error = ReadArchive(archive, target.contents, {}, nullptr)) {
            return {error, {}};
        }
        const auto outcome = Swap(
            folders, save, target.contents.tree.size,
            [&](const fs::path& to) { return ReadArchive(archive, target.contents, to, nullptr); },
            {id}, keep, replaces);
        if (!outcome.error) {
            LOG_INFO(Frontend, "Restored save {:016X} from {}", save.key.title_id, id);
        }
        return outcome;
    });
}

Outcome Replace(const Folders& folders, const Save& save, u64 size,
                const std::function<Error(const fs::path& to)>& fill, std::size_t keep) {
    return WithSave(folders, save, [&] {
        return Swap(
            folders, save, size,
            [&](const fs::path& to) {
                const auto error = fill(to);
                return error ? error : SyncTree(to);
            },
            {}, keep);
    });
}

Outcome Receive(const Folders& folders, const Save& save, const fs::path& archive,
                const std::string& contents, const std::string& name) {
    return WithSave(folders, save, [&]() -> Outcome {
        Files::FileLock lock;
        for (const auto& id : Ids(folders, save.key)) {
            if (ReadStored(folders, save.key, id).version.contents != contents) {
                continue;
            }
            if (const auto error = LockVersions(folders, save.key, lock)) {
                return {error, {}};
            }
            if (IsWhole(folders, save.key, id)) {
                return {{}, ReadStored(folders, save.key, id).version};
            }
            lock.Unlock();
        }
        Stored stored;
        {
            QuaZip zip(PathText(archive));
            if (!zip.open(QuaZip::mdUnzip) || !ReadList(zip, nullptr, stored) ||
                stored.version.contents != contents) {
                return {Error{ErrorCode::Damaged, archive}, {}};
            }
        }
        if (const auto error =
                CheckRoom(folders.backups, stored.contents.tree.size * 2 + SpareRoom)) {
            return {error, {}};
        }
        Copy copy;
        copy.number = NextNumber(folders, save.key);
        if (const auto error =
                copy.folder.Make(folders, fmt::format("{}{}", WorkName(save.key), copy.number))) {
            return {error, {}};
        }
        std::error_code ec;
        fs::create_directory(NativePath(copy.Files()), ec);
        if (const auto error = ReadArchive(archive, stored.contents, copy.Files(), nullptr)) {
            return {error, {}};
        }
        copy.contents = std::move(stored.contents);
        return MakeVersion(folders, save.key, copy, Kind::Synced, name, false, nullptr, lock);
    });
}

Error CopyOut(const Folders& folders, const SaveKey& key, const std::string& id,
              const fs::path& to) {
    Files::FileLock folder;
    if (const auto error = LockFolder(folders, false, folder)) {
        return error;
    }
    Files::FileLock lock;
    if (const auto error = LockVersions(folders, key, lock)) {
        return error;
    }
    const auto archive = ArchiveOf(folders, key, id);
    if (!Exists(archive)) {
        return {ErrorCode::NoSuchVersion, archive};
    }
    const auto stored = ReadStored(folders, key, id);
    std::error_code ec;
    fs::copy_file(NativePath(archive), NativePath(to), fs::copy_options::overwrite_existing, ec);
    if (ec) {
        return WriteError(to, stored.version.archive_size);
    }
    return stored.version.damaged ? Error{ErrorCode::Damaged, archive}
                                  : ReadArchive(to, stored.contents, {}, nullptr);
}

Outcome Delete(const Folders& folders, const Save& save, std::size_t keep) {
    return WithSave(folders, save, [&]() -> Outcome {
        Files::FileLock lock;
        Tree current;
        auto safety = SafetyCopy(folders, save, Kind::BeforeDelete, current, lock);
        if (safety.error) {
            return safety;
        }
        // A linked save keeps its folder: a link to nothing would stop the game from saving.
        const bool linked = Common::FS::IsSymlink(save.path);
        Files::Replacement replacement;
        if (const auto error = replacement.Begin(folders.state, save,
                                                 ArchiveOf(folders, save.key, safety.version->id),
                                                 current, !linked)) {
            return {error, {}};
        }
        if (const auto error = replacement.Commit()) {
            return {error, {}};
        }
        LOG_INFO(Frontend, "Deleted save {:016X}; it is in {}", save.key.title_id,
                 safety.version->id);
        Prune(folders, save.key, keep, {safety.version->id});
        return safety;
    });
}

Error Change(const Folders& folders, const SaveKey& key, const std::string& id,
             const std::string& name, bool pinned) {
    Files::FileLock folder;
    if (const auto error = LockFolder(folders, false, folder)) {
        return error;
    }
    Files::FileLock lock;
    if (const auto error = LockVersions(folders, key, lock)) {
        return error;
    }
    if (!Exists(ArchiveOf(folders, key, id))) {
        return {ErrorCode::NoSuchVersion};
    }
    const auto path = NoteOf(folders, key, id);
    const nlohmann::json note{{"name", name}, {"pinned", pinned}};
    return Files::WriteDurably(path, note.dump()) ? Error{} : WriteError(path, SpareRoom);
}

Error Remove(const Folders& folders, const Save& save, const std::string& id) {
    Files::FileLock folder;
    if (const auto error = LockFolder(folders, false, folder)) {
        return error;
    }
    Files::FileLock lock;
    if (const auto error = LockVersions(folders, save.key, lock)) {
        return error;
    }
    const auto versions = List(folders, save.key);
    const auto found = std::ranges::find(versions, id, &Version::id);
    if (found == versions.end()) {
        return {ErrorCode::NoSuchVersion};
    }
    Tree tree;
    if (!found->damaged && (Scan(save, tree) || tree.IsEmpty()) &&
        std::ranges::none_of(versions, [&](const Version& version) {
            return version.id != id && IsWhole(folders, save.key, version.id);
        })) {
        return {ErrorCode::LastCopy};
    }
    return RemoveFiles(folders, save.key, id)
               ? Error{}
               : Error{ErrorCode::WriteFailed, ArchiveOf(folders, save.key, id)};
}

Usage Measure(const Folders& folders) {
    Usage usage;
    ForEachKey(folders, [&](const SaveKey& key) {
        const auto versions = List(folders, key);
        for (const auto& version : versions) {
            usage.bytes += version.archive_size;
        }
        usage.versions += static_cast<u32>(versions.size());
        usage.saves += versions.empty() ? 0 : 1;
        ForEachRemovable(folders, key, false, [&](const Version& version) {
            usage.removable_bytes += version.archive_size;
            ++usage.removable_versions;
        });
    });
    return usage;
}

Error FreeUp(const Folders& folders) {
    Files::FileLock folder;
    if (const auto error = LockFolder(folders, false, folder)) {
        return error;
    }
    Error result;
    ForEachKey(folders, [&](const SaveKey& key) {
        Files::FileLock lock;
        if (const auto error = LockVersions(folders, key, lock)) {
            result = error;
            return;
        }
        ForEachRemovable(folders, key, true, [&](const Version& version) {
            if (!RemoveFiles(folders, key, version.id)) {
                result = {ErrorCode::WriteFailed, ArchiveOf(folders, key, version.id)};
            }
        });
    });
    return result;
}

Error Move(const Folders& folders, const fs::path& to, const std::function<Error()>& moved) {
    Files::FileLock lock;
    if (const auto error = LockFolder(folders, true, lock)) {
        return error;
    }
    std::error_code ec;
    if (!fs::is_directory(NativePath(to), ec)) {
        return {ErrorCode::BackupFolderMissing, to};
    }
    if (fs::equivalent(NativePath(folders.backups), NativePath(to), ec)) {
        return {};
    }
    if (const auto error = CheckRoom(to, Measure(folders).bytes + SpareRoom)) {
        return error;
    }
    const Folders target{folders.state, to};
    std::vector<fs::path> added;
    auto undo = SCOPE_GUARD {
        for (const auto& path : added) {
            fs::remove(NativePath(path), ec);
        }
    };
    const auto copy = [&added](const fs::path& from, const fs::path& path) {
        std::error_code copy_ec;
        std::string before;
        std::string after;
        added.push_back(path);
        return fs::copy_file(NativePath(from), NativePath(path), copy_ec) &&
               Files::Sync(path, false) && HashFile(from, before) && HashFile(path, after) &&
               before == after;
    };
    Error result;
    std::vector<std::pair<SaveKey, std::string>> sources;
    ForEachKey(folders, [&](const SaveKey& key) {
        // Versions that are there already stay in front of the ones that come in.
        const auto there = Ids(target, key);
        const u64 offset = there.empty() ? 0 : ParseId(there.front())->number;
        fs::create_directories(NativePath(VersionsOf(target, key)), ec);
        for (const auto& id : Ids(folders, key)) {
            if (result) {
                return;
            }
            const auto id_at_target =
                fmt::format("{:06}{}", offset + ParseId(id)->number, id.substr(id.find('-')));
            const auto archive = ArchiveOf(target, key, id_at_target);
            if (!copy(ArchiveOf(folders, key, id), archive) ||
                (Exists(NoteOf(folders, key, id)) &&
                 !copy(NoteOf(folders, key, id), NoteOf(target, key, id_at_target)))) {
                result = WriteError(archive, SpareRoom);
            }
            sources.emplace_back(key, id);
        }
        if (!result && !SyncVersions(target, key)) {
            result = WriteError(VersionsOf(target, key), SpareRoom);
        }
    });
    if (!result) {
        result = moved();
    }
    if (result) {
        return result;
    }
    undo.Cancel();
    for (const auto& [key, id] : sources) {
        RemoveFiles(folders, key, id);
        // Only removes empty folders.
        fs::remove(NativePath(VersionsOf(folders, key)), ec);
        fs::remove(NativePath(VersionsOf(folders, key).parent_path()), ec);
    }
    return {};
}

void CleanUp(const Folders& folders) {
    std::vector<fs::path> left;
    std::error_code ec;
    for (fs::directory_iterator it(NativePath(folders.backups, PathUsage::Tree), ec), end;
         !ec && it != end; it.increment(ec)) {
        if (Common::FS::PathToUTF8String(it->path().filename()).starts_with(WorkPrefix)) {
            left.push_back(it->path());
        }
    }
    for (const auto& path : left) {
        Files::FileLock lock;
        // Another window may still write a backup there.
        if (lock.Try(path / "lock", true) == Files::FileLock::Outcome::Locked) {
            lock.Unlock();
            fs::remove_all(path, ec);
        }
    }
}

PlaySession::PlaySession(Options options_) : options{std::move(options_)} {}

PlaySession::~PlaySession() {
    Cancel();
    for (const auto& launch : launches) {
        if (launch->worker.joinable()) {
            launch->worker.join();
        }
    }
}

Error PlaySession::Begin(Options options, std::chrono::milliseconds wait,
                         std::unique_ptr<PlaySession>& out) {
    out.reset(new PlaySession(std::move(options)));
    const auto title_id = out->options.title_id;
    Files::GameLock lock;
    if (const auto error = Files::TakeGameLock(out->options.folders.state, title_id, lock, wait)) {
        if (error.code != ErrorCode::WriteFailed) {
            out.reset();
            return error;
        }
        // Without locks there is no safe moment to copy, but the player can play.
        out->TellUnprotected(title_id, error);
        return {};
    }
    if (lock.alone) {
        if (const auto error = Files::RepairTitle(out->options.folders.state, title_id)) {
            out.reset();
            return error;
        }
    }
    out->Start(title_id, std::move(lock));
    return {};
}

void PlaySession::TellUnprotected(u64 title_id, const Error& error) {
    LOG_ERROR(Frontend, "{:016X} starts without a hold on its save, so it gets no backups",
              title_id);
    if (options.back_up && options.before && Files::IsGame(title_id)) {
        options.before({.made = {}, .failed = {{Save{{title_id, {}}, {}}, error}}});
    }
}

PlaySession::Launch& PlaySession::Start(u64 title_id, Files::GameLock lock) {
    auto added = std::make_unique<Launch>();
    auto& launch = *added;
    const bool back_up = options.back_up && lock.alone && Files::IsGame(title_id);
    launch.title_id = title_id;
    launch.lock = std::move(lock);
    if (!back_up) {
        launch.copied = true;
        launch.lock.working.Unlock();
    }
    {
        std::scoped_lock lk{mutex};
        launch.cancelled = given_up.load();
        launches.push_back(std::move(added));
    }
    if (back_up) {
        launch.worker = std::thread([this, &launch] { BackUpBefore(launch); });
    }
    return launch;
}

void PlaySession::BackUpBefore(Launch& launch) {
    PlayReport report;
    std::vector<ChangedBackup> backups;
    Files::FileLock folder;
    const auto finish_copy = [this, &launch] {
        {
            std::scoped_lock lk{mutex};
            launch.lock.working.Unlock();
            launch.copied = true;
        }
        copied_cv.notify_all();
    };
    bool told = false;
    try {
        const auto start = std::chrono::steady_clock::now();
        const auto folder_error = LockFolder(options.folders, false, folder);
        for (auto& save : Files::FindSaves(options.save_root)) {
            if (Files::BaseTitle(save.key.title_id) != Files::BaseTitle(launch.title_id)) {
                continue;
            }
            if (folder_error) {
                report.failed.emplace_back(save, folder_error);
                continue;
            }
            backups.emplace_back(options.folders, std::move(save), &launch.cancelled).TakeCopy();
        }
        LOG_INFO(Frontend, "Save copy before the start took {} ms",
                 std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - start)
                     .count());
        told = true;
        finish_copy();
        for (auto& backup : backups) {
            auto [error, version] = backup.Finish(Kind::BeforePlay, options.keep);
            if (error) {
                report.failed.emplace_back(backup.Of(), error);
            } else if (version) {
                report.made.emplace_back(backup.Of(), std::move(*version));
            }
        }
    } catch (...) {
        LOG_ERROR(Frontend, "The save backup before the start failed");
        if (!told) {
            finish_copy();
        }
    }
    if (options.before) {
        options.before(std::move(report));
    }
}

bool PlaySession::WaitForCopy(std::chrono::milliseconds limit, std::stop_token stop) {
    return launches.empty() || WaitFor(*launches.front(), limit, std::move(stop));
}

bool PlaySession::WaitFor(Launch& launch, std::chrono::milliseconds limit, std::stop_token stop) {
    std::unique_lock lk{mutex};
    if (copied_cv.wait_for(lk, stop, limit, [&launch] { return launch.copied; })) {
        return true;
    }
    launch.cancelled = true;
    return false;
}

void PlaySession::Cancel() {
    given_up = true;
    std::scoped_lock lk{mutex};
    for (const auto& launch : launches) {
        launch->cancelled = true;
    }
}

bool PlaySession::Includes(u64 title_id) {
    const auto same = [title_id](u64 other) {
        return Files::BaseTitle(other) == Files::BaseTitle(title_id);
    };
    std::scoped_lock lk{mutex};
    return same(options.title_id) || std::ranges::any_of(launches, [&](const auto& launch) {
               return same(launch->title_id);
           });
}

void PlaySession::AddTitle(u64 title_id, std::stop_token stop, std::chrono::milliseconds limit) {
    if (Files::BaseTitle(title_id) == Files::BaseTitle(options.title_id)) {
        return;
    }
    {
        // It ran before and has stopped, so its save can be copied again.
        std::scoped_lock lk{mutex};
        for (const auto& launch : launches) {
            if (Files::BaseTitle(launch->title_id) == Files::BaseTitle(title_id) &&
                launch->copied) {
                launch->lock = {};
            }
        }
    }
    const auto until = std::chrono::steady_clock::now() + limit;
    std::atomic_bool stopped{false};
    const std::stop_callback on_stop{stop, [&stopped] { stopped = true; }};
    Files::GameLock lock;
    if (const auto error =
            Files::TakeGameLock(options.folders.state, title_id, lock, limit, &stopped)) {
        if (!stopped) {
            TellUnprotected(title_id, error);
        }
        return;
    }
    if (lock.alone && Files::RepairTitle(options.folders.state, title_id)) {
        LOG_ERROR(Frontend, "The save of {:016X} is still not in its place", title_id);
    }
    auto& launch = Start(title_id, std::move(lock));
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        until - std::chrono::steady_clock::now());
    if (!WaitFor(launch, std::max(left, std::chrono::milliseconds{0}), std::move(stop))) {
        LOG_WARNING(Frontend, "{:016X} starts without a save backup: the copy took too long",
                    title_id);
    }
}

PlayReport PlaySession::Finish(const std::function<void()>& copied_after) {
    std::vector<u64> titles;
    for (const auto& launch : launches) {
        if (launch->worker.joinable()) {
            launch->worker.join();
        }
        if (Files::IsGame(launch->title_id) &&
            std::ranges::find(titles, Files::BaseTitle(launch->title_id)) == titles.end()) {
            titles.push_back(Files::BaseTitle(launch->title_id));
        }
        launch->lock = {};
    }
    PlayReport report;
    try {
        std::vector<ChangedBackup> backups;
        Files::FileLock folder;
        const auto folder_error = options.back_up && !titles.empty()
                                      ? LockFolder(options.folders, false, folder)
                                      : Error{};
        for (const u64 title_id : titles) {
            if (!options.back_up) {
                break;
            }
            {
                Files::ChangeLock lock;
                auto error = Files::TakeChangeLock(options.folders.state, title_id, lock);
                if (error.code == ErrorCode::GameRunning) {
                    // The other window makes the backup when it stops.
                    continue;
                }
                if (!error) {
                    error = folder_error;
                }
                for (auto& save : Files::FindSaves(options.save_root)) {
                    if (Files::BaseTitle(save.key.title_id) != Files::BaseTitle(title_id)) {
                        continue;
                    }
                    if (error) {
                        report.failed.emplace_back(save, error);
                        continue;
                    }
                    backups.emplace_back(options.folders, std::move(save), &given_up).TakeCopy();
                }
            }
        }
        if (copied_after) {
            copied_after();
        }
        for (auto& backup : backups) {
            auto [error, version] = backup.Finish(Kind::AfterPlay, options.keep);
            if (error) {
                report.failed.emplace_back(backup.Of(), error);
            } else if (version) {
                report.made.emplace_back(backup.Of(), std::move(*version));
            }
        }
    } catch (...) {
        LOG_ERROR(Frontend, "The save backup after the game failed");
    }
    return report;
}

} // namespace QtCommon::SaveBackups
