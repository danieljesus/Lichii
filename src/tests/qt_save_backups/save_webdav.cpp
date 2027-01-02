// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <QCryptographicHash>
#include <QElapsedTimer>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslServer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QUuid>

#include "qt_common/util/password_store.h"
#include "qt_common/util/save_webdav.h"
#include "sync_world.h"

using namespace SyncWorld;

namespace {

/// A small WebDAV server that keeps its files in a folder. It runs in the event loop that the
/// remote waits in.
class Server {
public:
    explicit Server(std::unique_ptr<QTcpServer> server_ = std::make_unique<QTcpServer>())
        : root{directory.path().toStdU16String()}, server{std::move(server_)} {
        fs::create_directories(root / "files" / "mila");
        QObject::connect(server.get(), &QTcpServer::pendingConnectionAvailable, server.get(), [this] {
            while (auto* const socket = server->nextPendingConnection()) {
                QObject::connect(socket, &QTcpSocket::readyRead, socket,
                                 [this, socket] { Read(socket); });
                QObject::connect(socket, &QTcpSocket::disconnected, socket, [this, socket] {
                    waiting.erase(socket);
                    socket->deleteLater();
                });
                Read(socket);
            }
        });
        server->listen(QHostAddress::LocalHost);
    }

    QUrl Address(const QString& path = QStringLiteral("/files/mila/"),
                 const QString& scheme = QStringLiteral("http")) const {
        return QUrl(QStringLiteral("%1://127.0.0.1:%2%3").arg(scheme).arg(server->serverPort()).arg(path));
    }

    std::unique_ptr<Sync::Remote> Open(const QString& password = QStringLiteral("correct horse"),
                                       const QString& path = QStringLiteral("/files/mila/")) const {
        return Sync::OpenWebDav(Address(path), QStringLiteral("mila"),
                                [password] { return std::optional{password}; });
    }

    fs::path Place() const {
        return root / "files" / "mila" / "Lichii saves";
    }

    /// Answers instead of the server if it returns a status.
    std::function<int(const QByteArray& verb, const QString& path)> instead;
    QByteArray location;
    /// Reads requests and says nothing.
    bool silent = false;
    /// Ends the connection in the middle of a file.
    bool cut_downloads = false;
    bool cut_uploads = false;
    int requests = 0;
    int with_password = 0;

private:
    void Read(QTcpSocket* socket) {
        auto& data = waiting[socket];
        data += socket->readAll();
        for (;;) {
            const auto end = data.indexOf("\r\n\r\n");
            if (end < 0) {
                return;
            }
            const auto lines = data.left(end).split('\n');
            std::map<QByteArray, QByteArray> headers;
            for (const auto& line : lines.mid(1)) {
                const auto colon = line.indexOf(':');
                headers[line.left(colon).trimmed().toLower()] = line.mid(colon + 1).trimmed();
            }
            const auto size = headers["content-length"].toLongLong();
            const auto words = lines[0].split(' ');
            const auto path = QUrl::fromPercentEncoding(words[1]);
            if (cut_uploads && words[0] == "PUT" && data.size() > end + 4 + size / 2) {
                // What a server does that writes straight to the real name.
                Write(path, data.mid(end + 4, size / 2));
                waiting.erase(socket);
                socket->abort();
                return;
            }
            if (data.size() < end + 4 + size) {
                return;
            }
            const auto body = data.mid(end + 4, size);
            data.remove(0, end + 4 + size);
            ++requests;
            if (!silent) {
                Answer(socket, words[0], path, headers, body);
            }
            if (!waiting.contains(socket)) {
                return;
            }
        }
    }

    fs::path OnDisk(const QString& path) const {
        return root / fs::path{path.mid(1).toStdU16String()};
    }

    void Write(const QString& path, const QByteArray& body) const {
        std::ofstream file(OnDisk(path), std::ios::binary);
        file.write(body.constData(), body.size());
    }

