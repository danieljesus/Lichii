// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRegularExpression>
#include <QStandardPaths>

#include "common/logging.h"
#include "qt_common/util/save_archive.h"
#include "qt_common/util/save_rclone.h"

namespace QtCommon::SaveSync {

namespace fs = std::filesystem;
using SaveBackups::PathText;

namespace {

constexpr int StartMs = 10'000;
constexpr int LookAgainMs = 50;
constexpr qsizetype MaxDetail = 300;
/// What rclone ends with if a folder or a file isn't there.
constexpr int FolderNotFound = 3;
constexpr int FileNotFound = 4;

struct Answer {
    /// What rclone ended with. Only counts without an error below.
    int code = 0;
    QByteArray output;
    QString complaint;
    /// rclone didn't run to its end.
    RemoteError error;

    bool IsMissing() const {
        return !error && (code == FolderNotFound || code == FileNotFound);
    }
};

/// The last thing that rclone said, without the time, the level and what Lichii asked for.
QString LastLine(const QByteArray& said) {
    static const QRegularExpression Prefix(QStringLiteral(
        "^(<\\d>)?(\\d{4}/\\d\\d/\\d\\d \\d\\d:\\d\\d:\\d\\d )?([A-Z]+ *: )?"
        "(Failed to [a-z]+( with \\d+ errors)?: )?(last error was: )?(error in ListJSON: )?"));
    const auto lines = QString::fromUtf8(said).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    return lines.isEmpty() ? QString{} : lines.last().trimmed().remove(Prefix).left(MaxDetail);
}

Answer Run(const fs::path& program, const RclonePassword& password, const QStringList& command,
           const QStringList& paths, const std::stop_token& stop) {
    if (stop.stop_requested()) {
        return {.error = {Problem::Cancelled}};
    }
    const auto secret = password ? password() : std::nullopt;
    auto environment = QProcessEnvironment::systemEnvironment();
    if (secret) {
        environment.insert(QStringLiteral("RCLONE_CONFIG_PASS"), *secret);
    }
    QProcess process;
    process.setProcessEnvironment(environment);
    process.setStandardInputFile(QProcess::nullDevice());
    process.start(PathText(program),
                  command +
                      QStringList{QStringLiteral("--ask-password=false"),
                                  QStringLiteral("--dry-run=false"),
                                  QStringLiteral("--ignore-existing=false"),
                                  QStringLiteral("--log-level=ERROR"), QStringLiteral("--stats=0"),
                                  QStringLiteral("--retries=1"),
                                  QStringLiteral("--low-level-retries=3"),
                                  QStringLiteral("--contimeout=15s"),
                                  QStringLiteral("--timeout=60s"), QStringLiteral("--")} +
                      paths,
                  QIODevice::ReadOnly);
    if (!process.waitForStarted(StartMs)) {
        return {.error = {Problem::NoRclone, process.errorString().toStdString()}};
    }
    while (!process.waitForFinished(LookAgainMs) && process.state() != QProcess::NotRunning) {
        if (stop.stop_requested()) {
            process.kill();
            process.waitForFinished(StartMs);
            return {.error = {Problem::Cancelled}};
        }
    }
    const auto said = process.readAllStandardError();
    Answer answer{.code = process.exitCode(),
                  .output = process.readAllStandardOutput(),
                  .complaint = LastLine(said)};
    if (process.exitStatus() != QProcess::NormalExit) {
        answer.error = {Problem::Rclone, process.errorString().toStdString()};
    } else if (answer.code != 0 && said.contains("unable to decrypt configuration")) {
        answer.error = {Problem::SignIn, secret ? "rclone" : NoPassword};
    }
    if (answer.error || (answer.code != 0 && !answer.IsMissing())) {
        LOG_WARNING(Frontend, "Save sync: rclone {} ended with {}: {}",
                    command.first().toStdString(), answer.code, answer.complaint.toStdString());
    }
    return answer;
}

/// What an answer other than success means. `up` if rclone wrote to the place.
RemoteError Explain(const Answer& answer, bool up) {
    if (answer.error) {
        return answer.error;
    }
    const auto detail = answer.complaint.isEmpty() ? "exit code " + std::to_string(answer.code)
                                                   : answer.complaint.toStdString();
    if (up) {
        const auto said = [&answer](const auto& words) {
            return std::ranges::any_of(words, [&answer](const char* word) {
                return answer.complaint.contains(QLatin1String(word), Qt::CaseInsensitive);
            });
        };
        // Google Drive, OneDrive, Dropbox, WebDAV, and disks. "Quota" alone can mean too many
        // requests.
        if (said(std::array{"storageQuotaExceeded", "quotaLimitReached", "insufficient_space",
                            "Insufficient Storage", "no space left", "not enough space"})) {
            return {Problem::NoRoom, detail};
        }
        if (said(std::array{"permission denied", "access denied", "AccessDenied",
                            "read-only file system", "insufficientPermissions",
                            "insufficientFilePermissions"})) {
            return {Problem::NotAllowed, detail};
        }
    }
    return {Problem::Rclone, detail};
}

class RcloneRemote final : public Remote {
public:
    RcloneRemote(fs::path program_, const std::string& folder, RclonePassword password_)
        : program{std::move(program_)}, password{std::move(password_)},
          chosen{QString::fromStdString(folder)},
          root{chosen +
               (chosen.endsWith(QLatin1Char(':')) || chosen.endsWith(QLatin1Char('/'))
                    ? QString{}
                    : QStringLiteral("/")) +
               QLatin1String(RemoteFolderName) + QLatin1Char('/')} {}

