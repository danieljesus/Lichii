// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <set>

#include <QAuthenticator>
#include <QBuffer>
#include <QDateTime>
#include <QEventLoop>
#include <QFile>
#include <QHostAddress>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QSslError>
#include <QXmlStreamReader>

#include "common/logging.h"
#include "qt_common/util/save_archive.h"
#include "qt_common/util/save_webdav.h"

namespace QtCommon::SaveSync {

namespace fs = std::filesystem;
using SaveBackups::PathText;

namespace {

/// Without a single byte in this time the connection counts as lost.
constexpr int SilenceMs = 20'000;
/// A server may take a while to put a large file away after it has all of it.
constexpr int UploadSilenceMs = 90'000;
/// A list of a few thousand files takes about a megabyte.
constexpr qint64 MaxListSize = 32 * 1024 * 1024;

constexpr char ListRequest[] = R"(<?xml version="1.0" encoding="utf-8"?>)"
                               R"(<d:propfind xmlns:d="DAV:"><d:prop><d:resourcetype/>)"
                               R"(<d:getcontentlength/><d:getlastmodified/></d:prop></d:propfind>)";

struct Reply {
    /// 0 without an answer.
    int status = 0;
    QByteArray body;
    /// Problem::None if there was an answer, whatever it says.
    RemoteError error;
};

struct Listing {
    std::vector<RemoteFile> files;
    std::vector<std::string> folders;
};

/// What an answer to PROPFIND lists. Nothing if it isn't one.
std::optional<Listing> ReadList(const QByteArray& body) {
    const QString dav = QStringLiteral("DAV:");
    Listing list;
    QStringList folders;
    QXmlStreamReader xml(body);
    if (!xml.readNextStartElement() || xml.namespaceUri() != dav ||
        xml.name() != QLatin1String("multistatus")) {
        return std::nullopt;
    }
    RemoteFile file;
    QString path;
    bool folder = false;
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.namespaceUri() != dav) {
            continue;
        }
        const auto name = xml.name();
        if (xml.isStartElement()) {
            if (name == QLatin1String("response")) {
                file = {};
                folder = false;
            } else if (name == QLatin1String("href")) {
                path = QUrl(xml.readElementText().trimmed()).path(QUrl::FullyDecoded);
                file.name = path.mid(path.lastIndexOf(QLatin1Char('/')) + 1).toStdString();
            } else if (name == QLatin1String("collection")) {
                folder = true;
            } else if (name == QLatin1String("getcontentlength")) {
                file.size = xml.readElementText().trimmed().toULongLong();
            } else if (name == QLatin1String("getlastmodified")) {
                const auto time = QDateTime::fromString(
                    xml.readElementText().trimmed().replace(QLatin1String("GMT"),
                                                            QLatin1String("+0000")),
                    Qt::RFC2822Date);
                file.modified = time.isValid() ? time.toMSecsSinceEpoch() : 0;
            }
        } else if (xml.isEndElement() && name == QLatin1String("response")) {
            if (folder) {
                while (path.endsWith(QLatin1Char('/'))) {
                    path.chop(1);
                }
                folders << path;
            } else if (!file.name.empty()) {
                list.files.push_back(std::move(file));
            }
        }
    }
    if (xml.hasError()) {
        return std::nullopt;
    }
    // The folder that was asked for is in its own list, and has the shortest path.
    const auto own = std::ranges::min_element(folders, {}, &QString::size);
    for (auto it = folders.begin(); it != folders.end(); ++it) {
        if (it != own) {
            list.folders.push_back(it->mid(it->lastIndexOf(QLatin1Char('/')) + 1).toStdString());
        }
    }
    return list;
}

class WebDavRemote final : public WebDavFolder {
public:
    /// `root_` is a folder at the address, with its slash, or empty.
    WebDavRemote(QUrl address_, QString root_, QString user_,
                 std::function<std::optional<QString>()> password_)
        : address{std::move(address_)}, root{std::move(root_)}, user{std::move(user_)},
          ask_password{std::move(password_)} {}

