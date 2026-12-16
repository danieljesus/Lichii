// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/aggregate_field_count.h"
#include "common/common_types.h"
#include "shader_recompiler/info_serialize.h"
#include "shader_recompiler/shader_info.h"

// A precompiled compute pipeline is created from the infos kept in the precompiled file, not from
// a fresh translation. A shader whose warp-ordered shared-memory reads the pipeline keeps in one
// subgroup (WarpSharedOrderPass, #2082): the pipeline reads info.orders_warp_shared_memory.
TEST_CASE("Shader info: orders_warp_shared_memory survives serialization", "[video_core]") {
    const auto round_trip = [](const Shader::Info& info) {
        std::vector<u8> bytes;
        Shader::SerializeInfo(info, bytes);
        std::span<const u8> in{bytes};
        Shader::Info read{};
        REQUIRE(Shader::DeserializeInfo(in, read));
        REQUIRE(in.empty());
        return std::make_pair(read, bytes);
    };

    Shader::Info plain{};
    Shader::Info ordered{};
    ordered.orders_warp_shared_memory = true;

    const auto [plain_read, plain_bytes] = round_trip(plain);
    const auto [ordered_read, ordered_bytes] = round_trip(ordered);
    REQUIRE_FALSE(plain_read.orders_warp_shared_memory);
    REQUIRE(ordered_read.orders_warp_shared_memory);
    REQUIRE(plain_bytes.size() == ordered_bytes.size());
    REQUIRE(plain_bytes != ordered_bytes);
}

// A typeless read on a host without formatless storage image reads declares the bound image's
// format, which the descriptor keeps in read_format (#2814). A precompiled pipeline's descriptor
// has to carry it, and say when there is none.
TEST_CASE("Shader info: an image descriptor's read_format survives serialization",
          "[video_core]") {
    const auto with_format = [](std::optional<Shader::TexturePixelFormat> format) {
        Shader::Info info{};
        Shader::ImageDescriptor image{};
        image.type = Shader::TextureType::Color2D;
        image.is_read = true;
        image.cbuf_offset = 0x40;
        image.count = 1;
        image.read_format = format;
        info.image_descriptors.push_back(image);
        return info;
    };
    const auto round_trip = [](const Shader::Info& info) {
        std::vector<u8> bytes;
        Shader::SerializeInfo(info, bytes);
        std::span<const u8> in{bytes};
        Shader::Info read{};
        REQUIRE(Shader::DeserializeInfo(in, read));
        REQUIRE(in.empty());
        return std::make_pair(read, bytes);
    };

    const auto [none_read, none_bytes] = round_trip(with_format(std::nullopt));
    const auto [set_read, set_bytes] =
        round_trip(with_format(Shader::TexturePixelFormat::A8B8G8R8_UINT));
    REQUIRE(none_read.image_descriptors.size() == 1);
    REQUIRE(set_read.image_descriptors.size() == 1);
    CHECK_FALSE(none_read.image_descriptors[0].read_format.has_value());
    REQUIRE(set_read.image_descriptors[0].read_format.has_value());
    CHECK(*set_read.image_descriptors[0].read_format == Shader::TexturePixelFormat::A8B8G8R8_UINT);
    CHECK(set_read.image_descriptors[0] == with_format(Shader::TexturePixelFormat::A8B8G8R8_UINT)
                                              .image_descriptors[0]);
    CHECK(set_bytes.size() == none_bytes.size() + sizeof(Shader::TexturePixelFormat));

    // A presence byte other than 0 or 1 is a damaged file, not a format.
    std::vector<u8> damaged = none_bytes;
    const auto flag = std::ranges::mismatch(none_bytes, set_bytes).in1 - none_bytes.begin();
    REQUIRE(static_cast<size_t>(flag) < damaged.size());
    damaged[static_cast<size_t>(flag)] = 2;
    std::span<const u8> in{damaged};
    Shader::Info read{};
    CHECK_FALSE(Shader::DeserializeInfo(in, read));
}

