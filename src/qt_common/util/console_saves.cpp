// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <map>
#include <set>
#include <system_error>

#include <QBuffer>
#include <QFile>
#include <QStringList>
#include <fmt/format.h>

#include "common/fs/file.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/random.h"
#include "common/scope_exit.h"
#include "core/file_sys/savedata_factory.h"
#include "qt_common/util/console_saves.h"
#include "qt_common/util/save_archive.h"

namespace QtCommon::ConsoleSaves {

namespace fs = std::filesystem;
namespace Files = FrontendCommon::SaveFiles;
using Cancel = const std::atomic_bool*;
using Common::FS::NativePath;
using Common::FS::PathUsage;
using SaveBackups::AddToZip;
using SaveBackups::PathText;
using SaveBackups::Text;

std::optional<u64> ParseTitle(std::string_view hex) {
    u64 title{};
    const auto [end, error] = std::from_chars(hex.data(), hex.data() + hex.size(), title, 16);
    return hex.size() == 16 && error == std::errc{} && end == hex.data() + 16 ? std::optional{title}
                                                                              : std::nullopt;
}

namespace {

/// More than a console gives to any save. A damaged or hostile file can claim anything.
constexpr u64 MaxSize = 16ULL * 1024 * 1024 * 1024;
constexpr std::size_t MaxEntries = 100'000;
/// The longest path on a console.
constexpr std::size_t MaxPath = 768;
constexpr u64 SpareRoom = 1024 * 1024;
/// What Lichii records for a save when it doesn't know what the game asks for.
constexpr u64 UnknownSpace = 0xF0000000;
/// The unit in which a console hands out the room of a save.
constexpr u64 SaveBlock = 0x4000;
constexpr std::string_view MetaName = ".nx_save_meta.bin";

/// JKSV's record of a save. It is the first entry of a ZIP and a file in a folder.
#pragma pack(push, 1)
struct Meta {
    u32 magic;
    u8 revision;
    u64 title_id;
    u64 user_low;
    u64 user_high;
    u64 system_save_id;
    FileSys::SaveDataType type;
    u8 rank;
    u16 index;
    u64 owner_id;
    /// Seconds since 1970.
    u64 timestamp;
    u32 flags;
    u64 space;
    u64 journal;
    u64 commit_id;
    FileSys::SaveDataSpaceId space_id;
};
#pragma pack(pop)
static_assert(sizeof(Meta) == 86);
constexpr u32 MetaMagic = 0x56534B4A;
/// The first releases that had the record left out its last byte.
constexpr std::size_t MinMetaSize = sizeof(Meta) - 1;
/// Later releases may add to it.
constexpr qint64 MaxMetaSize = 4096;

std::optional<Meta> ParseMeta(const QByteArray& data) {
    Meta meta{};
    if (data.size() < static_cast<qsizetype>(MinMetaSize)) {
        return std::nullopt;
    }
    std::memcpy(&meta, data.constData(),
                std::min(sizeof(meta), static_cast<std::size_t>(data.size())));
    return meta.magic == MetaMagic && meta.title_id != 0 ? std::optional{meta} : std::nullopt;
}

std::string NameOf(const fs::path& path) {
    return Common::FS::PathToUTF8String(path.filename());
}

bool EqualsIgnoringCase(std::string_view a, std::string_view b) {
    return Text(a).compare(Text(b), Qt::CaseInsensitive) == 0;
}

bool IsFolder(const fs::path& path) {
    std::error_code ec;
    return fs::is_directory(NativePath(path), ec);
}

bool IsZip(const fs::path& path) {
    return EqualsIgnoringCase(Common::FS::PathToUTF8String(path.extension()), ".zip");
}

/// The folders and ZIPs in a folder.
std::vector<fs::path> Children(const fs::path& folder) {
    std::vector<fs::path> children;
    std::error_code ec;
    for (fs::directory_iterator it(NativePath(folder, PathUsage::Tree), ec), end; !ec && it != end;
         it.increment(ec)) {
        if (IsFolder(it->path()) || IsZip(it->path())) {
            children.push_back(folder / it->path().filename());
        }
    }
    return children;
}

/// Checkpoint names the folder of a game "0x0100F2C0115B6000 Its name".
std::optional<u64> CheckpointTitle(const fs::path& folder) {
    const auto name = NameOf(folder);
    if (!name.starts_with("0x") || (name.size() > 18 && name[18] != ' ')) {
        return std::nullopt;
    }
    return ParseTitle(std::string_view{name}.substr(2, 16));
}

/// The files that Windows and macOS leave in folders and ZIPs.
bool IsFromDesktop(std::string_view path) {
    constexpr std::array names{".DS_Store", "Thumbs.db", "desktop.ini", "__MACOSX"};
    for (const auto& part : Text(path).split(QLatin1Char('/'))) {
        if (part.startsWith(QStringLiteral("._")) ||
            std::ranges::any_of(names, [&part](const char* name) {
                return part.compare(QLatin1String(name), Qt::CaseInsensitive) == 0;
            })) {
            return true;
        }
    }
    return false;
}

/// Whether the path stays inside the save and every PC can store it. The answer is the same on all
/// of them, so that a save that Lichii takes in can move to another PC.
bool CanStore(std::string_view path) {
    if (!Files::IsSafeRelative(path) ||
        path.find_first_of("\\:*?\"<>|") != std::string_view::npos ||
        std::ranges::any_of(path, [](char c) { return static_cast<u8>(c) < 0x20; }) ||
        Text(path).contains(QChar::ReplacementCharacter)) {
        return false;
    }
    static const QStringList devices = [] {
        QStringList names{QStringLiteral("CON"), QStringLiteral("PRN"), QStringLiteral("AUX"),
                          QStringLiteral("NUL")};
        for (int i = 1; i <= 9; ++i) {
            names << QStringLiteral("COM%1").arg(i) << QStringLiteral("LPT%1").arg(i);
        }
        return names;
    }();
    return std::ranges::none_of(Text(path).split(QLatin1Char('/')), [](const QString& part) {
        return part.endsWith(QLatin1Char('.')) || part.endsWith(QLatin1Char(' ')) ||
               part.toUtf8().size() > 255 ||
               devices.contains(part.section(QLatin1Char('.'), 0, 0).trimmed(),
                                Qt::CaseInsensitive);
    });
}

Error Damaged(const fs::path& path) {
    return {ErrorCode::Damaged, path};
}

/// Collects the files and folders of a backup, and refuses what can't become a save.
class TreeBuilder final {
public:
    TreeBuilder(Tree& tree_, const fs::path& source_) : tree{tree_}, source{source_} {}

