// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/nx2_gsv.h"

namespace {

using Objects = Service::Nx2NativeObjects;
using Backing = Objects::Backing;
using Primary = Objects::Image::Primary;

constexpr u64 A = 0x10000000;
constexpr u64 B = 0x20000000;
constexpr u64 Size = 0x100000;

// Memory 1 bound by 114 at A, backing decoder image 7, which 426 has not mapped.
Objects::Image& Setup(Objects& objects) {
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
    return image;
}

// A 426 of `image` at its address in memory 1, with the GPU backing 426 finds there.
u64 Map(Objects& objects, Objects::Image& image, Backing backing) {
    const auto mapping = objects.ReserveImageMapping(image, A + image.offset, backing);
    REQUIRE(mapping);
    return mapping->address;
}

// A 427 of `va`, as UnmapNativeImage takes it: an alias map by its address, the primary one by
// the image's address; the 427 that ends the last map takes the backing (TakeDecoderMapping).
void Unmap(Objects::Image& image, u64 va) {
    if (const auto alias = std::ranges::find(image.alias_gpu_vas, va);
        alias != image.alias_gpu_vas.end()) {
        image.alias_gpu_vas.erase(alias);
    } else if (va == A + image.offset) {
        image.primary = Primary::None;
    }
    if (image.primary == Primary::None && image.alias_gpu_vas.empty()) {
        image.owns_backing = false;
    }
}

bool MovesTo(Objects& objects, u64 address) {
    std::scoped_lock lk{objects.mutex};
    return objects.RebindMovesMappedImages(1, address, Size, 0, 0);
}

} // Anonymous namespace

// RomainROCH's sequence from #2640: 426 at A, a 114/423 bind to B, then the last 427 (or 112,
// 912) released the range at B. A move is now refused while a map is outstanding.
TEST_CASE("A rebind that moves a memory with mapped decoder images is refused", "[nx2_gsv]") {
    Objects objects;
    auto& image = Setup(objects);
    Map(objects, image, Backing::None);
    REQUIRE(image.primary == Primary::Owned);
    std::scoped_lock lk{objects.mutex};
    CHECK(objects.RebindMovesMappedImages(1, B, Size, 0, 0));
    CHECK(objects.RebindMovesMappedImages(1, A, Size / 2, 0, 0));  // a smaller range
    CHECK(objects.RebindMovesMappedImages(1, A, Size, 3, 0x1000)); // into GPU memory (423)
    CHECK(objects.RebindMovesMappedImages(1, A, Size, 0, 0x1000)); // another parent offset only
}

// Each of these holds the memory by one term of the check alone.
TEST_CASE("A borrowed primary map alone keeps a memory from moving", "[nx2_gsv]") {
    // 426 of an image the GPU already maps at its own address: the map is the primary one, but
    // the backing is not 426's.
    Objects objects;
    auto& image = Setup(objects);
    CHECK(Map(objects, image, Backing::Identity) == A);
    REQUIRE(image.primary == Primary::Borrowed);
    REQUIRE_FALSE(image.owns_backing);
    REQUIRE(image.alias_gpu_vas.empty());
    CHECK(MovesTo(objects, B));
}

TEST_CASE("An alias map alone keeps a memory from moving", "[nx2_gsv]") {
    // 426 of an image backed only at another GPU address: its one map is at an alias address.
    Objects objects;
    auto& image = Setup(objects);
    CHECK(Map(objects, image, Backing::Other) != A);
    REQUIRE(image.primary == Primary::None);
    REQUIRE_FALSE(image.owns_backing);
    REQUIRE(image.alias_gpu_vas.size() == 1);
    CHECK(MovesTo(objects, B));
}

TEST_CASE("The backing 426 took alone keeps a memory from moving", "[nx2_gsv]") {
    // 426 and 427 don't leave this state (the 427 that ends the last map releases the backing),
    // but a release then would still be taken from the memory's address.
    Objects objects;
    auto& image = Setup(objects);
    image.owns_backing = true;
    REQUIRE(image.primary == Primary::None);
    REQUIRE(image.alias_gpu_vas.empty());
    CHECK(MovesTo(objects, B));
}

// 426 twice (the second at an alias VA), then 427 of the primary: the alias outlives it, 426 keeps
// the backing, and a later 426 restores the primary map at the memory's address.
TEST_CASE("A memory whose image keeps an alias map after its primary 427 does not move",
          "[nx2_gsv]") {
    Objects objects;
    auto& image = Setup(objects);
    const u64 primary = Map(objects, image, Backing::None);
    const u64 alias = Map(objects, image, Backing::Identity);
    Unmap(image, primary);
    REQUIRE(image.primary == Primary::None);
    REQUIRE(image.owns_backing);
    CHECK(MovesTo(objects, B));
    Unmap(image, alias);
    REQUIRE_FALSE(image.owns_backing);
    CHECK_FALSE(MovesTo(objects, B));
}