    void Answer(QTcpSocket* socket, const QByteArray& verb, const QString& path,
                std::map<QByteArray, QByteArray>& headers, const QByteArray& body) {
        with_password += headers.contains("authorization");
        if (headers["authorization"] != "Basic " + QByteArray("mila:correct horse").toBase64()) {
            return Send(socket, 401, {}, "WWW-Authenticate: Basic realm=\"files\"\r\n");
        }
        if (const int status = instead ? instead(verb, path) : 0) {
            return Send(socket, status, "<html>no</html>",
                        location.isEmpty() ? QByteArray{} : "Location: " + location + "\r\n");
        }
        std::error_code ec;
        const auto file = OnDisk(path);
        const bool folder = fs::is_directory(file, ec);
        const bool there = fs::exists(file, ec);
        if (verb == "PROPFIND") {
            if (!there) {
                return Send(socket, 404);
            }
            auto list = Entry(path, file);
            if (folder && headers["depth"] == "1") {
                for (const auto& entry : fs::directory_iterator(file)) {
                    list += Entry(path + QString::fromStdU16String(entry.path().filename().u16string()),
                                  entry.path());
                }
            }
            return Send(socket, 207,
                        "<?xml version=\"1.0\"?><D:multistatus xmlns:D=\"DAV:\">" + list +
                            "</D:multistatus>");
        }
        if (verb == "MKCOL") {
            if (there) {
                return Send(socket, 405);
            }
            return Send(socket, fs::create_directory(path.endsWith(QLatin1Char('/'))
                                                         ? file.parent_path()
                                                         : file,
                                                     ec)
                                    ? 201
                                    : 409);
        }
        if (verb == "PUT") {
            if (!fs::is_directory(file.parent_path(), ec)) {
                return Send(socket, 409);
            }
            Write(path, body);
            return Send(socket, there ? 204 : 201);
        }
        if (!there) {
            return Send(socket, 404);
        }
        if (verb == "DELETE") {
            fs::remove_all(file, ec);
            return Send(socket, 204);
        }
        const auto data = QByteArray::fromStdString(ReadFile(file));
        if (cut_downloads) {
            socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(data.size()) +
                          "\r\n\r\n" + data.left(data.size() / 2));
            socket->disconnectFromHost();
            return;
        }
        Send(socket, 200, data);
    }

    static QByteArray Entry(const QString& path, const fs::path& file) {
        std::error_code ec;
        const bool folder = fs::is_directory(file, ec);
        auto href = QUrl::toPercentEncoding(path, "/");
        if (folder && !href.endsWith('/')) {
            href += '/';
        }
        return "<D:response><D:href>" + href + "</D:href><D:propstat><D:prop>" +
               (folder ? QByteArray{"<D:resourcetype><D:collection/></D:resourcetype>"}
                       : "<D:resourcetype/><D:getcontentlength>" +
                             QByteArray::number(static_cast<qulonglong>(fs::file_size(file, ec))) +
                             "</D:getcontentlength><D:getlastmodified>Tue, 02 Dec 2025 13:35:24 "
                             "GMT</D:getlastmodified>") +
               "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>";
    }

    static void Send(QTcpSocket* socket, int status, const QByteArray& body = {},
                     const QByteArray& headers = {}) {
        socket->write("HTTP/1.1 " + QByteArray::number(status) + " Answer\r\n" + headers +
                      "Content-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
    }

    QTemporaryDir directory;
    fs::path root;
    std::map<QTcpSocket*, QByteArray> waiting;
    std::unique_ptr<QTcpServer> server;
};

/// A certificate that nobody signed but its owner.
QSslConfiguration SelfSigned() {
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{EVP_RSA_gen(2048), EVP_PKEY_free};
    const std::unique_ptr<X509, decltype(&X509_free)> certificate{X509_new(), X509_free};
    ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 1);
    X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -3600);
    X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 3600);
    X509_set_pubkey(certificate.get(), key.get());
    const std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> name{X509_NAME_new(),
                                                                     X509_NAME_free};
    X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("127.0.0.1"), -1, -1, 0);
    X509_set_subject_name(certificate.get(), name.get());
    X509_set_issuer_name(certificate.get(), name.get());
    X509_sign(certificate.get(), key.get(), EVP_sha256());
    const auto pem = [](auto&& write) {
        const std::unique_ptr<BIO, decltype(&BIO_free)> bio{BIO_new(BIO_s_mem()), BIO_free};
        write(bio.get());
        char* data = nullptr;
        const auto size = BIO_get_mem_data(bio.get(), &data);
        return QByteArray(data, static_cast<qsizetype>(size));
    };
    auto configuration = QSslConfiguration::defaultConfiguration();
    configuration.setPrivateKey(QSslKey(
        pem([&](BIO* bio) {
            PEM_write_bio_PrivateKey(bio, key.get(), nullptr, nullptr, 0, nullptr, nullptr);
        }),
        QSsl::Rsa));
    configuration.setLocalCertificate(QSslCertificate(
        pem([&](BIO* bio) { PEM_write_bio_X509(bio, certificate.get()); })));
    return configuration;
}