    /// Before anything else is known about the entry.
    Error Count(u64 size) {
        if (++entries > MaxEntries || size > MaxSize || (total += size) > MaxSize) {
            return {ErrorCode::TooLarge, source};
        }
        return {};
    }

    Error Add(const std::string& path, bool folder, u64 size, s64 modified) {
        if (IsFromDesktop(path) ||
            (!folder && (path == FileSys::GetSaveDataSizeFileName() || path == MetaName))) {
            return {};
        }
        // A name can also hold many folders that have no entry.
        if (path.size() > MaxPath || names.size() > MaxEntries) {
            return {ErrorCode::TooLarge, source};
        }
        if (!CanStore(path)) {
            return {ErrorCode::Unsupported, Files::FromUtf8(path)};
        }
        for (auto end = path.find('/'); end != std::string::npos; end = path.find('/', end + 1)) {
            if (!AddName(path.substr(0, end), true)) {
                return {ErrorCode::Unsupported, Files::FromUtf8(path)};
            }
        }
        if (!AddName(path, folder)) {
            return {ErrorCode::Unsupported, Files::FromUtf8(path)};
        }
        if (!folder) {
            tree.files.push_back({path, size, modified});
            tree.size += size;
            tree.modified = std::max(tree.modified, modified);
        }
        return {};
    }

    Error Finish() {
        if (tree.files.empty()) {
            return {ErrorCode::NotOneSave, source};
        }
        std::ranges::sort(tree.files, {}, &Files::FileEntry::path);
        std::ranges::sort(tree.folders);
        return {};
    }

private:
    /// False if the name is taken. Windows and macOS have one name for "Save" and "save", and macOS
    /// has one for both ways to spell a letter with an accent.
    bool AddName(const std::string& path, bool folder) {
        const auto [it, added] = names.try_emplace(Text(path)
                                                       .normalized(QString::NormalizationForm_D)
                                                       .toCaseFolded()
                                                       .normalized(QString::NormalizationForm_D),
                                                   std::pair{path, folder});
        if (!added) {
            return folder && it->second == std::pair{path, true};
        }
        if (folder) {
            tree.folders.push_back(path);
        }
        return true;
    }