    RemoteError List(const std::string& folder, std::vector<RemoteFile>& files,
                     std::stop_token stop) override {
        Listing list;
        auto error = ListAll(folder + "/", list, stop);
        files = std::move(list.files);
        return error;
    }

    RemoteError ListFolders(const std::string& folder, std::vector<std::string>& names,
                            std::stop_token stop) override {
        Listing list;
        auto error = ListAll(folder.empty() ? folder : folder + "/", list, stop);
        names = std::move(list.folders);
        return error;
    }

    RemoteError Get(const std::string& path, const fs::path& to, std::stop_token stop) override {
        QFile out(PathText(to));
        if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            return {Problem::Local, out.errorString().toStdString()};
        }
        auto request = Request(Address(path), SilenceMs);
        const auto reply = Send(request, "GET", nullptr, &out, stop);
        if (reply.error || reply.status != 200) {
            return reply.error ? reply.error : Explain(reply, path);
        }
        if (!out.flush()) {
            return {Problem::Local, out.errorString().toStdString()};
        }
        return {};
    }

    RemoteError Put(const fs::path& from, const std::string& path, std::stop_token stop) override {
        const auto folder = path.substr(0, path.find('/'));
        QFile in(PathText(from));
        if (!in.open(QIODevice::ReadOnly)) {
            return {Problem::Local, in.errorString().toStdString()};
        }
        for (bool again = false;; again = true) {
            if (!made.contains(folder)) {
                if (auto error = MakeFolders(folder, stop)) {
                    return error;
                }
            }
            auto request = Request(Address(path), UploadSilenceMs);
            request.setHeader(QNetworkRequest::ContentTypeHeader,
                              QStringLiteral("application/octet-stream"));
            in.seek(0);
            const auto reply = Send(request, "PUT", &in, nullptr, stop);
            if (reply.error) {
                return reply.error;
            }
            if (reply.status == 200 || reply.status == 201 || reply.status == 204) {
                return {};
            }
            // Somebody removed the folder in the meantime.
            if (again || (reply.status != 404 && reply.status != 409)) {
                return Explain(reply, path);
            }
            made.clear();
        }
    }

    RemoteError Remove(const std::string& path, std::stop_token stop) override {
        const auto reply = Send(Request(Address(path), SilenceMs), "DELETE", nullptr, nullptr, stop);
        const bool gone = reply.status == 200 || reply.status == 204 || reply.status == 404;
        return reply.error || gone ? reply.error : Explain(reply, path);
    }

