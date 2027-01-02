// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <initializer_list>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <zlib.h>

#include "core/file_sys/romfs.h"
#include "core/file_sys/system_archive/system_archive.h"
#include "core/file_sys/vfs/vfs.h"

namespace {

constexpr u64 NgWordId = 0x0100000000000806;
constexpr u64 NgWord2Id = 0x0100000000000823;

// The list of each language the SDK's profanity filter can ask for, besides the common one.
constexpr int NumLists = 16;

FileSys::VirtualDir OpenAsGuest(u64 title_id) {
    const auto romfs = FileSys::SystemArchive::SynthesizeSystemArchive(title_id);
    REQUIRE(romfs != nullptr);
    const auto dir = FileSys::ExtractRomFS(romfs);
    REQUIRE(dir != nullptr);
    return dir;
}

void CheckWordList(const FileSys::VirtualDir& dir, const std::string& name) {
    INFO(name);
    const auto file = dir->GetFile(name);
    REQUIRE(file != nullptr);
    const auto bytes = file->ReadAllBytes();
    REQUIRE(bytes.size() >= 4);
    CHECK(bytes.size() % 2 == 0);
    // UTF-16 with a big endian byte order mark, one pattern per line.
    CHECK(bytes[0] == 0xFE);
    CHECK(bytes[1] == 0xFF);
    CHECK(bytes[bytes.size() - 2] == 0x00);
    CHECK(bytes[bytes.size() - 1] == 0x0A);
}

void CheckGzip(const FileSys::VirtualDir& dir, const std::string& name) {
    INFO(name);
    const auto file = dir->GetFile(name);
    REQUIRE(file != nullptr);
    auto bytes = file->ReadAllBytes();
    std::vector<u8> output(0x10000);
    z_stream stream{};
    REQUIRE(inflateInit2(&stream, 16 + MAX_WBITS) == Z_OK);
    stream.next_in = bytes.data();
    stream.avail_in = static_cast<uInt>(bytes.size());
    stream.next_out = output.data();
    stream.avail_out = static_cast<uInt>(output.size());
    const int result = inflate(&stream, Z_FINISH);
    inflateEnd(&stream);
    CHECK(result == Z_STREAM_END);
}

} // Anonymous namespace

TEST_CASE("NgWord without firmware has the word list of every language", "[core][ng_word]") {
    const auto dir = OpenAsGuest(NgWordId);
    CheckWordList(dir, "common.txt");
    for (int list = 0; list < NumLists; ++list) {
        CheckWordList(dir, fmt::format("{}.txt", list));
    }
    REQUIRE(dir->GetFile("version.dat") != nullptr);
    CHECK(dir->GetFile("version.dat")->GetSize() == 4);
    CHECK(dir->GetFiles().size() == NumLists + 2);
}

TEST_CASE("NgWord2 without firmware has the automata of every language", "[core][ng_word]") {
    const auto dir = OpenAsGuest(NgWord2Id);
    for (const char* kind : {"b1", "b2", "not_b"}) {
        CheckGzip(dir, fmt::format("ac_common_{}_nx", kind));
        for (int list = 0; list < NumLists; ++list) {
            CheckGzip(dir, fmt::format("ac_{}_{}_nx", list, kind));
        }
    }
    REQUIRE(dir->GetFile("version.dat") != nullptr);
    CHECK(dir->GetFile("version.dat")->GetSize() == 4);
    CHECK(dir->GetFiles().size() == (NumLists + 1) * 3 + 1);
}