Problem ListOf(Sync::Remote& remote) {
    std::vector<Sync::RemoteFile> files;
    return remote.List("saves", files, {}).problem;
}

} // namespace

class SaveWebDavTest final : public QObject {
    Q_OBJECT

private slots:
    void addresses_data() {
        QTest::addColumn<QString>("typed");
        QTest::addColumn<QString>("address");
        QTest::addColumn<bool>("at_home");
        const auto add = [](const char* typed, const char* address, bool at_home = false) {
            QTest::addRow("%s", typed)
                << QString::fromLatin1(typed) << QString::fromLatin1(address) << at_home;
        };
        add("https://cloud.example.org/remote.php/dav/files/mila/",
            "https://cloud.example.org/remote.php/dav/files/mila/");
        add(" cloud.example.org/dav ", "https://cloud.example.org/dav/");
        add("davs://cloud.example.org", "https://cloud.example.org/");
        add("webdav://nas:5005/home", "http://nas:5005/home/", true);
        add("https://me:secret@cloud.example.org/a?b#c", "https://cloud.example.org/a/");
        add("https://cloud.example.org/a%20b/%C3%A9", "https://cloud.example.org/a%20b/%C3%A9/");
        add("https://cloud.example.org/a/../b", "https://cloud.example.org/b/");
        add("http://192.168.1.20/dav", "http://192.168.1.20/dav/", true);
        add("http://[fd00::1]/dav", "http://[fd00::1]/dav/", true);
        add("http://nas.local/", "http://nas.local/", true);
        add("http://8.8.8.8/", "http://8.8.8.8/");
        add("http://192.168.1.20.example.org/", "http://192.168.1.20.example.org/");
        add("ftp://cloud.example.org/", "");
        add("file:///etc", "");
        add("https://", "");
        add("", "");
    }

    void addresses() {
        QFETCH(const QString, typed);
        QFETCH(const QString, address);
        QFETCH(const bool, at_home);
        const auto parsed = Sync::ParseWebDavAddress(typed);
        QCOMPARE(parsed ? parsed->toString(QUrl::FullyEncoded) : QString{}, address);
        if (parsed) {
            QCOMPARE(Sync::IsAtHome(*parsed), at_home);
        }
    }