private:
    RemoteError ListAll(const std::string& path, Listing& list, const std::stop_token& stop) {
        const auto reply = Propfind(Address(path), 1, stop);
        if (reply.error) {
            return reply.error;
        }
        if (reply.status == 404) {
            // Nothing was synced yet, unless the folder around it is gone too.
            return CheckThere(stop);
        }
        if (reply.status != 207) {
            return Explain(reply, path);
        }
        auto found = ReadList(reply.body);
        if (!found) {
            return {Problem::WrongAddress, "the answer is no list of files"};
        }
        list = *std::move(found);
        made.insert(path.substr(0, path.find('/')));
        return {};
    }

    QUrl Address(const std::string& path) const {
        const auto inside = root + QString::fromStdString(path);
        return address.resolved(
            QUrl(QString::fromLatin1("./" + QUrl::toPercentEncoding(inside, "/")), QUrl::StrictMode));
    }

    static QNetworkRequest Request(const QUrl& url, int silence) {
        QNetworkRequest request(url);
        // The password must not go wherever a server points.
        request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                             QNetworkRequest::ManualRedirectPolicy);
        // Some servers end an upload halfway with it.
        request.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
        request.setRawHeader("Accept-Encoding", "identity");
        request.setRawHeader("User-Agent", "Lichii");
        request.setTransferTimeout(silence);
        return request;
    }

    Reply Propfind(const QUrl& url, int depth, const std::stop_token& stop) {
        auto request = Request(url, SilenceMs);
        request.setRawHeader("Depth", QByteArray::number(depth));
        request.setHeader(QNetworkRequest::ContentTypeHeader,
                          QStringLiteral("application/xml; charset=utf-8"));
        QBuffer body;
        body.setData(ListRequest);
        body.open(QIODevice::ReadOnly);
        return Send(request, "PROPFIND", &body, nullptr, stop);
    }

    /// Whether the folder that the player chose is there.
    RemoteError CheckThere(const std::stop_token& stop) {
        const auto reply = Propfind(address, 0, stop);
        if (reply.error || (reply.status == 207 && ReadList(reply.body))) {
            return reply.error;
        }
        return reply.status == 404 || reply.status == 207
                   ? RemoteError{Problem::WrongAddress, "there is no folder at this address"}
                   : Explain(reply, {});
    }

    RemoteError MakeFolders(const std::string& folder, const std::stop_token& stop) {
        for (const auto& path : {std::string{}, folder + "/"}) {
            const auto reply =
                Send(Request(Address(path), SilenceMs), "MKCOL", nullptr, nullptr, stop);
            if (reply.error) {
                return reply.error;
            }
            // 405: it is there already. Some servers say 409 or 301 for that.
            if (reply.status == 201 || reply.status == 405) {
                continue;
            }
            const auto there = Propfind(Address(path), 0, stop);
            if (there.status == 207) {
                continue;
            }
            return reply.status == 404 || reply.status == 409
                       ? RemoteError{Problem::WrongAddress, "there is no folder at this address"}
                       : Explain(reply, path);
        }
        made.insert(folder);
        return {};
    }

    Reply Send(const QNetworkRequest& request, const QByteArray& verb, QIODevice* up, QFile* down,
               const std::stop_token& stop) {
        if (!manager) {
            password = user.isEmpty() ? QString{} : ask_password();
            if (!password) {
                return {.error = {Problem::SignIn, NoPassword}};
            }
            // It belongs to the thread that uses it.
            manager = std::make_unique<QNetworkAccessManager>();
        }
        if (stop.stop_requested()) {
            return {.error = {Problem::Cancelled}};
        }
        QEventLoop loop;
        Reply result;
        bool asked = false;
        bool local = false;
        QString untrusted;
        const auto signing_in = QObject::connect(
            manager.get(), &QNetworkAccessManager::authenticationRequired, &loop,
            [&](QNetworkReply*, QAuthenticator* authenticator) {
                // A second question means that the answer to the first one was wrong.
                if (!std::exchange(asked, true) && !user.isEmpty()) {
                    authenticator->setUser(user);
                    authenticator->setPassword(*password);
                }
            });
        const std::unique_ptr<QNetworkReply> reply{
            manager->sendCustomRequest(request, verb, up)};
        const auto status = [&reply] {
            return reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        };
        const auto read = [&] {
            const auto data = reply->readAll();
            if (down && status() == 200) {
                if (down->write(data) != data.size()) {
                    local = true;
                    reply->abort();
                }
            } else if (result.body.size() + data.size() <= MaxListSize) {
                result.body += data;
            } else {
                reply->abort();
            }
        };
        QObject::connect(reply.get(), &QNetworkReply::readyRead, &loop, read);
        QObject::connect(reply.get(), &QNetworkReply::sslErrors, &loop,
                         [&untrusted](const QList<QSslError>& errors) {
                             untrusted = errors.isEmpty() ? QString{} : errors[0].errorString();
                         });
        QObject::connect(reply.get(), &QNetworkReply::finished, &loop, &QEventLoop::quit);
        {
            const std::stop_callback stopping{stop, [&loop] {
                                                  QMetaObject::invokeMethod(&loop, "quit",
                                                                            Qt::QueuedConnection);
                                              }};
            if (!reply->isFinished() && !stop.stop_requested()) {
                loop.exec();
            }
        }
        QObject::disconnect(signing_in);
        if (!reply->isFinished()) {
            QObject::disconnect(reply.get(), nullptr, &loop, nullptr);
            reply->abort();
            return {.error = {Problem::Cancelled}};
        }
        if (!local) {
            read();
        }
        result.status = status();
        const auto error = reply->error();
        if (local) {
            result.error = {Problem::Local, down->errorString().toStdString()};
        } else if (!untrusted.isEmpty()) {
            result.error = {Problem::Untrusted, untrusted.toStdString()};
        } else if (result.status == 0 ||
                   (error != QNetworkReply::NoError && error < QNetworkReply::ContentAccessDenied)) {
            // No answer, or one that broke off.
            result.error = {Problem::NoServer, error == QNetworkReply::OperationCanceledError
                                                   ? "it doesn't answer"
                                               : error == QNetworkReply::SslHandshakeFailedError
                                                   ? "it has no https at this address"
                                                   : reply->errorString().toStdString()};
        }
        if (result.error) {
            LOG_WARNING(Frontend, "Save sync: {} failed: {}", verb.toStdString(),
                        result.error.detail);
        }
        return result;
    }

    static RemoteError Explain(const Reply& reply, const std::string& path) {
        const auto text = "HTTP " + std::to_string(reply.status);
        LOG_WARNING(Frontend, "Save sync: the server answers {} for '{}'", text, path);
        switch (reply.status) {
        case 401:
        case 407:
            return {Problem::SignIn, text};
        case 403:
        case 423:
            return {Problem::NotAllowed, text};
        case 404:
        case 410:
            return {Problem::Missing, path};
        case 413:
        case 507:
            return {Problem::NoRoom, text};
        case 405:
        case 501:
            return {Problem::WrongAddress, text};
        default:
            break;
        }
        if (reply.status >= 200 && reply.status < 400) {
            // A web page, or a pointer to another address.
            return {Problem::WrongAddress, text};
        }
        return {reply.status >= 500 ? Problem::NoServer : Problem::Failed, text};
    }

    const QUrl address;
    const QString root;
    const QString user;
    const std::function<std::optional<QString>()> ask_password;
    std::optional<QString> password;
    std::unique_ptr<QNetworkAccessManager> manager;
    /// The folders that are there.
    std::set<std::string> made;
};

} // Anonymous namespace