    Tree& tree;
    const fs::path& source;
    /// How each name is spelled, and whether it is a folder.
    std::map<QString, std::pair<std::string, bool>> names;
    std::size_t entries = 0;
    u64 total = 0;
};

bool OpenZip(QuaZip& zip) {
    // JKSV doesn't mark its names as UTF-8, which they are.
    zip.setFileNameCodec("UTF-8");
    return zip.open(QuaZip::mdUnzip);
}

/// Calls `visit` with each entry until it returns an error. A ZIP whose list ends early is damaged.
template <typename F>
Error ForEachEntry(QuaZip& zip, const fs::path& path, F&& visit) {
    int seen = 0;
    for (bool more = zip.goToFirstFile(); more; more = zip.goToNextFile()) {
        QuaZipFileInfo64 info;
        if (!zip.getCurrentFileInfo(&info)) {
            return Damaged(path);
        }
        if (const Error error = visit(info)) {
            return error;
        }
        ++seen;
    }
    return zip.getZipError() == UNZ_OK && seen == zip.getEntriesCount() ? Error{} : Damaged(path);
}

/// Reads the record at the current entry. Fails if it isn't one or its checksum is wrong.
bool ReadMeta(QuaZip& zip, std::optional<Meta>& out) {
    QuaZipFile file(&zip);
    if (!file.open(QIODevice::ReadOnly) || file.size() > MaxMetaSize) {
        return false;
    }
    out = ParseMeta(file.read(MaxMetaSize));
    file.close();
    return out && file.getZipError() == UNZ_OK;
}

/// The record in a ZIP, and the folder that it is in if somebody packed the folder of a backup.
/// Fails for a ZIP with several backups.
struct ZipMeta {
    std::optional<Meta> meta;
    std::string inner;
};
Error FindMeta(QuaZip& zip, const fs::path& path, ZipMeta& out) {
    std::set<std::string> inner;
    std::size_t entries = 0;
    const auto error = ForEachEntry(zip, path, [&](const QuaZipFileInfo64& info) -> Error {
        if (++entries > MaxEntries) {
            return {ErrorCode::TooLarge, path};
        }
        const auto name = info.name.toStdString();
        const auto slash = name.rfind('/');
        if (name.substr(slash == std::string::npos ? 0 : slash + 1) != MetaName ||
            (slash != std::string::npos && slash != name.find('/'))) {
            return {};
        }
        if (!inner.insert(slash == std::string::npos ? std::string{} : name.substr(0, slash + 1))
                 .second) {
            return Damaged(path);
        }
        if (inner.size() == 1 || slash == std::string::npos) {
            out.inner = *inner.begin();
            if (!ReadMeta(zip, out.meta)) {
                return Damaged(path);
            }
        }
        return {};
    });
    if (error) {
        return error;
    }
    return inner.size() > 1 && !inner.contains({}) ? Error{ErrorCode::NotOneSave, path} : Error{};
}

std::optional<Meta> ReadMeta(const fs::path& folder) {
    QFile file(PathText(folder / MetaName));
    return file.open(QIODevice::ReadOnly) && file.size() <= MaxMetaSize
               ? ParseMeta(file.read(MaxMetaSize))
               : std::nullopt;
}

/// Whether there is a file with the name of the record that isn't one.
bool HasBadMeta(const fs::path& folder) {
    std::error_code ec;
    return fs::exists(NativePath(folder / MetaName), ec) && !ReadMeta(folder);
}

/// Whether a path is the folder or in it, also through a link.
bool IsInside(const fs::path& path, const fs::path& folder) {
    std::error_code ec;
    const auto native = NativePath(path);
    auto at = fs::canonical(native, ec);
    if (ec) {
        at = native;
    }
    for (; at.has_relative_path(); at = at.parent_path()) {
        if (fs::equivalent(at, NativePath(folder), ec)) {
            return true;
        }
    }
    return false;
}

bool HasTime(const Meta& meta) {
    return meta.timestamp > 0 && meta.timestamp < u64{1} << 33;
}

void Describe(const Meta& meta, Found& found) {
    found.tool = Tool::Jksv;
    found.title_id = meta.title_id;
    found.is_save =
        meta.type == FileSys::SaveDataType::Account || meta.type == FileSys::SaveDataType::Device;
    found.shared = meta.type == FileSys::SaveDataType::Device;
    if (HasTime(meta)) {
        found.saved = static_cast<s64>(meta.timestamp) * 1000;
    }
}

Found Describe(const fs::path& path) {
    Found found{.path = path};
    std::error_code ec;
    if (const auto time = fs::last_write_time(NativePath(path), ec); !ec) {
        found.saved = Files::ToUnixNanoseconds(time) / 1'000'000;
    }
    const auto game = path.parent_path();
    if (EqualsIgnoringCase(NameOf(game.parent_path()), "JKSV")) {
        found.tool = Tool::Jksv;
        found.game_folder = NameOf(game);
        // JKSV falls back to the id for a name that the card can't have.
        found.title_id = ParseTitle(found.game_folder);
    }
    if (!IsFolder(path)) {
        QuaZip zip(PathText(path));
        ZipMeta meta;
        if (OpenZip(zip) && !FindMeta(zip, path, meta) && meta.meta) {
            Describe(*meta.meta, found);
        }
        return found;
    }
    if (const auto meta = ReadMeta(path)) {
        Describe(*meta, found);
        return found;
    }
    if (const auto title = CheckpointTitle(game)) {
        const auto kind = NameOf(game.parent_path());
        found.tool = Tool::Checkpoint;
        found.title_id = title;
        found.is_save = kind != "bcat" && kind != "system";
        if (kind == "saves" || kind == "device") {
            found.shared = kind == "device";
        }
    }
    return found;
}

void AddBackupsIn(const fs::path& game, std::vector<Found>& out) {
    for (const auto& path : Children(game)) {
        auto found = Describe(path);
        found.game_folder = NameOf(game);
        if (found.tool == Tool::Unknown) {
            found.tool = Tool::Jksv;
        }
        if (found.is_save) {
            out.push_back(std::move(found));
        }
    }
}

void AddCheckpointGames(const fs::path& folder, std::vector<Found>& out) {
    for (const auto& game : Children(folder)) {
        if (CheckpointTitle(game)) {
            AddBackupsIn(game, out);
        }
    }
}

/// JKSV's folder on a card, or the one that the player points into.
fs::path JksvFolder(const fs::path& place) {
    if (IsFolder(place / "JKSV")) {
        return place / "JKSV";
    }
    for (auto at = place; at.has_relative_path(); at = at.parent_path()) {
        if (EqualsIgnoringCase(NameOf(at), "JKSV")) {
            return at;
        }
    }
    return {};
}

/// Reads the files of a backup. With `to`, also writes them there.
class FileReader final {
public:
    FileReader(const Backup& backup_, const fs::path& to_, Cancel cancel_)
        : backup{backup_}, to{to_}, cancel{cancel_}, hashes(backup_.tree.files.size()) {}

