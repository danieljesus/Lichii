// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/logging.h"
#include "qt_common/util/password_store.h"

#ifdef _WIN32
#include <windows.h>

#include <wincred.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#else
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusReply>
#include <QDBusVariant>
#include <QEventLoop>
#include <QMap>
#include <QTimer>
#endif

namespace QtCommon::PasswordStore {

#ifdef _WIN32

namespace {

std::wstring TargetOf(const QString& account) {
    return QStringLiteral("Lichii save sync/%1").arg(account).toStdWString();
}

} // Anonymous namespace

Result Save(const QString& account, const QString& password) {
    auto target = TargetOf(account);
    auto user = account.toStdWString();
    auto secret = password.toUtf8();
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = target.data();
    credential.UserName = user.data();
    credential.CredentialBlob = reinterpret_cast<LPBYTE>(secret.data());
    credential.CredentialBlobSize = static_cast<DWORD>(secret.size());
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    if (CredWriteW(&credential, 0)) {
        return Result::Done;
    }
    const auto error = GetLastError();
    LOG_ERROR(Frontend, "Credential Manager can't keep the password: {}", error);
    return error == ERROR_NO_SUCH_LOGON_SESSION ? Result::NoStore : Result::Failed;
}

std::optional<QString> Load(const QString& account) {
    PCREDENTIALW credential = nullptr;
    if (!CredReadW(TargetOf(account).c_str(), CRED_TYPE_GENERIC, 0, &credential)) {
        return std::nullopt;
    }
    auto password = QString::fromUtf8(reinterpret_cast<const char*>(credential->CredentialBlob),
                                      static_cast<qsizetype>(credential->CredentialBlobSize));
    CredFree(credential);
    return password;
}

void Remove(const QString& account) {
    CredDeleteW(TargetOf(account).c_str(), CRED_TYPE_GENERIC, 0);
}

#elif defined(__APPLE__)

namespace {

/// Lets go of a CoreFoundation object at the end of its scope.
template <typename T>
class Owned {
public:
    explicit Owned(T object_) : object{object_} {}
    ~Owned() {
        if (object) {
            CFRelease(object);
        }
    }
    Owned(const Owned&) = delete;
    Owned& operator=(const Owned&) = delete;

    T Get() const {
        return object;
    }

private:
    T object;
};

CFMutableDictionaryRef MakeQuery(const QString& account) {
    auto* const query = CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks,
                                                  &kCFTypeDictionaryValueCallBacks);
    const Owned name{account.toCFString()};
    CFDictionarySetValue(query, kSecClass, kSecClassGenericPassword);
    CFDictionarySetValue(query, kSecAttrService, CFSTR("Lichii save sync"));
    CFDictionarySetValue(query, kSecAttrAccount, name.Get());
    return query;
}

} // Anonymous namespace

Result Save(const QString& account, const QString& password) {
    Remove(account);
    const Owned query{MakeQuery(account)};
    const Owned secret{password.toUtf8().toCFData()};
    CFDictionarySetValue(query.Get(), kSecValueData, secret.Get());
    const auto status = SecItemAdd(query.Get(), nullptr);
    if (status == errSecSuccess) {
        return Result::Done;
    }
    LOG_ERROR(Frontend, "The keychain can't keep the password: {}", status);
    return status == errSecNotAvailable || status == errSecNoDefaultKeychain ||
                   status == errSecInteractionNotAllowed
               ? Result::NoStore
               : Result::Failed;
}

std::optional<QString> Load(const QString& account) {
    const Owned query{MakeQuery(account)};
    CFDictionarySetValue(query.Get(), kSecReturnData, kCFBooleanTrue);
    CFTypeRef found = nullptr;
    if (SecItemCopyMatching(query.Get(), &found) != errSecSuccess || !found) {
        return std::nullopt;
    }
    const Owned secret{static_cast<CFDataRef>(found)};
    return QString::fromUtf8(QByteArray::fromCFData(secret.Get()));
}

