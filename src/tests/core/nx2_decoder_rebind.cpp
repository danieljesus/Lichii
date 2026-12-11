// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <mutex>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/nx2_gsv.h"

namespace {

using Objects = Service::Nx2NativeObjects;

constexpr u64 A = 0x10000000;
constexpr u64 B = 0x20000000;
constexpr u64 Size = 0x100000;

// Memory 1 bound by 114 at A, backing decoder image 7 with `maps` outstanding 426 maps.
void Setup(Objects& objects, u32 maps) {
    auto& memory = objects.memories[1];
    memory.size = Size;
    memory.address = A;
    memory.bound_size = Size;
    memory.bound = true;
    auto& image = objects.images[7];
    image.memory = 1;
    image.decoder = true;
    image.decoder_mutex = std::make_shared<std::mutex>();
    image.size = Size / 2;
    image.gpu_maps = maps;
    image.mapped_here = maps != 0;
}

} // Anonymous namespace

// RomainROCH's sequence from #2640: 426 at A, a 114/423 bind to B, then the last 427 (or 112,
// 912) released the range at B. A move is now refused while a map is outstanding.
TEST_CASE("A rebind that moves a memory with mapped decoder images is refused", "[nx2_gsv]") {
    Objects objects;
    Setup(objects, 1);
    std::scoped_lock lk{objects.mutex};
    CHECK(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
    CHECK(objects.RebindMovesMappedImages(1, A, Size / 2, 0, 0));  // a smaller range
    CHECK(objects.RebindMovesMappedImages(1, A, Size, 3, 0x1000)); // into GPU memory (423)
    CHECK(objects.RebindMovesMappedImages(1, A, Size, 0, 0x1000)); // another parent offset only
}

TEST_CASE("A mapped image counts even if its map count wrapped to 0", "[nx2_gsv]") {
    Objects objects;
    Setup(objects, 0);
    objects.images[7].mapped_here = true;
    std::scoped_lock lk{objects.mutex};
    CHECK(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
}

// 426 twice (the second at an alias VA), then 427 of the primary: the alias outlives it, 426 keeps
// the backing, and a later 426 restores the primary map at the memory's address.
TEST_CASE("A memory whose image keeps an alias map after its primary 427 does not move",
          "[nx2_gsv]") {
    Objects objects;
    Setup(objects, 1);
    auto& image = objects.images[7];
    image.mapped_here = false;
    image.primary_mapped = false;
    image.owns_backing = true;
    image.alias_gpu_vas.push_back(0xB000000000ULL);
    std::scoped_lock lk{objects.mutex};
    CHECK(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
    image.gpu_maps = 0; // a wrapped count: the alias and the backing still hold it
    CHECK(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
    image.alias_gpu_vas.clear();
    CHECK(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
    image.owns_backing = false;
    CHECK_FALSE(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
}

// Each of these holds the memory by one term of the check alone, with no map counted.
TEST_CASE("An alias map alone keeps a memory from moving", "[nx2_gsv]") {
    Objects objects;
    Setup(objects, 0);
    auto& image = objects.images[7];
    image.alias_gpu_vas.push_back(0xB000000000ULL);
    std::scoped_lock lk{objects.mutex};
    REQUIRE(image.gpu_maps == 0);
    REQUIRE_FALSE(image.mapped_here);
    REQUIRE_FALSE(image.primary_mapped);
    REQUIRE_FALSE(image.owns_backing);
    CHECK(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
}

TEST_CASE("A primary map alone keeps a memory from moving", "[nx2_gsv]") {
    Objects objects;
    Setup(objects, 0);
    auto& image = objects.images[7];
    image.primary_mapped = true;
    std::scoped_lock lk{objects.mutex};
    REQUIRE(image.gpu_maps == 0);
    REQUIRE_FALSE(image.mapped_here);
    REQUIRE_FALSE(image.owns_backing);
    REQUIRE(image.alias_gpu_vas.empty());
    CHECK(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
}

TEST_CASE("A memory may move once its images' last map is undone", "[nx2_gsv]") {
    Objects objects;
    Setup(objects, 2);
    std::scoped_lock lk{objects.mutex};
    REQUIRE(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
    // Two 427s: the last one ends the maps and takes the mapping (TakeDecoderMapping).
    auto& image = objects.images[7];
    --image.gpu_maps;
    CHECK(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
    --image.gpu_maps;
    image.mapped_here = false;
    CHECK_FALSE(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
}

TEST_CASE("The decoder images' mutexes of one memory, in image order", "[nx2_gsv]") {
    Objects objects;
    Setup(objects, 0);
    auto& other = objects.images[9];
    other.memory = 1;
    other.decoder_mutex = std::make_shared<std::mutex>();
    objects.images[11].memory = 2;
    objects.images[11].decoder_mutex = std::make_shared<std::mutex>();
    std::scoped_lock lk{objects.mutex};
    const auto mutexes = objects.DecoderMutexesOf(1);
    REQUIRE(mutexes.size() == 2);
    CHECK(mutexes[0] == objects.images[7].decoder_mutex);
    CHECK(mutexes[1] == other.decoder_mutex);
}

TEST_CASE("A rebind to the same range is accepted while maps are outstanding", "[nx2_gsv]") {
    Objects objects;
    Setup(objects, 2);
    std::scoped_lock lk{objects.mutex};
    CHECK_FALSE(objects.RebindMovesMappedImages(1, A, Size, 0, 0));
}

TEST_CASE("A memory without outstanding maps may move", "[nx2_gsv]") {
    Objects objects;
    Setup(objects, 0);
    std::scoped_lock lk{objects.mutex};
    CHECK_FALSE(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
    // An unbound memory, and one 111 never made, are not a move either.
    objects.memories[1].bound = false;
    objects.images[7].gpu_maps = 1;
    CHECK_FALSE(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
    CHECK_FALSE(objects.RebindMovesMappedImages(2, B, Size, 0, 0));
}

TEST_CASE("Maps of another memory's images don't hold this one", "[nx2_gsv]") {
    Objects objects;
    Setup(objects, 0);
    auto& other = objects.images[9];
    other.memory = 2;
    other.gpu_maps = 1;
    std::scoped_lock lk{objects.mutex};
    CHECK_FALSE(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
}