    Error Run() {
        for (const auto& folder : backup.tree.folders) {
            std::error_code ec;
            if (!to.empty() && !fs::create_directories(Inside(to, folder), ec) && ec) {
                return {ErrorCode::WriteFailed, Inside(to, folder)};
            }
        }
        const auto& path = backup.from.path;
        const auto& files = backup.tree.files;
        if (IsFolder(path)) {
            for (std::size_t i = 0; i < files.size(); ++i) {
                QFile in(PathText(Inside(path, files[i].path)));
                if (!in.open(QIODevice::ReadOnly)) {
                    return {ErrorCode::ReadFailed, Inside(path, files[i].path)};
                }
                if (const auto error = ReadOne(i, in)) {
                    return error;
                }
            }
            return {};
        }
        QuaZip zip(PathText(path));
        if (!OpenZip(zip)) {
            return Damaged(path);
        }
        std::size_t read = 0;
        const auto error = ForEachEntry(zip, path, [&](const QuaZipFileInfo64& info) -> Error {
            const auto name = info.name.toStdString();
            if (!name.starts_with(backup.inner)) {
                return {};
            }
            const auto file = std::ranges::lower_bound(files, name.substr(backup.inner.size()), {},
                                                       &Files::FileEntry::path);
            if (file == files.end() || name.substr(backup.inner.size()) != file->path) {
                return {};
            }
            QuaZipFile in(&zip);
            if (!in.open(QIODevice::ReadOnly)) {
                return Damaged(path);
            }
            if (const auto failed = ReadOne(static_cast<std::size_t>(file - files.begin()), in)) {
                return failed;
            }
            // Only the end of a file tells whether its checksum is right.
            in.close();
            ++read;
            return in.getZipError() == UNZ_OK ? Error{} : Damaged(path);
        });
        if (error) {
            return error;
        }
        return read == files.size() ? Error{} : Damaged(path);
    }