void Remove(const QString& account) {
    const Owned query{MakeQuery(account)};
    SecItemDelete(query.Get());
}

#else

namespace {

/// https://specifications.freedesktop.org/secret-service-spec
struct Secret {
    QDBusObjectPath session;
    QByteArray parameters;
    QByteArray value;
    QString content_type;

    friend QDBusArgument& operator<<(QDBusArgument& argument, const Secret& secret) {
        argument.beginStructure();
        argument << secret.session << secret.parameters << secret.value << secret.content_type;
        argument.endStructure();
        return argument;
    }
    friend const QDBusArgument& operator>>(const QDBusArgument& argument, Secret& secret) {
        argument.beginStructure();
        argument >> secret.session >> secret.parameters >> secret.value >> secret.content_type;
        argument.endStructure();
        return argument;
    }
};

using Attributes = QMap<QString, QString>;

constexpr int AnswerMs = 10'000;
/// The player types the password of the keyring in this time.
constexpr int PromptMs = 120'000;

const QString Bus = QStringLiteral("org.freedesktop.secrets");
const QString Root = QStringLiteral("/org/freedesktop/secrets");
const QString Service = QStringLiteral("org.freedesktop.Secret.Service");

class Keyring {
public:
    Keyring() {
        qDBusRegisterMetaType<Secret>();
        qDBusRegisterMetaType<Attributes>();
        const auto reply = Call(Root, Service, QStringLiteral("OpenSession"),
                                {QStringLiteral("plain"),
                                 QVariant::fromValue(QDBusVariant(QString{}))});
        if (reply.type() == QDBusMessage::ReplyMessage && reply.arguments().size() == 2) {
            session = reply.arguments()[1].value<QDBusObjectPath>();
        }
    }
    ~Keyring() {
        if (IsOpen()) {
            Call(session.path(), QStringLiteral("org.freedesktop.Secret.Session"),
                 QStringLiteral("Close"), {});
        }
    }
    Keyring(const Keyring&) = delete;
    Keyring& operator=(const Keyring&) = delete;

    bool IsOpen() const {
        return !session.path().isEmpty();
    }

    QDBusMessage Call(const QString& path, const QString& interface, const QString& method,
                      const QVariantList& arguments) const {
        auto message = QDBusMessage::createMethodCall(Bus, path, interface, method);
        message.setArguments(arguments);
        return QDBusConnection::sessionBus().call(message, QDBus::Block, AnswerMs);
    }

    bool Unlock(const QDBusObjectPath& path) const {
        const QVariantList what{QVariant::fromValue(QList<QDBusObjectPath>{path})};
        const auto method = QStringLiteral("Unlock");
        auto reply = Call(Root, Service, method, what);
        if (reply.type() != QDBusMessage::ReplyMessage || reply.arguments().size() != 2) {
            return false;
        }
        if (const auto prompt = reply.arguments()[1].value<QDBusObjectPath>();
            prompt.path() != QLatin1String("/")) {
            Ask(prompt);
            reply = Call(Root, Service, method, what);
        }
        return reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty() &&
               !qdbus_cast<QList<QDBusObjectPath>>(reply.arguments()[0]).isEmpty();
    }

    void Ask(const QDBusObjectPath& prompt) const {
        const auto interface = QStringLiteral("org.freedesktop.Secret.Prompt");
        QEventLoop loop;
        QDBusConnection::sessionBus().connect(Bus, prompt.path(), interface,
                                              QStringLiteral("Completed"), &loop, SLOT(quit()));
        QTimer::singleShot(PromptMs, &loop, &QEventLoop::quit);
        if (Call(prompt.path(), interface, QStringLiteral("Prompt"), {QString{}}).type() ==
            QDBusMessage::ReplyMessage) {
            loop.exec();
        }
    }

