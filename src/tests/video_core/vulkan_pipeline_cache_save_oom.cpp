// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstddef>
#include <memory>
#include <new>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/pipeline_cache_data.h"

// #2725's cases, on the reader that replaced the one it guarded (ReadPipelineCacheData).

TEST_CASE("Pipeline cache save handles a failed host allocation", "[video_core][vk_cache_data]") {
    unsigned reads = 0;
    const auto read = [&](size_t* read_size, void* data) {
        REQUIRE(data == nullptr);
        ++reads;
        *read_size = 64;
        return VK_SUCCESS;
    };
    const auto no_memory = [](size_t) -> std::unique_ptr<char[]> { throw std::bad_alloc{}; };

    const auto data = Vulkan::ReadPipelineCacheData(read, [] {}, no_memory);
    REQUIRE(data.result == VK_ERROR_OUT_OF_HOST_MEMORY);
    REQUIRE_FALSE(static_cast<bool>(data.bytes));
    REQUIRE(data.size == 64);
    REQUIRE_FALSE(data.Usable());
    REQUIRE(reads == 1);
}

TEST_CASE("Pipeline cache save queries the size then reads the bytes",
          "[video_core][vk_cache_data]") {
    unsigned reads = 0;
    const auto read = [&](size_t* read_size, void* data) {
        if (++reads == 1) {
            REQUIRE(data == nullptr);
            *read_size = 64;
        } else {
            REQUIRE(*read_size == 64);
            REQUIRE(data != nullptr);
            static_cast<char*>(data)[0] = 'V';
        }
        return VK_SUCCESS;
    };

    const auto data = Vulkan::ReadPipelineCacheData(read, [] {});
    REQUIRE(data.result == VK_SUCCESS);
    REQUIRE(reads == 2);
    REQUIRE(data.size == 64);
    REQUIRE(data.Whole());
    REQUIRE(data.bytes[0] == 'V');
}