    std::vector<std::string> TakeHashes() {
        return std::move(hashes);
    }

private:
    static fs::path Inside(const fs::path& root, const std::string& relative) {
        return NativePath(root, PathUsage::Tree) / Files::FromUtf8(relative).make_preferred();
    }

    Error ReadOne(std::size_t index, QIODevice& in) {
        const auto& file = backup.tree.files[index];
        const auto target = to.empty() ? fs::path{} : Inside(to, file.path);
        Common::FS::IOFile out;
        if (!to.empty()) {
            out.Open(target, Common::FS::FileAccessMode::Write, Common::FS::FileType::BinaryFile);
            if (!out.IsOpen()) {
                return {ErrorCode::WriteFailed, target};
            }
        }
        SaveBackups::Sha256 sha;
        u64 total = 0;
        while (total <= file.size) {
            if (cancel != nullptr && *cancel) {
                return {ErrorCode::Cancelled};
            }
            const auto read = in.read(buffer.data(), buffer.size());
            if (read < 0) {
                return Damaged(backup.from.path);
            }
            if (read == 0) {
                break;
            }
            const std::span data{reinterpret_cast<const u8*>(buffer.constData()),
                                 static_cast<std::size_t>(read)};
            sha.Add(data.data(), data.size());
            total += data.size();
            if (out.IsOpen() && out.WriteSpan<u8>(data) != data.size()) {
                return {ErrorCode::WriteFailed, target};
            }
        }
        if (total != file.size) {
            return Damaged(backup.from.path);
        }
        hashes[index] = sha.Hex();
        if (out.IsOpen()) {
            if (!out.Flush() || !out.Close()) {
                return {ErrorCode::WriteFailed, target};
            }
            std::error_code ec;
            fs::last_write_time(target, Files::FromUnixNanoseconds(file.modified), ec);
        }
        return {};
    }

