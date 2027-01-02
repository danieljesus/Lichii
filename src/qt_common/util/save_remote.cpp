// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <system_error>

#include <QFile>

#include "common/fs/fs_util.h"
#include "common/fs/host_path.h"
#include "frontend_common/save_files.h"
#include "qt_common/util/save_archive.h"
#include "qt_common/util/save_remote.h"

namespace QtCommon::SaveSync {

namespace fs = std::filesystem;
namespace Files = FrontendCommon::SaveFiles;
using Common::FS::NativePath;
using SaveBackups::PathText;

RemoteError Remote::GetAll(const std::string& folder, const fs::path& to, u64 limit,
                           std::stop_token stop) {
    std::vector<RemoteFile> files;
    if (auto error = List(folder, files, stop)) {
        return error;
    }
    for (const auto& file : files) {
        if (file.size > limit || !Files::IsSafeRelative(file.name)) {
            continue;
        }
        // One that went away or is still being written doesn't hide the others.
        if (auto error = Get(folder + "/" + file.name, to / Files::FromUtf8(file.name), stop);
            error && error.problem != Problem::Missing) {
            return error;
        }
    }
    return {};
}

namespace {

class FolderRemote final : public Remote {
public:
    explicit FolderRemote(fs::path root_) : chosen{std::move(root_)}, root{chosen / RemoteFolderName} {}

    RemoteError List(const std::string& folder, std::vector<RemoteFile>& files,
                     std::stop_token) override {
        files.clear();
        if (auto error = CheckThere()) {
            return error;
        }
        std::error_code ec;
        const auto path = NativePath(root / folder);
        if (!fs::exists(path, ec) && !ec) {
            return {};
        }
        fs::directory_iterator it(path, ec);
        for (const fs::directory_iterator end; !ec && it != end; it.increment(ec)) {
            std::error_code file_ec;
            if (it->is_regular_file(file_ec) && !file_ec) {
                const auto size = it->file_size(file_ec);
                files.push_back({Common::FS::PathToUTF8String(it->path().filename()),
                                 file_ec ? 0 : static_cast<u64>(size)});
            }
        }
        return ec ? RemoteError{Problem::Failed, ec.message()} : RemoteError{};
    }

    RemoteError Get(const std::string& path, const fs::path& to, std::stop_token stop) override {
        if (auto error = CheckThere()) {
            return error;
        }
        const auto from = root / path;
        std::error_code ec;
        if (!fs::exists(NativePath(from), ec) && !ec) {
            return {Problem::Missing, path};
        }
        return Copy(from, to, false, stop);
    }

    RemoteError Put(const fs::path& from, const std::string& path, std::stop_token stop) override {
        if (auto error = CheckThere()) {
            return error;
        }
        const auto to = root / path;
        std::error_code ec;
        fs::create_directories(NativePath(to.parent_path()), ec);
        if (ec) {
            return WriteProblem(0, ec.message());
        }
        // The app that syncs the folder never sees half a file under the real name.
        auto part = to;
        part.replace_filename("." + Common::FS::PathToUTF8String(to.filename()) + ".part");
        auto error = Copy(from, part, true, stop);
        if (!error) {
            fs::rename(NativePath(part), NativePath(to), ec);
            if (!ec) {
                Files::Sync(to.parent_path(), true);
                return {};
            }
            error = {Problem::Failed, ec.message()};
        }
        fs::remove(NativePath(part), ec);
        return error;
    }

    RemoteError Remove(const std::string& path, std::stop_token) override {
        if (auto error = CheckThere()) {
            return error;
        }
        std::error_code ec;
        fs::remove(NativePath(root / path), ec);
        return ec ? RemoteError{Problem::Failed, ec.message()} : RemoteError{};
    }

private:
    /// A drive that is not plugged in must not get a new, empty folder.
    RemoteError CheckThere() const {
        std::error_code ec;
        return fs::is_directory(NativePath(chosen), ec)
                   ? RemoteError{}
                   : RemoteError{Problem::Unreachable, Common::FS::PathToUTF8String(chosen)};
    }

    RemoteError WriteProblem(u64 needed, std::string detail) const {
        std::error_code ec;
        const auto space = fs::space(NativePath(chosen), ec);
        // Some file systems keep the last blocks for themselves.
        if (!ec && space.available < needed + 64 * 1024) {
            return {Problem::NoRoom, std::move(detail)};
        }
        return {Problem::NotAllowed, std::move(detail)};
    }

    RemoteError Copy(const fs::path& from, const fs::path& to, bool up,
                     const std::stop_token& stop) const {
        const auto write_problem = [&](u64 needed, const QString& detail) {
            return up ? WriteProblem(needed, detail.toStdString())
                      : RemoteError{Problem::Local, detail.toStdString()};
        };
        QFile in(PathText(from));
        if (!in.open(QIODevice::ReadOnly)) {
            return {up ? Problem::Local : Problem::Failed, in.errorString().toStdString()};
        }
        const auto size = in.size();
        // Never writes through a link that somebody left under this name.
        std::error_code ec;
        fs::remove(NativePath(to), ec);
        QFile out(PathText(to));
        if (!out.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
            return write_problem(0, out.errorString());
        }
        QByteArray buffer(1024 * 1024, Qt::Uninitialized);
        qint64 total = 0;
        for (;;) {
            if (stop.stop_requested()) {
                return {Problem::Cancelled};
            }
            const auto read = in.read(buffer.data(), buffer.size());
            if (read < 0) {
                return {up ? Problem::Local : Problem::Failed, in.errorString().toStdString()};
            }
            if (read == 0) {
                break;
            }
            if (out.write(buffer.constData(), read) != read) {
                return write_problem(static_cast<u64>(size - total), out.errorString());
            }
            total += read;
        }
        if (!out.flush()) {
            return write_problem(static_cast<u64>(size), out.errorString());
        }
        out.close();
        if (total != size || !Files::Sync(to, false) ||
            fs::file_size(NativePath(to), ec) != static_cast<u64>(size) || ec) {
            return write_problem(static_cast<u64>(size), QStringLiteral("incomplete copy"));
        }
        return {};
    }

    const fs::path chosen;
    const fs::path root;
};

} // Anonymous namespace

std::unique_ptr<Remote> OpenFolder(const fs::path& root) {
    return std::make_unique<FolderRemote>(root);
}

} // namespace QtCommon::SaveSync