// A vertex shader that puts every vertex on the far plane (#1915) is drawn with its depth clamped
// to it; the pipeline reads info.position_on_far_plane, so a precompiled info has to carry it.
TEST_CASE("Shader info: position_on_far_plane survives serialization", "[video_core]") {
    const auto round_trip = [](const Shader::Info& info) {
        std::vector<u8> bytes;
        Shader::SerializeInfo(info, bytes);
        std::span<const u8> in{bytes};
        Shader::Info read{};
        REQUIRE(Shader::DeserializeInfo(in, read));
        REQUIRE(in.empty());
        return std::make_pair(read, bytes);
    };

    Shader::Info plain{};
    Shader::Info sky{};
    sky.position_on_far_plane = true;

    const auto [plain_read, plain_bytes] = round_trip(plain);
    const auto [sky_read, sky_bytes] = round_trip(sky);
    REQUIRE_FALSE(plain_read.position_on_far_plane);
    REQUIRE(sky_read.position_on_far_plane);
    REQUIRE(plain_bytes.size() == sky_bytes.size());
    REQUIRE(plain_bytes != sky_bytes);
}

// The outputs an indexed attribute store may write (nx2 90d448a737): the SPIR-V backend's
// indexed store function switches over them. Kept infos dropped them, so the infos a precompiled
// pipeline is created with had none, and the checks that compare kept infos with a translation
// could not tell.
TEST_CASE("Shader info: indexed_stores survives serialization", "[video_core]") {
    using Shader::IR::Attribute;
    Shader::Info info{};
    info.stores.Set(Attribute::PositionX, true);
    info.stores.Set(Attribute::Generic0X, true);
    info.stores.Set(Attribute::Generic3W, true);
    info.indexed_stores.Set(Attribute::PositionX, true);
    info.indexed_stores.Set(Attribute::Generic3W, true);
    info.indexed_stores.Set(Attribute::ClipDistance5, true);

    std::vector<u8> bytes;
    Shader::SerializeInfo(info, bytes);
    std::span<const u8> in{bytes};
    Shader::Info read{};
    REQUIRE(Shader::DeserializeInfo(in, read));
    REQUIRE(in.empty());
    CHECK(read.indexed_stores.mask == info.indexed_stores.mask);
    CHECK(read.stores.mask == info.stores.mask);
    CHECK(read == info);

    // An info without them gives other bytes.
    Shader::Info plain = info;
    plain.indexed_stores = {};
    std::vector<u8> plain_bytes;
    Shader::SerializeInfo(plain, plain_bytes);
    CHECK(plain_bytes != bytes);
}

// On every compiler, unlike the sizeof checks that only 64-bit MSVC made: a member added to a
// struct the serializer keeps, and not listed in its Visit function, fails here.
TEST_CASE("Shader info: the serializer lists every member of the structs it keeps",
          "[video_core]") {
    const Shader::VisitedInfoFields visited = Shader::CountVisitedInfoFields();
    CHECK(visited.info == Common::AggregateFieldCount<Shader::Info>);
    CHECK(visited.constant_buffer == Common::AggregateFieldCount<Shader::ConstantBufferDescriptor>);
    CHECK(visited.storage_buffer == Common::AggregateFieldCount<Shader::StorageBufferDescriptor>);
    CHECK(visited.write_extent == Common::AggregateFieldCount<Shader::StorageWriteExtent>);
    CHECK(visited.texture_buffer == Common::AggregateFieldCount<Shader::TextureBufferDescriptor>);
    CHECK(visited.image_buffer == Common::AggregateFieldCount<Shader::ImageBufferDescriptor>);
    CHECK(visited.texture == Common::AggregateFieldCount<Shader::TextureDescriptor>);
    CHECK(visited.image == Common::AggregateFieldCount<Shader::ImageDescriptor>);
}