TEST_CASE("A memory may move once its images' last map is undone", "[nx2_gsv]") {
    Objects objects;
    auto& image = Setup(objects);
    const u64 primary = Map(objects, image, Backing::None);
    const u64 alias = Map(objects, image, Backing::Identity);
    REQUIRE(MovesTo(objects, B));
    Unmap(image, alias);
    CHECK(MovesTo(objects, B));
    Unmap(image, primary);
    CHECK_FALSE(MovesTo(objects, B));
}

// A camera image pool (1211) has one entry per image on the pool's memory, each with its mutex.
TEST_CASE("A mapped camera image keeps its pool's memory from moving", "[nx2_gsv]") {
    Objects objects;
    auto& decoder = Setup(objects);
    decoder.memory = 2;
    for (u32 i = 0; i < 3; ++i) {
        auto& member = objects.images[20 + i];
        member.memory = 1;
        member.size = Size / 4;
        member.offset = member.size * i;
        member.decoder_mutex = std::make_shared<std::mutex>();
    }
    {
        std::scoped_lock lk{objects.mutex};
        CHECK(objects.DecoderMutexesOf(1).size() == 3);
    }
    CHECK_FALSE(MovesTo(objects, B));
    auto& member = objects.images[22];
    CHECK(Map(objects, member, Backing::None) == A + member.offset);
    CHECK(MovesTo(objects, B));
    Unmap(member, A + member.offset);
    CHECK_FALSE(MovesTo(objects, B));
}

TEST_CASE("The decoder images' mutexes of one memory, in image order", "[nx2_gsv]") {
    Objects objects;
    Setup(objects);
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
    auto& image = Setup(objects);
    Map(objects, image, Backing::None);
    Map(objects, image, Backing::Identity);
    CHECK_FALSE(MovesTo(objects, A));
}

TEST_CASE("A memory without outstanding maps may move", "[nx2_gsv]") {
    Objects objects;
    auto& image = Setup(objects);
    CHECK_FALSE(MovesTo(objects, B));
    // An unbound memory, and one 111 never made, are not a move either.
    objects.memories[1].bound = false;
    Map(objects, image, Backing::None);
    CHECK_FALSE(MovesTo(objects, B));
    std::scoped_lock lk{objects.mutex};
    CHECK_FALSE(objects.RebindMovesMappedImages(2, B, Size, 0, 0));
}

TEST_CASE("Maps of another memory's images don't hold this one", "[nx2_gsv]") {
    Objects objects;
    Setup(objects);
    auto& other = objects.images[9];
    other.memory = 2;
    other.size = Size / 2;
    Map(objects, other, Backing::None);
    REQUIRE(other.primary == Primary::Owned);
    CHECK_FALSE(MovesTo(objects, B));
}

// An image can leave the memory while its mutex is waited for, and its last reference with it.
TEST_CASE("Locking a memory's images starts over when they change, and outlives them",
          "[nx2_gsv]") {
    Objects objects;
    auto& image = Setup(objects);
    std::weak_ptr<std::mutex> first = image.decoder_mutex;
    std::unique_lock busy{*image.decoder_mutex};
    std::jthread binder{[&] {
        const auto held = objects.LockDecoderImagesOf(1);
        CHECK(held.mutexes.size() == 1);
        CHECK(held.mutexes[0] == objects.images[7].decoder_mutex);
        CHECK(held.images[0].owns_lock());
        CHECK(held.objects.owns_lock());
    }};
    // The binder holds the second reference from here until it starts over.
    while (first.use_count() < 2) {
        std::this_thread::yield();
    }
    const auto keep = first.lock();
    {
        std::scoped_lock lk{objects.mutex};
        image.decoder_mutex = std::make_shared<std::mutex>();
    }
    busy.unlock();
}

// The last reference to the mutex of an image that went must not go while the mutex is locked. Its
// owner here is told when that happens, and tries the lock from a thread that can't hold it.
TEST_CASE("The mutex of an image that goes while it is locked outlives its lock", "[nx2_gsv]") {
    std::mutex gone;
    std::atomic<int> released{};
    std::atomic<int> released_locked{};
    Objects objects;
    Setup(objects).decoder_mutex = std::shared_ptr<std::mutex>{
        &gone, [&](std::mutex* mutex) {
            std::thread{[&] {
                if (std::unique_lock lock{*mutex, std::try_to_lock}; !lock.owns_lock()) {
                    ++released_locked;
                }
            }}.join();
            ++released;
        }};
    // Locked after image 7's, so the binder waits here with that one already locked.
    auto& later = objects.images[9];
    later.memory = 1;
    later.decoder_mutex = std::make_shared<std::mutex>();
    const auto busy_mutex = later.decoder_mutex;
    std::unique_lock busy{*busy_mutex};
    size_t held_images{};
    std::thread binder{[&] { held_images = objects.LockDecoderImagesOf(1).images.size(); }};
    // The image's reference, this thread's and, once it has collected the mutexes, the binder's
    while (busy_mutex.use_count() < 3) {
        std::this_thread::yield();
    }
    {
        std::scoped_lock lk{objects.mutex};
        objects.images.erase(7);
    }
    busy.unlock();
    binder.join();
    CHECK(held_images == 1);
    CHECK(released == 1);
    CHECK(released_locked == 0);
}