    QList<QDBusObjectPath> Find(const QString& account) const {
        const auto reply = Call(Root, Service, QStringLiteral("SearchItems"),
                                {QVariant::fromValue(AttributesOf(account))});
        QList<QDBusObjectPath> items;
        if (reply.type() == QDBusMessage::ReplyMessage) {
            for (const auto& list : reply.arguments()) {
                items += qdbus_cast<QList<QDBusObjectPath>>(list);
            }
        }
        return items;
    }

    static Attributes AttributesOf(const QString& account) {
        return {{QStringLiteral("application"), QStringLiteral("lichii-save-sync")},
                {QStringLiteral("account"), account}};
    }

    QDBusObjectPath session;
};

} // Anonymous namespace

Result Save(const QString& account, const QString& password) {
    const Keyring keyring;
    if (!keyring.IsOpen()) {
        return Result::NoStore;
    }
    const auto alias = keyring.Call(Root, Service, QStringLiteral("ReadAlias"),
                                    {QStringLiteral("default")});
    const auto collection =
        alias.type() == QDBusMessage::ReplyMessage && !alias.arguments().isEmpty()
            ? alias.arguments()[0].value<QDBusObjectPath>()
            : QDBusObjectPath{};
    if (collection.path().size() < 2 || !keyring.Unlock(collection)) {
        return Result::NoStore;
    }
    const QString item = QStringLiteral("org.freedesktop.Secret.Item.");
    const QVariantMap properties{
        {item + QStringLiteral("Label"), QStringLiteral("Lichii save sync")},
        {item + QStringLiteral("Attributes"),
         QVariant::fromValue(Keyring::AttributesOf(account))}};
    const Secret secret{keyring.session, {}, password.toUtf8(), QStringLiteral("text/plain")};
    const auto reply = keyring.Call(collection.path(),
                                    QStringLiteral("org.freedesktop.Secret.Collection"),
                                    QStringLiteral("CreateItem"),
                                    {properties, QVariant::fromValue(secret), true});
    if (reply.type() == QDBusMessage::ReplyMessage && reply.arguments().size() == 2) {
        if (const auto prompt = reply.arguments()[1].value<QDBusObjectPath>();
            prompt.path() != QLatin1String("/")) {
            keyring.Ask(prompt);
        }
    }
    if (Load(account) == password) {
        return Result::Done;
    }
    LOG_ERROR(Frontend, "The keyring can't keep the password: {}",
              reply.errorMessage().toStdString());
    return Result::Failed;
}

std::optional<QString> Load(const QString& account) {
    const Keyring keyring;
    if (!keyring.IsOpen()) {
        return std::nullopt;
    }
    for (const auto& item : keyring.Find(account)) {
        if (!keyring.Unlock(item)) {
            continue;
        }
        const auto reply = keyring.Call(item.path(), QStringLiteral("org.freedesktop.Secret.Item"),
                                        QStringLiteral("GetSecret"),
                                        {QVariant::fromValue(keyring.session)});
        if (reply.type() == QDBusMessage::ReplyMessage && !reply.arguments().isEmpty()) {
            return QString::fromUtf8(qdbus_cast<Secret>(reply.arguments()[0]).value);
        }
    }
    return std::nullopt;
}

void Remove(const QString& account) {
    const Keyring keyring;
    if (!keyring.IsOpen()) {
        return;
    }
    for (const auto& item : keyring.Find(account)) {
        if (!keyring.Unlock(item)) {
            LOG_ERROR(Frontend, "The keyring stays locked, so the password stays in it");
            continue;
        }
        const auto reply =
            keyring.Call(item.path(), QStringLiteral("org.freedesktop.Secret.Item"),
                         QStringLiteral("Delete"), {});
        if (const auto arguments = reply.arguments();
            reply.type() == QDBusMessage::ReplyMessage && !arguments.isEmpty() &&
            arguments[0].value<QDBusObjectPath>().path() != QLatin1String("/")) {
            keyring.Ask(arguments[0].value<QDBusObjectPath>());
        }
    }
}

#endif

} // namespace QtCommon::PasswordStore