std::optional<QUrl> ParseWebDavAddress(const QString& text) {
    auto typed = text.trimmed();
    if (!typed.contains(QLatin1String("://"))) {
        typed.prepend(QLatin1String("https://"));
    }
    // What Windows, macOS and some apps call them.
    typed.replace(QRegularExpression(QStringLiteral("^(web)?dav(s?)://"),
                                     QRegularExpression::CaseInsensitiveOption),
                  QStringLiteral("http\\2://"));
    QUrl url(typed, QUrl::TolerantMode);
    if (!url.isValid() || url.host().isEmpty() ||
        (url.scheme() != QLatin1String("https") && url.scheme() != QLatin1String("http"))) {
        return std::nullopt;
    }
    url = url.adjusted(QUrl::RemoveUserInfo | QUrl::RemoveQuery | QUrl::RemoveFragment |
                       QUrl::NormalizePathSegments);
    if (!url.path().endsWith(QLatin1Char('/'))) {
        url.setPath(url.path(QUrl::FullyEncoded) + QLatin1Char('/'), QUrl::TolerantMode);
    }
    return url;
}

bool IsAtHome(const QUrl& address) {
    const auto host = address.host().toLower();
    if (const QHostAddress number(host); !number.isNull()) {
        return number.isLoopback() || number.isLinkLocal() || number.isPrivateUse();
    }
    return !host.contains(QLatin1Char('.')) || host.endsWith(QLatin1String(".local")) ||
           host.endsWith(QLatin1String(".lan")) || host.endsWith(QLatin1String(".home.arpa")) ||
           host.endsWith(QLatin1String(".internal")) || host.endsWith(QLatin1String(".localhost"));
}

std::unique_ptr<Remote> OpenWebDav(QUrl address, QString user,
                                   std::function<std::optional<QString>()> password) {
    return std::make_unique<WebDavRemote>(std::move(address),
                                          QLatin1String(RemoteFolderName) + QLatin1Char('/'),
                                          std::move(user), std::move(password));
}

std::unique_ptr<WebDavFolder> OpenWebDavFolder(QUrl address, QString user,
                                               std::function<std::optional<QString>()> password) {
    return std::make_unique<WebDavRemote>(std::move(address), QString{}, std::move(user),
                                          std::move(password));
}

} // namespace QtCommon::SaveSync