    RemoteError List(const std::string& folder, std::vector<RemoteFile>& files,
                     std::stop_token stop) override {
        files.clear();
        const auto answer =
            Ask({QStringLiteral("lsjson"), QStringLiteral("--files-only"),
                 QStringLiteral("--no-modtime"), QStringLiteral("--no-mimetype")},
                {At(folder)}, stop);
        if (answer.IsMissing()) {
            return CheckThere(stop);
        }
        if (answer.error || answer.code != 0) {
            return Explain(answer, false);
        }
        const auto list = QJsonDocument::fromJson(answer.output);
        if (!list.isArray()) {
            return {Problem::Rclone, "the answer is no list of files"};
        }
        for (const auto& each : list.array()) {
            const auto file = each.toObject();
            files.push_back({file[QStringLiteral("Name")].toString().toStdString(),
                             static_cast<u64>(
                                 std::max<qint64>(file[QStringLiteral("Size")].toInteger(), 0))});
        }
        return {};
    }

    RemoteError Get(const std::string& path, const fs::path& to, std::stop_token stop) override {
        const auto answer = Ask({QStringLiteral("copyto"), QStringLiteral("--ignore-times")},
                                {At(path), PathText(to)}, stop);
        if (answer.IsMissing()) {
            return {Problem::Missing, path};
        }
        return answer.error || answer.code != 0 ? Explain(answer, false) : RemoteError{};
    }

    RemoteError Put(const fs::path& from, const std::string& path, std::stop_token stop) override {
        // rclone compares the size, and the checksum where there is one, before it says that it
        // worked.
        const auto answer = Ask({QStringLiteral("copyto"), QStringLiteral("--ignore-times")},
                                {PathText(from), At(path)}, stop);
        return answer.error || answer.code != 0 ? Explain(answer, true) : RemoteError{};
    }

    RemoteError Remove(const std::string& path, std::stop_token stop) override {
        const auto answer = Ask({QStringLiteral("deletefile")}, {At(path)}, stop);
        if (!answer.error && answer.code == 0) {
            return {};
        }
        // Older versions of rclone don't tell a missing file from other trouble.
        std::vector<RemoteFile> files;
        const auto slash = path.rfind('/');
        if (!answer.error && !List(path.substr(0, slash), files, stop) &&
            std::ranges::find(files, path.substr(slash + 1), &RemoteFile::name) == files.end()) {
            return {};
        }
        return Explain(answer, true);
    }

    RemoteError GetAll(const std::string& folder, const fs::path& to, u64 limit,
                       std::stop_token stop) override {
        // One start of rclone instead of one for each file.
        const auto answer = Ask({QStringLiteral("copy"), QStringLiteral("--ignore-times"),
                                 QStringLiteral("--max-depth=1"),
                                 QStringLiteral("--max-size=%1b").arg(limit)},
                                {At(folder), PathText(to)}, stop);
        if (answer.IsMissing()) {
            return CheckThere(stop);
        }
        return answer.error || answer.code != 0 ? Explain(answer, false) : RemoteError{};
    }

private:
    QString At(const std::string& path) const {
        return root + QString::fromStdString(path);
    }

    Answer Ask(const QStringList& command, const QStringList& paths,
               const std::stop_token& stop) const {
        return Run(program, password, command, paths, stop);
    }

    /// Whether the folder that the player chose is there.
    RemoteError CheckThere(const std::stop_token& stop) const {
        const auto answer =
            Ask({QStringLiteral("lsjson"), QStringLiteral("--dirs-only"),
                 QStringLiteral("--no-modtime"), QStringLiteral("--no-mimetype")},
                {chosen}, stop);
        if (answer.IsMissing()) {
            return {Problem::NoFolder, chosen.toStdString()};
        }
        return answer.error || answer.code != 0 ? Explain(answer, false) : RemoteError{};
    }

    const fs::path program;
    const RclonePassword password;
    const QString chosen;
    const QString root;
};

} // Anonymous namespace

fs::path FindRclone() {
    const auto name = QStringLiteral("rclone");
    auto found = QStandardPaths::findExecutable(name);
#ifdef __APPLE__
    // An app that the Finder starts doesn't get the PATH of the terminal.
    if (found.isEmpty()) {
        found = QStandardPaths::findExecutable(
            name, {QStringLiteral("/opt/homebrew/bin"), QStringLiteral("/usr/local/bin"),
                   QStringLiteral("/opt/local/bin")});
    }
#endif
    return fs::path{found.toStdU16String()};
}

RemoteError ListRclonePlaces(const fs::path& program, const RclonePassword& password,
                             std::vector<std::string>& names, std::stop_token stop) {
    names.clear();
    const auto answer = Run(program, password, {QStringLiteral("listremotes")}, {}, stop);
    if (answer.error || answer.code != 0) {
        return Explain(answer, false);
    }
    for (const auto& line : QString::fromUtf8(answer.output).split(QLatin1Char('\n'))) {
        const auto name = line.trimmed();
        if (name.size() > 1 && name.endsWith(QLatin1Char(':'))) {
            names.push_back(name.chopped(1).toStdString());
        }
    }
    return {};
}

std::unique_ptr<Remote> OpenRclone(fs::path program, const std::string& folder,
                                   RclonePassword password) {
    return std::make_unique<RcloneRemote>(std::move(program), folder, std::move(password));
}

} // namespace QtCommon::SaveSync