    const Backup& backup;
    const fs::path to;
    Cancel cancel;
    std::vector<std::string> hashes;
    QByteArray buffer = QByteArray(SaveBackups::ChunkSize, Qt::Uninitialized);
};

Error Finish(TreeBuilder& builder, const std::optional<Meta>& meta, Backup& out) {
    if (const auto error = builder.Finish()) {
        return error;
    }
    if (meta) {
        out.space = meta->space;
        out.journal = meta->journal;
        Describe(*meta, out.from);
        if (HasTime(*meta)) {
            // The files themselves only have the time of the backup.
            out.tree.modified = static_cast<s64>(meta->timestamp) * 1'000'000'000;
            for (auto& file : out.tree.files) {
                file.modified = out.tree.modified;
            }
        }
    }
    out.from.saved = out.tree.modified / 1'000'000;
    return out.from.is_save ? Error{} : Error{ErrorCode::NotOneSave, out.from.path};
}

Error ListZip(const fs::path& path, Backup& out) {
    QuaZip zip(PathText(path));
    ZipMeta meta;
    if (!OpenZip(zip)) {
        return Damaged(path);
    }
    if (const auto error = FindMeta(zip, path, meta)) {
        return error;
    }
    out.inner = meta.inner;
    TreeBuilder builder{out.tree, path};
    const auto error = ForEachEntry(zip, path, [&](const QuaZipFileInfo64& info) -> Error {
        auto name = info.name.toStdString();
        const bool folder = name.ends_with('/');
        if (const auto too_large = builder.Count(info.uncompressedSize)) {
            return too_large;
        }
        if (folder) {
            name.pop_back();
        }
        // Programs for Unix say there what else an entry is, such as a link.
        const auto type = (info.externalAttr >> 16) & 0170000;
        if (!CanStore(name) || (type != 0 && type != 0100000 && type != 0040000)) {
            return {ErrorCode::Unsupported, Files::FromUtf8(name)};
        }
        if (info.isEncrypted()) {
            return Damaged(path);
        }
        if (!out.inner.empty()) {
            if (name + '/' == out.inner || IsFromDesktop(name)) {
                return {};
            }
            if (!name.starts_with(out.inner)) {
                return {ErrorCode::NotOneSave, path};
            }
            name.erase(0, out.inner.size());
        }
        return builder.Add(name, folder, info.uncompressedSize,
                           info.dateTime.toMSecsSinceEpoch() * 1'000'000);
    });
    return error ? error : Finish(builder, meta.meta, out);
}

Error ListFolder(const fs::path& path, Backup& out) {
    Tree all;
    if (const auto error = Files::Scan(path, all)) {
        return error;
    }
    if (HasBadMeta(path)) {
        return Damaged(path);
    }
    TreeBuilder builder{out.tree, path};
    for (const auto& folder : all.folders) {
        if (const auto error = builder.Count(0)) {
            return error;
        }
        if (const auto error = builder.Add(folder, true, 0, 0)) {
            return error;
        }
    }
    for (const auto& entry : all.files) {
        if (const auto error = builder.Count(entry.size)) {
            return error;
        }
        if (const auto error = builder.Add(entry.path, false, entry.size, entry.modified)) {
            return error;
        }
    }
    return Finish(builder, ReadMeta(path), out);
}

Error ReadFrom(const fs::path& path, Backup& out, Cancel cancel) {
    if (const auto error = IsFolder(path) ? ListFolder(path, out) : ListZip(path, out)) {
        return error;
    }
    FileReader reader{out, {}, cancel};
    const auto error = reader.Run();
    out.hashes = reader.TakeHashes();
    return error;
}

bool IsKnownSpace(const FileSys::SaveDataSize& size) {
    return size.normal > 0 && size.normal < UnknownSpace && size.journal < UnknownSpace;
}

FileSys::SaveDataSize ReadSpace(const fs::path& save) {
    FileSys::SaveDataSize size{};
    const Common::FS::IOFile file{save / FileSys::GetSaveDataSizeFileName(),
                                  Common::FS::FileAccessMode::Read,
                                  Common::FS::FileType::BinaryFile};
    return file.IsOpen() && file.ReadObject(size) && IsKnownSpace(size) ? size
                                                                        : FileSys::SaveDataSize{};
}

/// Lichii answers a game that asks how large its save is from this record.
Error WriteSpace(const fs::path& save, const FileSys::SaveDataSize& size) {
    const auto path = save / FileSys::GetSaveDataSizeFileName();
    Common::FS::IOFile file{path, Common::FS::FileAccessMode::Write,
                            Common::FS::FileType::BinaryFile};
    return file.IsOpen() && file.WriteObject(size) && file.Close()
               ? Error{}
               : Error{ErrorCode::WriteFailed, path};
}

bool HasSameFiles(const Backup& a, const Backup& b) {
    return a.hashes == b.hashes && a.tree.folders == b.tree.folders &&
           std::ranges::equal(a.tree.files, b.tree.files, {}, &Files::FileEntry::path,
                              &Files::FileEntry::path);
}

QByteArray MakeMeta(const Save& save, const Tree& tree, const FileSys::SaveDataSize& size) {
    Meta meta{};
    meta.magic = MetaMagic;
    meta.revision = 1;
    meta.title_id = save.key.title_id;
    const auto half = [&owner = save.key.owner](std::size_t begin) {
        u64 value{};
        const auto digits = std::string_view{owner}.substr(begin, 16);
        std::from_chars(digits.data(), digits.data() + digits.size(), value, 16);
        return value;
    };
    meta.user_high = half(0);
    meta.user_low = half(16);
    meta.type =
        save.key.IsShared() ? FileSys::SaveDataType::Device : FileSys::SaveDataType::Account;
    meta.owner_id = save.key.title_id;
    meta.timestamp = static_cast<u64>(std::max<s64>(tree.modified / 1'000'000'000, 0));
    meta.space = size.normal;
    meta.journal = size.journal;
    meta.space_id = FileSys::SaveDataSpaceId::User;
    return {reinterpret_cast<const char*>(&meta), sizeof(meta)};
}

bool WriteZip(const fs::path& path, const Save& save, const Backup& backup, QByteArray meta) {
    const auto& tree = backup.tree;
    QuaZip zip(PathText(path));
    zip.setUtf8Enabled(true);
    zip.setZip64Enabled(tree.size >= 0x7000'0000);
    if (!zip.open(QuaZip::mdCreate)) {
        return false;
    }
    QBuffer record(&meta);
    if (!record.open(QIODevice::ReadOnly) ||
        !AddToZip(zip, Text(MetaName), tree.modified, &record, nullptr)) {
        return false;
    }
    for (const auto& folder : tree.folders) {
        if (!AddToZip(zip, Text(folder) + QLatin1Char('/'), tree.modified, nullptr, nullptr)) {
            return false;
        }
    }
    // While JKSV restores an empty file, it may already read from the entry after it. Nothing is
    // lost if that one is empty as well.
    auto files = tree.files;
    std::ranges::stable_partition(files, [](const auto& file) { return file.size != 0; });
    for (const auto& file : files) {
        QFile source(PathText(NativePath(save.path, PathUsage::Tree) /
                              Files::FromUtf8(file.path).make_preferred()));
        if (!source.open(QIODevice::ReadOnly) ||
            !AddToZip(zip, Text(file.path), file.modified, &source, nullptr)) {
            return false;
        }
    }
    zip.close();
    return zip.getZipError() == ZIP_OK && Files::Sync(path, false);
}

/// Gives the file a name that nothing has yet.
fs::path Publish(const fs::path& from, const fs::path& folder, std::string_view name) {
    for (int number = 1; number < 1000; ++number) {
        const auto path =
            folder / Files::FromUtf8(number == 1 ? fmt::format("{}.zip", name)
                                                 : fmt::format("{} ({}).zip", name, number));
        std::error_code ec;
        if (fs::exists(fs::symlink_status(NativePath(path), ec))) {
            continue;
        }
        // Unlike std::filesystem, Qt never replaces a file here.
        if (QFile::rename(PathText(from), PathText(path))) {
            return path;
        }
        if (!fs::exists(fs::symlink_status(NativePath(path), ec))) {
            break;
        }
    }
    return {};
}

} // Anonymous namespace

std::vector<Found> Find(const fs::path& place) {
    std::vector<Found> found;
    const auto jksv = IsFolder(place / "JKSV")                    ? place / "JKSV"
                      : EqualsIgnoringCase(NameOf(place), "JKSV") ? place
                                                                  : fs::path{};
    const auto checkpoint = IsFolder(place / "switch" / "Checkpoint")
                                ? place / "switch" / "Checkpoint"
                            : EqualsIgnoringCase(NameOf(place), "Checkpoint") ? place
                                                                              : fs::path{};
    const auto newest_first = [&found] {
        std::ranges::stable_sort(found, std::greater{}, &Found::saved);
        return std::move(found);
    };
    if (!IsFolder(place)) {
        return {Describe(place)};
    }
    if (!jksv.empty() || !checkpoint.empty()) {
        for (const auto& game : jksv.empty() ? std::vector<fs::path>{} : Children(jksv)) {
            if (IsFolder(game) && NameOf(game) != "_TRASH_") {
                AddBackupsIn(game, found);
            }
        }
        if (!checkpoint.empty()) {
            AddCheckpointGames(checkpoint / "saves", found);
            AddCheckpointGames(checkpoint / "device", found);
        }
        return newest_first();
    }
    AddCheckpointGames(place, found);
    if (!found.empty()) {
        return newest_first();
    }
    if (auto one = Describe(place); one.tool != Tool::Unknown) {
        return {std::move(one)};
    }
    // The folder of one game holds several backups.
    AddBackupsIn(place, found);
    const bool is_game =
        CheckpointTitle(place) || EqualsIgnoringCase(NameOf(place.parent_path()), "JKSV") ||
        std::ranges::any_of(found, [](const Found& backup) { return backup.title_id.has_value(); });
    if (is_game) {
        return newest_first();
    }
    return {Describe(place)};
}

Error Read(const Found& found, Backup& out, Cancel cancel) {
    out = {.from = found};
    if (!found.is_save) {
        return {ErrorCode::NotOneSave, found.path};
    }
    try {
        if (const auto error = ReadFrom(found.path, out, cancel)) {
            return error;
        }
    } catch (const std::exception& e) {
        LOG_ERROR(Frontend, "Could not read a console save: {}", e.what());
        return Damaged(found.path);
    }
    return {};
}

Outcome Import(const Folders& folders, const Save& save, const Backup& backup, std::size_t keep) {
    return SaveBackups::Replace(
        folders, save, backup.tree.size,
        [&](const fs::path& to) -> Error {
            FileReader reader{backup, to, nullptr};
            if (const auto error = reader.Run()) {
                return error;
            }
            if (reader.TakeHashes() != backup.hashes) {
                return Damaged(backup.from.path);
            }
            const FileSys::SaveDataSize theirs{backup.space, backup.journal};
            const auto size = IsKnownSpace(theirs) ? theirs : ReadSpace(save.path);
            return IsKnownSpace(size) ? WriteSpace(to, size) : Error{};
        },
        keep);
}

bool IsSameName(std::string_view a, std::string_view b) {
    const auto plain = [](std::string_view name) {
        QString letters;
        auto text = Text(name);
        text.remove(QChar(0x2122)).replace(QChar(0x00D7), QLatin1Char('x'));
        for (const QChar c : text.normalized(QString::NormalizationForm_KD)) {
            if (c.isLetterOrNumber()) {
                letters += c.toCaseFolded();
            }
        }
        return letters;
    };
    const auto first = plain(a);
    return !first.isEmpty() && first == plain(b);
}

Target FindTarget(const fs::path& place, u64 title_id, std::string_view game) {
    const auto jksv = JksvFolder(place);
    if (jksv.empty()) {
        return {.folder = place, .on_card = false};
    }
    fs::path named;
    for (const auto& folder : Children(jksv)) {
        if (!IsFolder(folder) || NameOf(folder) == "_TRASH_") {
            continue;
        }
        std::optional<u64> holds;
        for (const auto& path : Children(folder)) {
            if ((holds = Describe(path).title_id)) {
                break;
            }
        }
        if (holds) {
            if (Files::BaseTitle(*holds) == Files::BaseTitle(title_id)) {
                return {.folder = folder, .on_card = true};
            }
            continue;
        }
        std::error_code ec;
        if (IsSameName(NameOf(folder), game) ||
            IsSameName(NameOf(folder), fmt::format("{:016X}", title_id)) ||
            fs::equivalent(NativePath(folder), NativePath(place), ec)) {
            named = folder;
        }
    }
    return {.folder = named, .on_card = true};
}

Error Export(const Folders& folders, const Save& save, const fs::path& folder,
             std::string_view name, Exported& out) {
    out = {};
    Files::ChangeLock lock;
    if (const auto error = Files::TakeChangeLock(folders.state, save.key.title_id, lock)) {
        return error;
    }
    if (const auto error = Files::RepairTitle(folders.state, save.key.title_id)) {
        return error;
    }
    if (!IsFolder(save.path)) {
        return {ErrorCode::SaveFolderMissing, save.path};
    }
    std::error_code ec;
    if (IsInside(folder, save.path)) {
        return {ErrorCode::WriteFailed, folder};
    }
    if (HasBadMeta(save.path)) {
        // A record that came along with a backup can go, but this is a file of the game.
        return {ErrorCode::Unsupported, save.path / MetaName};
    }
    Backup ours{.from = {.path = save.path}};
    if (const auto error = ReadFrom(save.path, ours, nullptr)) {
        return error;
    }
    const auto space = fs::space(NativePath(folder), ec);
    if (!ec && space.available < ours.tree.size + SpareRoom) {
        return {ErrorCode::NoRoom, folder, ours.tree.size + SpareRoom, space.available};
    }
    // JKSV would offer half a file to restore if its name ended in ".zip".
    const auto part = folder / fmt::format(".lichii-{:016x}.part", Common::Random::Random64(0));
    SCOPE_EXIT {
        fs::remove(NativePath(part), ec);
    };
    const auto size = ReadSpace(save.path);
    if (!WriteZip(part, save, ours, MakeMeta(save, ours.tree, size))) {
        return {ErrorCode::WriteFailed, folder};
    }
    Backup written{.from = {.path = part}};
    if (ReadFrom(part, written, nullptr) || !HasSameFiles(ours, written)) {
        return Damaged(folder);
    }
    out.path = Publish(part, folder, name);
    if (out.path.empty() || !Files::Sync(folder, true)) {
        return {ErrorCode::WriteFailed, folder};
    }
    out.size = ours.tree.size;
    out.files = static_cast<u32>(ours.tree.files.size());
    u64 needed = ours.tree.folders.size() * SaveBlock;
    for (const auto& file : ours.tree.files) {
        needed += (file.size + SaveBlock - 1) / SaveBlock * SaveBlock;
    }
    out.larger = size.normal != 0 && needed > size.normal;
    LOG_INFO(Frontend, "Wrote save {:016X} for a console ({} files, {} bytes)", save.key.title_id,
             out.files, out.size);
    return {};
}

} // namespace QtCommon::ConsoleSaves
