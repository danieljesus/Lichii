// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A sized storage access (SULD.D/SUST.D) is refused when its texel size differs from the image's
// host texel (the VkFormat the image was created with, which the Vulkan side sizes), with or
// without view format lists; with a list, a same-size access must also be listed
// (StorageViewAllowed, vk_storage_view.h). Guest formats stand in for host formats of the same
// size below.

#include <catch2/catch_test_macros.hpp>

#include "video_core/surface.h"
#include "video_core/texture_cache/storage_view_format.h"

namespace {

using Shader::ImageFormat;
using VideoCommon::StorageAccessSizeMatches;
using VideoCore::Surface::BytesPerBlock;
using VideoCore::Surface::PixelFormat;

bool Matches(PixelFormat host, ImageFormat access) {
    return StorageAccessSizeMatches(BytesPerBlock(host), access);
}

} // Anonymous namespace

TEST_CASE("Without view format lists, a storage access of another texel size is refused",
          "[video_core][texture_cache][storage_view]") {
    CHECK_FALSE(Matches(PixelFormat::A2B10G10R10_UNORM, ImageFormat::R32G32_UINT));
    CHECK_FALSE(Matches(PixelFormat::A8B8G8R8_UNORM, ImageFormat::R32G32B32A32_UINT));
    CHECK_FALSE(Matches(PixelFormat::A8B8G8R8_UNORM, ImageFormat::R8_UINT));
    CHECK_FALSE(Matches(PixelFormat::R32G32B32A32_FLOAT, ImageFormat::R32_UINT));
    CHECK_FALSE(Matches(PixelFormat::R16_FLOAT, ImageFormat::R32_UINT));
    // An RGBA8-decoded ASTC host (4 bytes) and a BC1 one (8-byte blocks).
    CHECK_FALSE(StorageAccessSizeMatches(4, ImageFormat::R32G32_UINT));
    CHECK_FALSE(StorageAccessSizeMatches(8, ImageFormat::R32_UINT));
}

TEST_CASE("Without view format lists, a same-size storage access keeps its format",
          "[video_core][texture_cache][storage_view]") {
    CHECK(Matches(PixelFormat::A8B8G8R8_UNORM, ImageFormat::R32_UINT));
    CHECK(Matches(PixelFormat::B8G8R8A8_UNORM, ImageFormat::R32_UINT));
    CHECK(Matches(PixelFormat::A8B8G8R8_SRGB, ImageFormat::R32_UINT));
    CHECK(Matches(PixelFormat::A2B10G10R10_UNORM, ImageFormat::R32_UINT));
    CHECK(Matches(PixelFormat::R16G16_UNORM, ImageFormat::R32_UINT));
    CHECK(Matches(PixelFormat::R16G16_FLOAT, ImageFormat::R32_UINT));
    CHECK(Matches(PixelFormat::B10G11R11_FLOAT, ImageFormat::R32_UINT));
    CHECK(Matches(PixelFormat::R32_FLOAT, ImageFormat::R32_UINT));
    CHECK(Matches(PixelFormat::R16G16B16A16_FLOAT, ImageFormat::R32G32_UINT));
    CHECK(Matches(PixelFormat::R32G32B32A32_FLOAT, ImageFormat::R32G32B32A32_UINT));
    CHECK(Matches(PixelFormat::R16_FLOAT, ImageFormat::R16_UINT));
    CHECK(Matches(PixelFormat::R8G8_UNORM, ImageFormat::R16_UINT));
    CHECK(Matches(PixelFormat::R8_UNORM, ImageFormat::R8_UINT));
    CHECK(Matches(PixelFormat::R8_UNORM, ImageFormat::R8_SINT));
    // Same size, as today, though not a view the API allows: kept, not refused, without lists.
    CHECK(Matches(PixelFormat::D32_FLOAT, ImageFormat::R32_UINT));
    CHECK(StorageAccessSizeMatches(4, ImageFormat::R32_UINT));
    CHECK(StorageAccessSizeMatches(8, ImageFormat::R32G32_UINT));
    // The image's own format.
    CHECK(Matches(PixelFormat::R32_UINT, ImageFormat::R32_UINT));
    CHECK(Matches(PixelFormat::R32G32_UINT, ImageFormat::R32G32_UINT));
    CHECK(Matches(PixelFormat::R32G32B32A32_UINT, ImageFormat::R32G32B32A32_UINT));
}

TEST_CASE("Without view format lists, the sizes of a decoded or substituted host decide",
          "[video_core][texture_cache][storage_view]") {
    // ASTC decoded to RGBA8 on the host (4-byte texels): a 32-bit access keeps its format, a
    // 128-bit one (the guest block's size) is refused.
    CHECK(StorageAccessSizeMatches(4, ImageFormat::R32_UINT));
    CHECK_FALSE(StorageAccessSizeMatches(4, ImageFormat::R32G32B32A32_UINT));
    // B10G11R11 substituted by RGBA16F where it has no storage support (8-byte texels).
    CHECK(StorageAccessSizeMatches(8, ImageFormat::R32G32_UINT));
    CHECK_FALSE(StorageAccessSizeMatches(8, ImageFormat::R32_UINT));
    CHECK(StorageAccessSizeMatches(8, ImageFormat::R64_UINT));
    CHECK_FALSE(StorageAccessSizeMatches(16, ImageFormat::R64_UINT));
}

TEST_CASE("A typeless storage access is always allowed, and any to an image of unknown size",
          "[video_core][texture_cache][storage_view]") {
    CHECK(StorageAccessSizeMatches(4, ImageFormat::Typeless));
    CHECK(StorageAccessSizeMatches(0, ImageFormat::Typeless));
    CHECK(StorageAccessSizeMatches(0, ImageFormat::R32_UINT));
    CHECK(StorageAccessSizeMatches(0, ImageFormat::R32G32B32A32_UINT));
}
