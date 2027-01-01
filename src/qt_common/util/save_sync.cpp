// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <charconv>
#include <system_error>

#include <QCryptographicHash>
#include <QFile>
#include <QTemporaryDir>
#include <QUuid>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "common/fs/file.h"
#include "common/fs/host_path.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "qt_common/util/save_archive.h"
#include "qt_common/util/save_sync.h"

namespace QtCommon::SaveSync {

namespace fs = std::filesystem;
namespace Backups = SaveBackups;
namespace Files = FrontendCommon::SaveFiles;
using Common::FS::NativePath;
using Json = nlohmann::json;

namespace {

/// A few hundred games take less than a megabyte.
constexpr u64 MaxCatalogSize = 16 * 1024 * 1024;
constexpr std::size_t IdDigits = 16;
constexpr std::size_t PlayerDigits = 32;
const std::string PcsFolder = "pcs";
const std::string SavesFolder = "saves";
const std::string Everyone(PlayerDigits, '0');

/// The newest version of each PC that a save builds on.
using Vector = std::map<std::string, u64>;

bool Includes(const Vector& vector, const Vector& other) {
    return std::ranges::all_of(other, [&](const auto& entry) {
        const auto it = vector.find(entry.first);
        return it != vector.end() && it->second >= entry.second;
    });
}

void Join(Vector& vector, const Vector& other) {
    for (const auto& [pc, number] : other) {
        vector[pc] = std::max(vector[pc], number);
    }
}

/// A ZIP at the place.
struct Sent {
    u64 number = 0;
    std::string contents;
    std::string sha256;
    u64 archive_size = 0;
    s64 saved = 0;
    u64 size = 0;
    u32 files = 0;
};

struct Entry {
    /// Of the first version.
    Vector vector;
    /// The newest first. Never empty.
    std::vector<Sent> versions;
};

/// The file of one PC.
struct Catalog {
    std::string id;
    std::string name;
    /// Grows each time that the PC writes this file.
    u64 counter = 0;
    /// The names of the players by their id.
    std::map<std::string, std::string> players;
    std::map<std::string, Entry> saves;
};

/// What a save was when it was last the same here and there.
struct Base {
    Vector vector;
    std::string contents;
    /// The save was deleted here. What the game saves next starts over and continues nothing.
    bool gone = false;
};

/// What this PC knows, in one file.
struct Known {
    struct Machine {
        /// Has our file if `written`. Otherwise the last write of it may have failed.
        Catalog catalog;
        bool written = false;
        /// The last number that was given out. Stored before its first use.
        u64 counter = 0;
    };
    /// A Lichii folder on a USB drive is at home on several PCs.
    std::map<std::string, Machine> machines;
    /// The place had files of at least one PC.
    bool seen = false;
    std::map<std::string, Base> saves;
};

bool IsHex(std::string_view text, std::size_t digits) {
    return text.size() == digits && std::ranges::all_of(text, [](char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
           });
}

std::string ItemId(u64 title_id, const std::string& player) {
    return fmt::format("{:016X}-{}", title_id, player);
}

struct ItemParts {
    u64 title_id = 0;
    std::string player;
};

std::optional<ItemParts> ParseItemId(std::string_view id) {
    if (id.size() != IdDigits + 1 + PlayerDigits || id[IdDigits] != '-' ||
        !IsHex(id.substr(0, IdDigits), IdDigits) ||
        !IsHex(id.substr(IdDigits + 1), PlayerDigits)) {
        return std::nullopt;
    }
    ItemParts parts{.player = std::string{id.substr(IdDigits + 1)}};
    std::from_chars(id.data(), id.data() + IdDigits, parts.title_id, 16);
    return Files::IsGame(parts.title_id) ? std::optional{std::move(parts)} : std::nullopt;
}

std::string ArchiveName(const std::string& item, const std::string& pc, u64 number) {
    return fmt::format("{}/{}-{:06}-{}.zip", SavesFolder, item, number, pc);
}

std::string CatalogName(const std::string& pc) {
    return fmt::format("{}/{}.json", PcsFolder, pc);
}

/// A name that another PC wrote, for the screen: one short line.
std::string CleanName(const std::string& text) {
    auto name = QString::fromUtf8(text).simplified();
    name.removeIf([](QChar c) { return !c.isPrint(); });
    return name.left(60).toStdString();
}

Json ToJson(const Catalog& catalog) {
    auto saves = Json::object();
    for (const auto& [id, entry] : catalog.saves) {
        auto versions = Json::array();
        for (const auto& sent : entry.versions) {
            versions.push_back({{"number", sent.number},
                                {"contents", sent.contents},
                                {"sha256", sent.sha256},
                                {"archive_size", sent.archive_size},
                                {"saved", sent.saved},
                                {"size", sent.size},
                                {"files", sent.files}});
        }
        saves[id] = {{"builds_on", entry.vector}, {"versions", std::move(versions)}};
    }
    return {{"format", 1},
            {"id", catalog.id},
            {"name", catalog.name},
            {"counter", catalog.counter},
            {"players", catalog.players},
            {"saves", std::move(saves)}};
}

/// Throws if something is missing. Leaves out saves that make no sense.
Catalog CatalogFromJson(const Json& json) {
    Catalog catalog;
    if (json.at("format") != 1) {
        throw std::runtime_error("unknown format");
    }
    catalog.id = json.at("id");
    catalog.name = CleanName(json.at("name"));
    catalog.counter = json.at("counter");
    for (const auto& [id, name] : json.at("players").items()) {
        if (IsHex(id, PlayerDigits)) {
            catalog.players[id] = CleanName(name);
        }
    }
    for (const auto& [id, value] : json.at("saves").items()) {
        Entry entry{.vector = value.at("builds_on"), .versions = {}};
        for (const auto& version : value.at("versions")) {
            entry.versions.push_back({.number = version.at("number"),
                                      .contents = version.at("contents"),
                                      .sha256 = version.at("sha256"),
                                      .archive_size = version.at("archive_size"),
                                      .saved = version.at("saved"),
                                      .size = version.at("size"),
                                      .files = version.at("files")});
        }
        if (ParseItemId(id) && !entry.versions.empty() &&
            !entry.versions.front().contents.empty()) {
            catalog.saves[id] = std::move(entry);
        }
    }
    return catalog;
}

fs::path SyncFolder(const fs::path& state) {
    return state / "sync";
}

fs::path KnownFile(const fs::path& state) {
    return SyncFolder(state) / "known.json";
}

fs::path SettingsFile(const fs::path& state) {
    return SyncFolder(state) / "settings.json";
}

std::optional<Json> ReadJson(const fs::path& path) {
    const Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read,
                                  Common::FS::FileType::BinaryFile};
    if (!file.IsOpen()) {
        return std::nullopt;
    }
    auto json = Json::parse(file.ReadString(file.GetSize()), nullptr, false);
    return json.is_object() ? std::optional{std::move(json)} : std::nullopt;
}

bool WriteJson(const fs::path& path, const Json& json) {
    std::error_code ec;
    fs::create_directories(NativePath(path.parent_path()), ec);
    return Files::WriteDurably(path, json.dump(1, ' ', false, Json::error_handler_t::replace));
}

Known ReadKnown(const fs::path& state) {
    const auto json = ReadJson(KnownFile(state));
    if (!json) {
        return {};
    }
    try {
        Known known;
        known.seen = json->at("seen");
        for (const auto& [id, base] : json->at("saves").items()) {
            if (!ParseItemId(id)) {
                continue;
            }
            known.saves[id] = {base.at("builds_on"), base.at("contents"), base.at("gone")};
        }
        for (const auto& [name, machine] : json->at("machines").items()) {
            known.machines[name] = {CatalogFromJson(machine.at("catalog")),
                                    machine.at("written"), machine.at("counter")};
        }
        return known;
    } catch (...) {
        // Without it this PC is a new one to the others, and the player gets a question wherever
        // two saves differ.
        LOG_ERROR(Frontend, "The record of synced saves is damaged");
        return {};
    }
}

bool WriteKnown(const fs::path& state, const Known& known) {
    auto saves = Json::object();
    for (const auto& [id, base] : known.saves) {
        saves[id] = {
            {"builds_on", base.vector}, {"contents", base.contents}, {"gone", base.gone}};
    }
    auto machines = Json::object();
    for (const auto& [name, machine] : known.machines) {
        machines[name] = {{"catalog", ToJson(machine.catalog)},
                          {"written", machine.written},
                          {"counter", machine.counter}};
    }
    return WriteJson(KnownFile(state), {{"format", 1},
                                        {"seen", known.seen},
                                        {"saves", std::move(saves)},
                                        {"machines", std::move(machines)}});
}

bool HashFile(const fs::path& path, std::string& hash, u64& size) {
    QFile file(Backups::PathText(path));
    QCryptographicHash sha(QCryptographicHash::Sha256);
    if (!file.open(QIODevice::ReadOnly) || !sha.addData(&file)) {
        return false;
    }
    size = static_cast<u64>(file.size());
    hash = sha.result().toHex().toStdString();
    return true;
}

/// The same version, or the same contents, at the place. `sources` say where its ZIP is.
struct Head {
    Vector vector;
    std::string contents;
    std::vector<std::pair<const Catalog*, const Sent*>> sources;
};

struct Decision {
    State state = State::UpToDate;
    /// What the save here builds on.
    Vector vector;
    /// Whether the save here is a version that has no number yet.
    bool changed = false;
    bool deleted_here = false;
    /// What the player can get or choose from.
    std::vector<Head> heads;
};

/// Leaves out every version that another one continues, and joins those with the same contents.
std::vector<Head> Newest(const std::vector<Head>& all) {
    std::vector<Head> newest;
    for (const auto& head : all) {
        if (std::ranges::any_of(all, [&](const Head& other) {
                return Includes(other.vector, head.vector) && !Includes(head.vector, other.vector);
            })) {
            continue;
        }
        const auto same = std::ranges::find(newest, head.contents, &Head::contents);
        if (same == newest.end()) {
            newest.push_back(head);
            continue;
        }
        Join(same->vector, head.vector);
        same->sources.insert(same->sources.end(), head.sources.begin(), head.sources.end());
    }
    return newest;
}

/// `contents` is the save here, or empty for none.
Decision Decide(const Base* base, const std::string& contents, const std::vector<Head>& all) {
    Decision result;
    if (base && (!base->gone || contents.empty() || contents == base->contents)) {
        result.vector = base->vector;
    }
    result.changed = contents != (base ? base->contents : std::string{});
    result.heads = Newest(all);
    if (contents.empty()) {
        result.deleted_here = base && !base->contents.empty();
        result.state = result.heads.empty()       ? State::UpToDate
                       : result.heads.size() == 1 ? State::Newer
                                                  : State::TwoVersions;
        return result;
    }
    for (const auto& head : all) {
        // Both PCs have the same save, however they got it.
        if (head.contents == contents && !Includes(result.vector, head.vector)) {
            Join(result.vector, head.vector);
            result.changed = false;
        }
    }
    const auto same_version = [&](const Head& head) {
        return Includes(result.vector, head.vector) && Includes(head.vector, result.vector);
    };
    std::erase_if(result.heads, [&](const Head& head) {
        // The same version with other contents can't be. If it is, the player has to look.
        return head.contents == contents || (Includes(result.vector, head.vector) &&
                                             (result.changed || !same_version(head)));
    });
    if (result.heads.empty()) {
        const bool there = std::ranges::any_of(all, [&](const Head& head) {
            return head.contents == contents && Includes(head.vector, result.vector);
        });
        result.state = result.changed || !there ? State::GoesUp : State::UpToDate;
    } else if (result.heads.size() == 1 && !result.changed &&
               Includes(result.heads.front().vector, result.vector) &&
               !same_version(result.heads.front())) {
        result.state = State::Newer;
    } else {
        result.state = State::TwoVersions;
    }
    return result;
}

Error FromRemote(RemoteError error) {
    Error out{.problem = error.problem, .detail = std::move(error.detail)};
    if (error.problem == Problem::Local) {
        out.local = {Backups::ErrorCode::WriteFailed, Files::FromUtf8(out.detail)};
    }
    return out;
}

Error FromLocal(Backups::Error error) {
    return {.problem = Problem::Local, .local = std::move(error)};
}

/// Whether trying the next save makes no sense.
bool EndsTheRun(const Error& error) {
    switch (error.problem) {
    case Problem::Unreachable:
    case Problem::NoServer:
    case Problem::Untrusted:
    case Problem::WrongAddress:
    case Problem::SignIn:
    case Problem::NoRclone:
    case Problem::Rclone:
    case Problem::NoFolder:
    case Problem::NoRoom:
    case Problem::NotAllowed:
    case Problem::Cancelled:
        return true;
    default:
        return false;
    }
}

/// One look at the place, and the changes that follow from it.
class Session final {
public:
    explicit Session(const Context& context_)
        : context{context_}, settings{ReadSettings(context.folders.state)} {}

