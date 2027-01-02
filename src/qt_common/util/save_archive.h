// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include <QDateTime>
#include <QIODevice>
#include <QString>
#include <fmt/format.h>
#include <openssl/evp.h>
#include <quazip.h>
#include <quazipfile.h>

#include "common/common_types.h"
#include "common/fs/host_path.h"

/// What the backups of saves and the files for consoles share.
namespace QtCommon::SaveBackups {

constexpr std::size_t ChunkSize = 1024 * 1024;

inline QString PathText(const std::filesystem::path& path) {
    return QString::fromStdU16String(Common::FS::NativePath(path).u16string());
}

inline QString Text(std::string_view utf8) {
    return QString::fromUtf8(utf8.data(), static_cast<qsizetype>(utf8.size()));
}

class Sha256 final {
public:
    Sha256() : context(EVP_MD_CTX_new(), &EVP_MD_CTX_free) {
        EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr);
    }

    void Add(const void* data, std::size_t size) {
        EVP_DigestUpdate(context.get(), data, size);
    }

    void Add(std::string_view text) {
        const u64 size = text.size();
        Add(&size, sizeof(size));
        Add(text.data(), text.size());
    }

    std::string Hex() {
        std::array<u8, 32> digest{};
        EVP_DigestFinal_ex(context.get(), digest.data(), nullptr);
        std::string hex;
        for (const u8 byte : digest) {
            hex += fmt::format("{:02x}", byte);
        }
        return hex;
    }

private:
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context;
};

/// A name that ends in a slash is a folder. `modified` is in nanoseconds since 1970.
inline bool AddToZip(QuaZip& zip, const QString& name, s64 modified, QIODevice* source,
                     const std::atomic_bool* cancel) {
    QuaZipNewInfo info(name);
    info.dateTime = QDateTime::fromMSecsSinceEpoch(modified / 1'000'000);
    info.setPermissions(name.endsWith(QLatin1Char('/'))
                            ? QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner
                            : QFile::ReadOwner | QFile::WriteOwner);
    QuaZipFile file(&zip);
    if (!file.open(QIODevice::WriteOnly, info, nullptr, 0, Z_DEFLATED, Z_BEST_SPEED)) {
        return false;
    }
    if (source != nullptr) {
        QByteArray buffer(ChunkSize, Qt::Uninitialized);
        for (;;) {
            const auto read = source->read(buffer.data(), buffer.size());
            if (read == 0) {
                break;
            }
            if (read < 0 || (cancel != nullptr && *cancel) ||
                file.write(buffer.constData(), read) != read) {
                return false;
            }
        }
    }
    file.close();
    return file.getZipError() == ZIP_OK;
}

} // namespace QtCommon::SaveBackups