    void carriesASaveFromOnePcToAnother() {
        const Server server;
        const QTemporaryDir directory;
        const fs::path root{directory.path().toStdU16String()};
        Pc a{root, "Desktop", server.Open()};
        Pc b{root, "Laptop", server.Open(), "FFEEDDCCBBAA99887766554433221100"};
        a.Play(std::string(300'000, 'x'));
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        Sync::Preview preview;
        QVERIFY(!Sync::Look(b.context, preview));
        QCOMPARE(preview.players.size(), std::size_t{1});
        QVERIFY(!b.Connect());
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string(300'000, 'x'));
        b.Play("two");
        QVERIFY(!b.Run());
        QVERIFY(!a.Run());
        QCOMPARE(a.Live(), std::string{"two"});
        // Older versions go away.
        for (int i = 0; i < 8; ++i) {
            a.Play("more " + std::to_string(i));
            QVERIFY(!a.Run());
        }
        std::vector<Sync::RemoteFile> files;
        QVERIFY(!a.context.remote->List("saves", files, {}));
        QCOMPARE(files.size(), Sync::VersionsThere + 1);
        QVERIFY(std::ranges::all_of(files, [](const auto& file) { return file.size > 100; }));
    }

    void readsTheFolderOfAnotherApp() {
        const Server server;
        const auto place = server.Place().parent_path() / "JKSV";
        const std::string game = "Mario + Rabbids 100% é";
        WriteFile(place / fs::path{QString::fromStdString(game).toStdU16String()} / "Mila #1.zip",
                  "zip");
        fs::create_directories(place / "Empty");
        WriteFile(place / "webdav.json", "{}");
        const auto open = [&server](const QString& path) {
            return Sync::OpenWebDavFolder(server.Address(path), QStringLiteral("mila"),
                                          [] { return std::optional{QStringLiteral("correct horse")}; });
        };
        std::vector<std::string> names;
        QVERIFY(!open(QStringLiteral("/files/mila/"))->ListFolders({}, names, {}));
        QCOMPARE(names, std::vector<std::string>{"JKSV"});
        QVERIFY(!open(QStringLiteral("/files/mila/"))->ListFolders("JKSV", names, {}));
        std::ranges::sort(names);
        QCOMPARE(names, (std::vector<std::string>{"Empty", game}));
        const auto jksv = open(QStringLiteral("/files/mila/JKSV/"));
        QVERIFY(!jksv->ListFolders({}, names, {}));
        QCOMPARE(names.size(), std::size_t{2});
        std::vector<Sync::RemoteFile> files;
        QVERIFY(!jksv->List("Empty", files, {}));
        QVERIFY(files.empty());
        QVERIFY(!jksv->List(game, files, {}));
        QCOMPARE(files.size(), std::size_t{1});
        QCOMPARE(files[0].name, std::string{"Mila #1.zip"});
        QCOMPARE(files[0].size, u64{3});
        QCOMPARE(files[0].modified, s64{1'764'682'524'000});
        const QTemporaryDir directory;
        const auto to = fs::path{directory.path().toStdU16String()} / "got.zip";
        QVERIFY(!jksv->Get(game + "/" + files[0].name, to, {}));
        QCOMPARE(ReadFile(to), std::string{"zip"});
        QCOMPARE(open(QStringLiteral("/files/mila/nowhere/"))->ListFolders({}, names, {}).problem,
                 Problem::WrongAddress);
        // Nothing was made there.
        QVERIFY(!fs::exists(server.Place()));
    }

    void removedFolderTouchesNoSave() {
        const Server server;
        const QTemporaryDir directory;
        Pc a{fs::path{directory.path().toStdU16String()}, "Desktop", server.Open()};
        a.Play("one");
        QVERIFY(!a.Connect());
        QVERIFY(!a.Run());
        fs::remove_all(server.Place());
        QCOMPARE(a.Run().problem, Problem::Emptied);
        QCOMPARE(a.Live(), std::string{"one"});
        QVERIFY(!Sync::StartAgain(a.context));
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::UpToDate));
        // The folder of the player is gone as a whole.
        fs::remove_all(server.Place().parent_path());
        QCOMPARE(a.Run().problem, Problem::WrongAddress);
        QCOMPARE(a.Live(), std::string{"one"});
    }

    void wrongPassword() {
        const Server server;
        const auto wrong = server.Open(QStringLiteral("wrong"));
        QCOMPARE(ListOf(*wrong), Problem::SignIn);
        // Once for the question and once with the password. Servers lock out who tries too often.
        QCOMPARE(server.requests, 2);
        const auto without = Sync::OpenWebDav(server.Address(), QStringLiteral("mila"),
                                              [] { return std::optional<QString>{}; });
        QCOMPARE(ListOf(*without), Problem::SignIn);
        QCOMPARE(server.requests, 2);
        const auto right = server.Open();
        QCOMPARE(ListOf(*right), Problem::None);
    }

    void wrongAddress() {
        Server server;
        QCOMPARE(ListOf(*server.Open(QStringLiteral("correct horse"), QStringLiteral("/nowhere/"))),
                 Problem::WrongAddress);
        for (const int status : {200, 301, 302, 405}) {
            server.instead = [status](const QByteArray&, const QString&) { return status; };
            QCOMPARE(ListOf(*server.Open()), Problem::WrongAddress);
        }
    }

    void redirectsGetNoPassword() {
        const Server other;
        Server server;
        server.instead = [](const QByteArray&, const QString&) { return 302; };
        server.location = other.Address().toEncoded();
        QCOMPARE(ListOf(*server.Open()), Problem::WrongAddress);
        QCOMPARE(other.requests, 0);
    }

    void untrustedServerGetsNoPassword() {
        if (!QSslSocket::supportsSsl()) {
            QSKIP("This Qt has no TLS");
        }
        auto tls = std::make_unique<QSslServer>();
        tls->setSslConfiguration(SelfSigned());
        const Server server{std::move(tls)};
        int asked = 0;
        const auto remote = Sync::OpenWebDav(
            server.Address(QStringLiteral("/files/mila/"), QStringLiteral("https")),
            QStringLiteral("mila"), [&asked] {
                ++asked;
                return std::optional{QStringLiteral("correct horse")};
            });
        QCOMPARE(ListOf(*remote), Problem::Untrusted);
        QCOMPARE(server.requests, 0);
    }

    void fullOrReadOnlyServer() {
        Server server;
        const QTemporaryDir directory;
        Pc a{fs::path{directory.path().toStdU16String()}, "Desktop", server.Open()};
        QVERIFY(!a.Connect());
        a.Play("one");
        for (const auto& [status, problem] :
             {std::pair{507, Problem::NoRoom}, {413, Problem::NoRoom}, {403, Problem::NotAllowed},
              {500, Problem::NoServer}, {503, Problem::NoServer}}) {
            server.instead = [status](const QByteArray& verb, const QString&) {
                return verb == "PUT" ? status : 0;
            };
            QCOMPARE(a.Run().problem, problem);
            QCOMPARE(a.Live(), std::string{"one"});
        }
        server.instead = {};
        QVERIFY(!a.Run());
        QVERIFY(a.Is(State::UpToDate));
    }

    void connectionThatBreaksOff() {
        Server server;
        const QTemporaryDir directory;
        const fs::path root{directory.path().toStdU16String()};
        Pc a{root, "Desktop", server.Open()};
        Pc b{root, "Laptop", server.Open()};
        QVERIFY(!a.Connect());
        QVERIFY(!b.Connect());
        b.Play("laptop");
        QVERIFY(!b.Run());
        QVERIFY(!a.Run());
        a.Play(std::string(200'000, 'a'));
        server.cut_uploads = true;
        QCOMPARE(a.Run().problem, Problem::NoServer);
        // Half a ZIP is there under the real name, and nobody takes it.
        server.cut_uploads = false;
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string{"laptop"});
        QVERIFY(!a.Run());
        server.cut_downloads = true;
        QCOMPARE(b.Run().problem, Problem::NoServer);
        QCOMPARE(b.Live(), std::string{"laptop"});
        server.cut_downloads = false;
        QVERIFY(!b.Run());
        QCOMPARE(b.Live(), std::string(200'000, 'a'));
        QVERIFY(b.HasBackup("laptop"));
    }

    void stopsAtOnce() {
        Server server;
        server.silent = true;
        const auto remote = server.Open();
        std::stop_source stop;
        QTimer::singleShot(200, [&stop] { stop.request_stop(); });
        QElapsedTimer time;
        time.start();
        std::vector<Sync::RemoteFile> files;
        QCOMPARE(remote->List("saves", files, stop.get_token()).problem, Problem::Cancelled);
        QVERIFY(time.elapsed() < 2000);
    }

    void serverThatIsNotThere() {
        QTcpServer taken;
        QVERIFY(taken.listen(QHostAddress::LocalHost));
        const auto port = taken.serverPort();
        taken.close();
        const auto remote =
            Sync::OpenWebDav(QUrl(QStringLiteral("http://127.0.0.1:%1/").arg(port)), {}, {});
        QCOMPARE(ListOf(*remote), Problem::NoServer);
    }

    void randomPlayNeverLosesAVersion_data() {
        QTest::addColumn<u32>("seed");
        const int wanted = qEnvironmentVariableIntValue("SAVE_SYNC_SEEDS");
        for (u32 seed = 1; seed <= static_cast<u32>(wanted > 0 ? wanted : 3); ++seed) {
            QTest::addRow("seed %u", seed) << seed;
        }
    }

    void randomPlayNeverLosesAVersion() {
        QFETCH(const u32, seed);
        const Server server;
        const QTemporaryDir directory;
        const fs::path root{directory.path().toStdU16String()};
        Pc a{root, "Desktop", server.Open()};
        Pc b{root, "Laptop", server.Open(), "FFEEDDCCBBAA99887766554433221100"};
        QVERIFY(!a.Connect());
        QVERIFY(!b.Connect());
        PlayAtRandom(a, b, seed, 60, 20);
    }

    void systemKeepsThePassword() {
#ifndef _WIN32
        // It would ask whoever runs the tests to unlock their keyring.
        if (!qEnvironmentVariableIsSet("SAVE_SYNC_KEYRING")) {
            QSKIP("SAVE_SYNC_KEYRING isn't set");
        }
#endif
        namespace Store = QtCommon::PasswordStore;
        const auto account = QStringLiteral("test ") + QUuid::createUuid().toString();
        const auto other = account + QStringLiteral(" other");
        const auto password = QStringLiteral("p\u00e4ss \"w\u00f6rd\" \U0001F511");
        QCOMPARE(Store::Load(account), std::optional<QString>{});
        QCOMPARE(Store::Save(account, QStringLiteral("old")), Store::Result::Done);
        QCOMPARE(Store::Save(account, password), Store::Result::Done);
        QCOMPARE(Store::Load(account), std::optional{password});
        QCOMPARE(Store::Load(other), std::optional<QString>{});
        Store::Remove(account);
        QCOMPARE(Store::Load(account), std::optional<QString>{});
    }

    /// Set SAVE_SYNC_WEBDAV_URL, _USER and _PASSWORD to try a real server. Lichii's folder on it
    /// is removed.
    void realServer() {
        const auto text = [](const char* name) { return qEnvironmentVariable(name); };
        const auto address = Sync::ParseWebDavAddress(text("SAVE_SYNC_WEBDAV_URL"));
        if (!address) {
            QSKIP("SAVE_SYNC_WEBDAV_URL isn't set");
        }
        const auto open = [&](const QString& password) {
            return Sync::OpenWebDav(*address, text("SAVE_SYNC_WEBDAV_USER"),
                                    [password] { return std::optional{password}; });
        };
        const auto password = text("SAVE_SYNC_WEBDAV_PASSWORD");
        for (const std::string folder : {"saves", "pcs"}) {
            const auto remote = open(password);
            std::vector<Sync::RemoteFile> files;
            const auto error = remote->List(folder, files, {});
            QVERIFY2(!error, error.detail.c_str());
            for (const auto& file : files) {
                QVERIFY(!remote->Remove(folder + "/" + file.name, {}));
            }
        }
        QCOMPARE(ListOf(*open(QStringLiteral("wrong"))), Problem::SignIn);
        QCOMPARE(ListOf(*Sync::OpenWebDav(address->resolved(QUrl(QStringLiteral("nowhere/"))),
                                          text("SAVE_SYNC_WEBDAV_USER"),
                                          [&] { return std::optional{password}; })),
                 Problem::WrongAddress);
        const QTemporaryDir directory;
        const fs::path root{directory.path().toStdU16String()};
        Pc a{root, "Desktop", open(password)};
        Pc b{root, "Laptop", open(password)};
        QVERIFY(!a.Connect());
        QVERIFY(!b.Connect());
        std::string large(20'000'000, '\0');
        std::mt19937 random{5};
        std::ranges::generate(large, [&random] { return static_cast<char>(random()); });
        a.Play(large);
        const auto error = a.Run();
        QVERIFY2(!error, error.detail.c_str());
        QVERIFY(!b.Run());
        QVERIFY(b.Live() == large);
        PlayAtRandom(a, b, 3, 40, 20);
    }
};

QTEST_GUILESS_MAIN(SaveWebDavTest)

#include "save_webdav.moc"