    /// Only one thread or window changes something at a time.
    Error Lock() {
        const auto path = context.folders.state / "locks" / "sync";
        switch (lock.TryFor(path, true, std::chrono::seconds(3))) {
        case Files::FileLock::Outcome::Locked:
            break;
        case Files::FileLock::Outcome::Held:
            return {Problem::Busy};
        case Files::FileLock::Outcome::Failed:
            return FromLocal({Backups::ErrorCode::WriteFailed, path});
        }
        work = SyncFolder(context.folders.state) / "work";
        std::error_code ec;
        fs::remove_all(NativePath(work, Common::FS::PathUsage::Tree), ec);
        fs::create_directories(NativePath(work), ec);
        return ec ? FromLocal({Backups::ErrorCode::WriteFailed, work}) : Error{};
    }

    /// Reads the files of all PCs.
    Error ReadPlace() {
        QTemporaryDir folder;
        if (!folder.isValid()) {
            return FromLocal({Backups::ErrorCode::WriteFailed,
                              fs::path{folder.path().toStdU16String()}});
        }
        const fs::path root{folder.path().toStdU16String()};
        if (auto error = context.remote->GetAll(PcsFolder, root, MaxCatalogSize, context.stop)) {
            return FromRemote(std::move(error));
        }
        std::error_code ec;
        for (fs::directory_iterator it(NativePath(root), ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto id = Common::FS::PathToUTF8String(it->path().stem());
            if (!IsHex(id, IdDigits) || it->path().extension() != ".json") {
                continue;
            }
            found.insert(id);
            const auto json = ReadJson(it->path());
            try {
                if (auto catalog = CatalogFromJson(json.value()); catalog.id == id) {
                    others[id] = std::move(catalog);
                }
            } catch (...) {
                LOG_WARNING(Frontend, "Save sync can't read the file of PC {}", id);
            }
        }
        return {};
    }

    /// `fresh` is for a place that this PC starts to use. What it knows about the versions of the
    /// other PCs stays true there.
    Error Open(bool fresh = false) {
        if (auto error = ReadPlace()) {
            return error;
        }
        known = ReadKnown(context.folders.state);
        if (fresh) {
            known.seen = false;
            for (auto& [name, each] : known.machines) {
                each.catalog.saves.clear();
                each.written = false;
            }
        }
        if (found.empty() && known.seen) {
            return {Problem::Emptied};
        }
        known.seen = known.seen || !found.empty();
        machine = &known.machines[context.machine];
        auto& own = machine->catalog;
        if (const auto there = others.find(own.id);
            there != others.end() && there->second.counter > machine->counter) {
            // Our file is ahead of us: this is an older copy of Lichii's folder. What the other one
            // did since then counts as another PC.
            LOG_WARNING(Frontend, "Save sync goes on under a new id");
            *machine = {};
        }
        if (own.id.empty()) {
            own.id = QUuid::createUuid().toString(QUuid::Id128).left(IdDigits).toStdString();
        }
        if (machine->written && !found.contains(own.id)) {
            // Somebody removed it, and the ZIPs may be gone too.
            own.saves.clear();
            machine->written = false;
        }
        const auto there = others.find(own.id);
        unsent = !own.saves.empty() &&
                 (there == others.end() || there->second.counter != own.counter);
        if (fresh && there != others.end()) {
            own.saves = std::move(there->second.saves);
        }
        // Otherwise ours is never older than the one there.
        others.erase(own.id);
        return {};
    }

    /// Remembers which saves were deleted here. Needs no connection.
    Error NoteDeleted() {
        known = ReadKnown(context.folders.state);
        bool changed = false;
        for (auto& [id, base] : known.saves) {
            const auto parts = *ParseItemId(id);
            const auto owner = OwnerOf(parts.player);
            if (base.gone || !owner) {
                continue;
            }
            const auto path = Files::FindSave(context.save_root, {parts.title_id, *owner});
            std::error_code ec;
            Backups::Tree tree;
            base.gone = !fs::exists(NativePath(path), ec) ? !ec
                                                          : !Files::Scan(path, tree) && tree.IsEmpty();
            changed = changed || base.gone;
        }
        return changed ? Store() : Error{};
    }

    /// Forgets ZIPs of this PC that are not there in full, so that they go up again.
    Error CheckSent() {
        std::vector<RemoteFile> files;
        if (auto error = context.remote->List(SavesFolder, files, context.stop)) {
            return FromRemote(std::move(error));
        }
        std::map<std::string, u64> sizes;
        for (const auto& file : files) {
            sizes[SavesFolder + "/" + file.name] = file.size;
        }
        std::erase_if(machine->catalog.saves, [&](const auto& save) {
            const auto& sent = save.second.versions.front();
            const auto it = sizes.find(ArchiveName(save.first, machine->catalog.id, sent.number));
            return it == sizes.end() || it->second != sent.archive_size;
        });
        return {};
    }

    std::vector<Item> Items(std::optional<u64> title_id) const {
        std::vector<Item> items;
        const auto wanted = [&](u64 title) {
            return Files::IsGame(title) &&
                   (!title_id || Files::BaseTitle(title) == Files::BaseTitle(*title_id));
        };
        for (auto& save : Files::FindSaves(context.save_root)) {
            const auto player = PlayerOf(save.key);
            if (!wanted(save.key.title_id) || !player) {
                continue;
            }
            auto& item = items.emplace_back();
            item.id = ItemId(save.key.title_id, *player);
            item.save = std::move(save);
        }
        std::set<std::string> ids;
        for (const auto& item : items) {
            ids.insert(item.id);
        }
        ForEachCatalog([&](const Catalog& catalog) {
            for (const auto& [id, entry] : catalog.saves) {
                const auto parts = *ParseItemId(id);
                const auto owner = OwnerOf(parts.player);
                if (!wanted(parts.title_id) || !owner || !ids.insert(id).second) {
                    continue;
                }
                const Backups::SaveKey key{parts.title_id, *owner};
                const auto path = Files::FindSave(context.save_root, key);
                // The newer folder layout calls the same save by another title.
                const auto same = std::ranges::find(
                    items, path, [](const Item& item) -> const auto& { return item.save.path; });
                if (same == items.end()) {
                    items.push_back({.id = id, .save = {key, path}});
                } else if (!HasHeads(same->id)) {
                    same->id = id;
                }
            }
        });
        for (auto& item : items) {
            Compare(item);
        }
        std::erase_if(items, [](const Item& item) {
            return item.here.contents.empty() && item.there.empty() && !item.error;
        });
        return items;
    }

    /// Reads the save and fills in the rest of the item.
    Decision Compare(Item& item) const {
        item.there.clear();
        item.error = {};
        item.here = {.pc = settings.pc_name};
        Backups::Tree tree;
        std::error_code ec;
        if (fs::exists(NativePath(item.save.path), ec)) {
            auto error = Files::Scan(item.save.path, tree);
            if (!error && !tree.IsEmpty()) {
                item.here.saved = tree.modified / 1'000'000;
                item.here.size = tree.size;
                item.here.files = static_cast<u32>(tree.files.size());
                error = Backups::ReadContents(context.folders, item.save, item.here.contents);
            }
            if (error) {
                item.error = FromLocal(error);
                item.state = State::UpToDate;
                return {};
            }
        }
        const auto base = known.saves.find(item.id);
        auto decision = Decide(base == known.saves.end() ? nullptr : &base->second,
                               item.here.contents, Heads(item.id));
        item.state = settings.off.contains(item.id) ? State::Off : decision.state;
        item.deleted_here = decision.deleted_here;
        for (const auto& head : decision.heads) {
            const auto& [catalog, sent] = head.sources.front();
            item.there.push_back(
                {catalog->name, sent->saved, sent->size, sent->files, sent->contents});
        }
        return decision;
    }

    /// Makes the save at the place the one here, and keeps the one that is here now.
    Error Take(const Item& item, const Decision& decision, const Head& head) {
        // First, since a new backup can push out the version that comes down.
        if (decision.state == State::TwoVersions && !item.here.contents.empty()) {
            if (auto error = KeepOurs(item)) {
                return error;
            }
        }
        Backups::Version version;
        if (auto error = Fetch(item, head, version)) {
            return error;
        }
        if (context.stop.stop_requested()) {
            return {Problem::Cancelled};
        }
        const auto outcome = Backups::Restore(context.folders, item.save, version.id, context.keep,
                                              item.here.contents);
        if (outcome.error) {
            return FromLocal(outcome.error);
        }
        Base base{decision.vector, head.contents};
        Join(base.vector, head.vector);
        known.saves[item.id] = std::move(base);
        if (Store()) {
            // The next look sees that both have the same save.
            LOG_WARNING(Frontend, "Save sync could not note the save it took for {}", item.id);
        }
        return {};
    }

    /// Pins a backup of the save here, which the player did not choose.
    Error KeepOurs(const Item& item) const {
        const auto made = Backups::BackUpWhole(context.folders, item.save, context.keep,
                                               Backups::Kind::BeforeRestore);
        if (made.error) {
            return FromLocal(made.error);
        }
        if (made.version->contents != item.here.contents) {
            return {Problem::Outdated};
        }
        const auto error = Pin(item, *made.version, settings.pc_name);
        return error ? FromLocal(error) : Error{};
    }

    /// Gets every version that the player did not choose and pins it.
    Error KeepOthers(const Item& item, const Decision& decision, const std::string& chosen) {
        for (const auto& head : decision.heads) {
            if (head.contents == chosen) {
                continue;
            }
            Backups::Version version;
            if (auto error = Fetch(item, head, version)) {
                return error;
            }
            if (const auto error = Pin(item, version, head.sources.front().first->name)) {
                return FromLocal(error);
            }
        }
        return {};
    }

    /// Notes that the save here is a version that is known already.
    Error Agree(const Item& item, const Decision& decision) {
        auto& base = known.saves[item.id];
        if (base.contents == item.here.contents && base.vector == decision.vector && !base.gone) {
            return {};
        }
        base = {decision.vector, item.here.contents};
        return Store();
    }

    /// Notes the save that is here now as a version that continues all of these.
    Error Settle(const Item& item, Vector vector, const std::vector<Head>& heads,
                 const std::string& contents) {
        for (const auto& head : heads) {
            Join(vector, head.vector);
        }
        vector[machine->catalog.id] = ++machine->counter;
        known.saves[item.id] = {std::move(vector), contents};
        return Store();
    }

    /// Sends the version in `known`.
    Error Send(const Item& item) {
        const auto base = known.saves.at(item.id);
        const auto archive = work / "up.zip";
        const auto copy = [&](const Backups::Version& version) {
            return Backups::CopyOut(context.folders, item.save.key, version.id, archive);
        };
        std::optional<Backups::Version> version;
        for (auto& each : Backups::List(context.folders, item.save.key)) {
            // Only the copy shows whether the files in it are damaged.
            if (!each.damaged && each.contents == base.contents && !copy(each)) {
                version = std::move(each);
                break;
            }
        }
        if (!version) {
            auto outcome = Backups::BackUpWhole(context.folders, item.save, context.keep,
                                                Backups::Kind::Synced);
            if (outcome.error) {
                return FromLocal(outcome.error);
            }
            version = std::move(outcome.version);
            if (version->contents != base.contents) {
                return FromLocal({Backups::ErrorCode::SaveChanged, item.save.path});
            }
            if (const auto error = copy(*version)) {
                return FromLocal(error);
            }
        }
        Sent sent{.number = ++machine->counter,
                  .contents = base.contents,
                  .saved = version->saved,
                  .size = version->size,
                  .files = version->files};
        if (!HashFile(archive, sent.sha256, sent.archive_size)) {
            return FromLocal({Backups::ErrorCode::ReadFailed, archive});
        }
        if (auto error = Store()) {
            return error;
        }
        auto& own = machine->catalog;
        if (auto error = context.remote->Put(archive, ArchiveName(item.id, own.id, sent.number),
                                             context.stop)) {
            return FromRemote(std::move(error));
        }
        auto& entry = own.saves[item.id];
        entry.vector = base.vector;
        entry.versions.insert(entry.versions.begin(), std::move(sent));
        std::vector<Sent> old;
        while (entry.versions.size() > VersionsThere) {
            old.push_back(std::move(entry.versions.back()));
            entry.versions.pop_back();
        }
        if (auto error = SendCatalog()) {
            return error;
        }
        for (const auto& version_there : old) {
            if (const auto error = context.remote->Remove(
                    ArchiveName(item.id, own.id, version_there.number), context.stop)) {
                LOG_WARNING(Frontend, "Save sync could not remove an old version: {}",
                            error.detail);
            }
        }
        return {};
    }

    Error SendCatalog() {
        auto& own = machine->catalog;
        own.name = settings.pc_name;
        own.players.clear();
        for (const auto& [owner, player] : settings.players) {
            own.players[player.id] = player.name;
        }
        own.counter = ++machine->counter;
        unsent = true;
        if (auto error = Store()) {
            return error;
        }
        const auto file = work / "pc.json";
        if (!WriteJson(file, ToJson(own))) {
            return FromLocal({Backups::ErrorCode::WriteFailed, file});
        }
        if (auto error = context.remote->Put(file, CatalogName(own.id), context.stop)) {
            return FromRemote(std::move(error));
        }
        unsent = false;
        machine->written = true;
        known.seen = true;
        return Store();
    }

    Error Store() const {
        return WriteKnown(context.folders.state, known)
                   ? Error{}
                   : FromLocal({Backups::ErrorCode::WriteFailed, KnownFile(context.folders.state)});
    }

    /// Whether the file of this PC at the place is behind.
    bool HasUnsent() const {
        return unsent;
    }

    void Use(const Settings& next) {
        settings = next;
    }

    void Describe(Preview& out) {
        const auto machines = ReadKnown(context.folders.state).machines;
        if (const auto own = machines.find(context.machine); own != machines.end()) {
            others.erase(own->second.catalog.id);
        }
        std::map<std::string, Preview::Found> players;
        for (const auto& [id, catalog] : others) {
            out.pcs.push_back(catalog.name);
            for (const auto& [player, name] : catalog.players) {
                auto& entry = players[player];
                entry.player = {player, name};
                entry.pcs.push_back(catalog.name);
            }
        }
        for (auto& [id, entry] : players) {
            out.players.push_back(std::move(entry));
        }
    }

private:
    template <typename F>
    void ForEachCatalog(F&& visit) const {
        visit(machine->catalog);
        for (const auto& [id, catalog] : others) {
            visit(catalog);
        }
    }

    std::vector<Head> Heads(const std::string& item) const {
        std::vector<Head> heads;
        ForEachCatalog([&](const Catalog& catalog) {
            if (const auto it = catalog.saves.find(item); it != catalog.saves.end()) {
                const auto& sent = it->second.versions.front();
                heads.push_back({it->second.vector, sent.contents, {{&catalog, &sent}}});
            }
        });
        return heads;
    }

    bool HasHeads(const std::string& item) const {
        return !Heads(item).empty();
    }

    std::optional<std::string> PlayerOf(const Backups::SaveKey& key) const {
        if (key.IsShared()) {
            return Everyone;
        }
        const auto it = settings.players.find(key.owner);
        return it == settings.players.end() ? std::nullopt : std::optional{it->second.id};
    }

    std::optional<std::string> OwnerOf(const std::string& player) const {
        if (player == Everyone) {
            return Everyone;
        }
        const auto it = std::ranges::find(settings.players, player,
                                          [](const auto& entry) { return entry.second.id; });
        return it == settings.players.end() ? std::nullopt : std::optional{it->first};
    }

    /// Makes a version at the place a checked backup here.
    Error Fetch(const Item& item, const Head& head, Backups::Version& out) {
        const auto versions = Backups::List(context.folders, item.save.key);
        if (std::ranges::find(versions, head.contents, &Backups::Version::contents) !=
            versions.end()) {
            if (auto outcome = Backups::Receive(context.folders, item.save, {},
                                                head.contents, {});
                !outcome.error) {
                out = *std::move(outcome.version);
                return {};
            }
        }
        const auto file = work / "down.zip";
        Error last{Problem::NotThereYet};
        for (const auto& [catalog, sent] : head.sources) {
            if (auto error = context.remote->Get(ArchiveName(item.id, catalog->id, sent->number),
                                                 file, context.stop)) {
                if (error.problem != Problem::Missing) {
                    last = FromRemote(std::move(error));
                }
                continue;
            }
            std::string hash;
            u64 size = 0;
            if (!HashFile(file, hash, size) || size != sent->archive_size ||
                hash != sent->sha256) {
                continue;
            }
            auto outcome = Backups::Receive(context.folders, item.save, file,
                                            head.contents, catalog->name);
            if (!outcome.error) {
                out = *std::move(outcome.version);
                return {};
            }
            last = FromLocal(outcome.error);
        }
        return last;
    }

    Backups::Error Pin(const Item& item, const Backups::Version& version,
                       const std::string& name) const {
        return Backups::Change(context.folders, item.save.key, version.id,
                               version.name.empty() ? name : version.name, true);
    }

    const Context& context;
    Settings settings;
    Known known;
    Known::Machine* machine = nullptr;
    bool unsent = false;
    /// The PCs that have a file at the place, readable or not.
    std::set<std::string> found;
    /// The files of the other PCs.
    std::map<std::string, Catalog> others;
    fs::path work;
    Files::FileLock lock;
};

/// Runs `change` and turns what it throws, such as a full memory, into an error.
template <typename F>
Error Guarded(F&& change) {
    try {
        return change();
    } catch (const std::exception& error) {
        LOG_ERROR(Frontend, "Save sync stopped: {}", error.what());
        return {Problem::Failed, error.what()};
    }
}

} // Anonymous namespace

bool HasPassword(const Settings& settings) {
    return (settings.kind == PlaceKind::WebDav && !settings.user.empty()) ||
           (settings.kind == PlaceKind::Rclone && settings.rclone_locked);
}

NLOHMANN_JSON_SERIALIZE_ENUM(PlaceKind, {{PlaceKind::Folder, "folder"},
                                         {PlaceKind::WebDav, "webdav"},
                                         {PlaceKind::Rclone, "rclone"}})

Settings ReadSettings(const fs::path& state) {
    const auto json = ReadJson(SettingsFile(state));
    if (!json) {
        return {};
    }
    try {
        Settings settings;
        settings.on = json->at("on");
        settings.kind = json->value("kind", PlaceKind::Folder);
        settings.folder = json->at("folder");
        settings.address = json->value("address", std::string{});
        settings.user = json->value("user", std::string{});
        settings.program = json->value("program", std::string{});
        settings.rclone_locked = json->value("rclone_locked", false);
        settings.password_in_file = json->value("password_in_file", false);
        settings.pc_name = json->at("pc_name");
        for (const auto& [owner, player] : json->at("players").items()) {
            settings.players[owner] = {player.at("id"), player.at("name")};
        }
        for (const auto& id : json->at("off")) {
            settings.off.insert(id);
        }
        return settings;
    } catch (...) {
        LOG_ERROR(Frontend, "The settings of save sync are damaged, so it is off");
        return {};
    }
}

bool WriteSettings(const fs::path& state, const Settings& settings) {
    auto players = Json::object();
    for (const auto& [owner, player] : settings.players) {
        players[owner] = {{"id", player.id}, {"name", player.name}};
    }
    return WriteJson(SettingsFile(state), {{"on", settings.on},
                                           {"kind", settings.kind},
                                           {"program", settings.program},
                                           {"rclone_locked", settings.rclone_locked},
                                           {"folder", settings.folder},
                                           {"address", settings.address},
                                           {"user", settings.user},
                                           {"password_in_file", settings.password_in_file},
                                           {"pc_name", settings.pc_name},
                                           {"players", std::move(players)},
                                           {"off", settings.off}});
}

Error Look(const Context& context, Preview& out) {
    return Guarded([&]() -> Error {
        Session session{context};
        if (auto error = session.ReadPlace()) {
            return error;
        }
        session.Describe(out);
        return {};
    });
}

Error Connect(const Context& context, const Settings& settings) {
    return Guarded([&]() -> Error {
        Session session{context};
        if (auto error = session.Lock()) {
            return error;
        }
        if (auto error = session.Open(true)) {
            return error;
        }
        session.Use(settings);
        if (auto error = session.SendCatalog()) {
            return error;
        }
        return WriteSettings(context.folders.state, settings)
                   ? Error{}
                   : FromLocal({Backups::ErrorCode::WriteFailed,
                                SettingsFile(context.folders.state)});
    });
}

Error StartAgain(const Context& context) {
    return Connect(context, ReadSettings(context.folders.state));
}

Error NoteDeleted(const Context& context) {
    return Guarded([&]() -> Error {
        Session session{context};
        if (auto error = session.Lock()) {
            return error;
        }
        return session.NoteDeleted();
    });
}

Error Check(const Context& context, std::vector<Item>& items, std::optional<u64> title_id) {
    return Guarded([&]() -> Error {
        Session session{context};
        if (auto error = session.Open()) {
            return error;
        }
        items = session.Items(title_id);
        return {};
    });
}

Error Run(const Context& context, Direction direction, std::vector<Item>& items,
          const std::function<void(const Item&, std::size_t, std::size_t)>& progress) {
    return Guarded([&]() -> Error {
        Session session{context};
        if (auto error = session.Lock()) {
            return error;
        }
        if (auto error = session.NoteDeleted()) {
            return error;
        }
        if (auto error = session.Open()) {
            return error;
        }
        if (direction == Direction::Both) {
            if (auto error = session.CheckSent()) {
                return error;
            }
        }
        if (session.HasUnsent()) {
            if (auto error = session.SendCatalog()) {
                return error;
            }
        }
        items = session.Items({});
        const auto has_turn = [direction](const Item& item) {
            return !item.error && (item.state == State::GoesUp ||
                                   (direction == Direction::Both && item.state == State::Newer &&
                                    !item.deleted_here));
        };
        for (auto& item : items) {
            if (!item.error && item.state == State::UpToDate) {
                const auto decision = session.Compare(item);
                if (item.error || item.state != State::UpToDate) {
                    continue;
                }
                if (auto error = session.Agree(item, decision)) {
                    return error;
                }
            }
        }
        const auto count = static_cast<std::size_t>(std::ranges::count_if(items, has_turn));
        std::size_t number = 0;
        for (auto& item : items) {
            if (!has_turn(item)) {
                continue;
            }
            if (context.stop.stop_requested()) {
                return {Problem::Cancelled};
            }
            if (progress) {
                progress(item, ++number, count);
            }
            // The save can have changed since.
            const auto decision = session.Compare(item);
            if (!has_turn(item)) {
                continue;
            }
            Error error;
            if (item.state == State::GoesUp) {
                if (decision.changed) {
                    error = session.Settle(item, decision.vector, {}, item.here.contents);
                } else {
                    error = session.Agree(item, decision);
                }
                if (!error) {
                    error = session.Send(item);
                }
            } else {
                error = session.Take(item, decision, decision.heads.front());
            }
            if (!error) {
                session.Compare(item);
                continue;
            }
            item.error = error;
            if (EndsTheRun(error)) {
                return error;
            }
        }
        return {};
    });
}

Error Choose(const Context& context, const Item& chosen_from, const std::string& contents) {
    return Guarded([&]() -> Error {
        Session session{context};
        if (auto error = session.Lock()) {
            return error;
        }
        if (auto error = session.Open()) {
            return error;
        }
        auto item = chosen_from;
        const auto decision = session.Compare(item);
        if (item.error) {
            return item.error;
        }
        if (item.state == State::Off) {
            return {Problem::Outdated};
        }
        const auto same = [](const Side& a, const Side& b) { return a.contents == b.contents; };
        if (item.state != chosen_from.state ||
            item.here.contents != chosen_from.here.contents ||
            !std::ranges::is_permutation(item.there, chosen_from.there, same)) {
            return {Problem::Outdated};
        }
        const auto head = std::ranges::find(decision.heads, contents, &Head::contents);
        const bool take = head != decision.heads.end();
        if (!take && (contents.empty() || contents != item.here.contents)) {
            return {Problem::Outdated};
        }
        if (decision.state == State::Newer) {
            return take ? session.Take(item, decision, *head) : Error{};
        }
        if (decision.state != State::TwoVersions) {
            return {Problem::Outdated};
        }
        if (auto error = session.KeepOthers(item, decision, contents)) {
            return error;
        }
        if (take) {
            if (auto error = session.Take(item, decision, *head)) {
                return error;
            }
        }
        return session.Settle(item, decision.vector, decision.heads, contents);
    });
}

} // namespace QtCommon::SaveSync
