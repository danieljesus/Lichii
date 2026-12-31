// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The Vulkan rule for a sized storage access (ImageView::StorageView): the host texel sizes, and
// which accesses the image can be viewed in.

#include <algorithm>
#include <array>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
// Before the test device: it pulls in the platform headers, whose macros break nvdata.h.
#include "video_core/renderer_vulkan/maxwell_to_vk.h"
#include "tests/video_core/astc_recompression_override.h"
#include "tests/video_core/vulkan_test_device.h"
#include "video_core/compatible_formats.h"
#include "video_core/renderer_vulkan/vk_storage_view.h"
#include "video_core/surface.h"

namespace {

using Shader::ImageFormat;
using VideoCore::Surface::PixelFormat;
using Vulkan::HostTexelBytes;
using Vulkan::ImageViewFormat;
using Vulkan::ListableViewFormat;
using Vulkan::StorageViewAllowed;
using Vulkan::StorageViewImage;
using Vulkan::TypelessStorageFormat;
using Vulkan::TypelessStorageViewFormat;

constexpr bool WithLists = true;
constexpr bool WithoutLists = false;

} // Anonymous namespace

TEST_CASE("Host texel sizes of decoded, substituted and native compressed formats",
          "[video_core][texture_cache][storage_view]") {
    // Decoded ASTC, BCn and ETC2, and the substitutes SurfaceFormat picks.
    CHECK(HostTexelBytes(VK_FORMAT_A8B8G8R8_UNORM_PACK32) == 4);
    CHECK(HostTexelBytes(VK_FORMAT_A8B8G8R8_SRGB_PACK32) == 4);
    CHECK(HostTexelBytes(VK_FORMAT_R16G16B16A16_SFLOAT) == 8);
    CHECK(HostTexelBytes(VK_FORMAT_R8G8_UNORM) == 2);
    CHECK(HostTexelBytes(VK_FORMAT_R8_SNORM) == 1);
    // Native blocks.
    CHECK(HostTexelBytes(VK_FORMAT_ASTC_4x4_UNORM_BLOCK) == 16);
    CHECK(HostTexelBytes(VK_FORMAT_ASTC_12x12_SRGB_BLOCK) == 16);
    CHECK(HostTexelBytes(VK_FORMAT_BC1_RGBA_UNORM_BLOCK) == 8);
    CHECK(HostTexelBytes(VK_FORMAT_BC3_UNORM_BLOCK) == 16);
    CHECK(HostTexelBytes(VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK) == 8);
    CHECK(HostTexelBytes(VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK) == 16);
    CHECK(HostTexelBytes(VK_FORMAT_EAC_R11_UNORM_BLOCK) == 8);
    CHECK(HostTexelBytes(VK_FORMAT_EAC_R11G11_SNORM_BLOCK) == 16);
    CHECK(HostTexelBytes(VK_FORMAT_R4G4_UNORM_PACK8) == 1);
    // No single size.
    CHECK(HostTexelBytes(VK_FORMAT_D24_UNORM_S8_UINT) == 0);
    CHECK(HostTexelBytes(VK_FORMAT_D32_SFLOAT_S8_UINT) == 0);
}

TEST_CASE("A storage access in the image's own format is allowed",
          "[video_core][texture_cache][storage_view]") {
    // Not mutable and not listed: the image's own format still needs neither.
    const StorageViewImage image{.created_format = VK_FORMAT_R32G32_UINT, .texel_bytes = 8};
    CHECK(StorageViewAllowed(image, VK_FORMAT_R32G32_UINT, ImageFormat::R32G32_UINT, WithLists));
    CHECK(StorageViewAllowed(image, VK_FORMAT_R32G32_UINT, ImageFormat::R32G32_UINT,
                             WithoutLists));
}

TEST_CASE("With view format lists, an access of another texel size is refused even if listed",
          "[video_core][texture_cache][storage_view]") {
    // B10G11R11 without storage support is created as RGBA16F (8 bytes), with the view format list
    // of its guest class, which holds R32_UINT.
    constexpr std::array list{VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_B10G11R11_UFLOAT_PACK32,
                              VK_FORMAT_R32_UINT};
    const StorageViewImage image{.created_format = VK_FORMAT_R16G16B16A16_SFLOAT,
                                 .texel_bytes = 8,
                                 .view_formats = list};
    CHECK_FALSE(StorageViewAllowed(image, VK_FORMAT_R32_UINT, ImageFormat::R32_UINT, WithLists));
    CHECK_FALSE(
        StorageViewAllowed(image, VK_FORMAT_R32_UINT, ImageFormat::R32_UINT, WithoutLists));
}

TEST_CASE("With view format lists, a same-size access must be listed on a mutable image",
          "[video_core][texture_cache][storage_view]") {
    constexpr std::array list{VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_R32_UINT};
    const StorageViewImage mutable_image{.created_format = VK_FORMAT_A8B8G8R8_UNORM_PACK32,
                                         .texel_bytes = 4,
                                         .view_formats = list};
    CHECK(StorageViewAllowed(mutable_image, VK_FORMAT_R32_UINT, ImageFormat::R32_UINT, WithLists));
    // R32_UINT has the same size but is not in this list.
    constexpr std::array other{VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_R16G16_UNORM};
    const StorageViewImage unlisted{.created_format = VK_FORMAT_A8B8G8R8_UNORM_PACK32,
                                    .texel_bytes = 4,
                                    .view_formats = other};
    CHECK_FALSE(StorageViewAllowed(unlisted, VK_FORMAT_R32_UINT, ImageFormat::R32_UINT, WithLists));
    // Not mutable: one entry.
    constexpr std::array own{VK_FORMAT_A8B8G8R8_UNORM_PACK32};
    const StorageViewImage single{.created_format = VK_FORMAT_A8B8G8R8_UNORM_PACK32,
                                  .texel_bytes = 4,
                                  .view_formats = own};
    CHECK_FALSE(StorageViewAllowed(single, VK_FORMAT_R32_UINT, ImageFormat::R32_UINT, WithLists));
    // Without lists, both same-size accesses keep their format, as before.
    CHECK(StorageViewAllowed(unlisted, VK_FORMAT_R32_UINT, ImageFormat::R32_UINT, WithoutLists));
    CHECK(StorageViewAllowed(single, VK_FORMAT_R32_UINT, ImageFormat::R32_UINT, WithoutLists));
}

TEST_CASE("The access of the device-loss report is refused with and without lists",
          "[video_core][texture_cache][storage_view]") {
    // A 64-bit access to a 32-bit A2B10G10R10 image, even with R32G32_UINT listed.
    constexpr std::array list{VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R32G32_UINT};
    const StorageViewImage image{.created_format = VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                                 .texel_bytes = 4,
                                 .view_formats = list};
    CHECK_FALSE(
        StorageViewAllowed(image, VK_FORMAT_R32G32_UINT, ImageFormat::R32G32_UINT, WithLists));
    CHECK_FALSE(
        StorageViewAllowed(image, VK_FORMAT_R32G32_UINT, ImageFormat::R32G32_UINT, WithoutLists));
}

TEST_CASE("Depth images and images of unknown format keep the view made before",
          "[video_core][texture_cache][storage_view]") {
    // D32 has one entry and no colour aspect: a refused access could only get a colour-aspect
    // view of a depth format, which is no better.
    constexpr std::array depth_list{VK_FORMAT_D32_SFLOAT};
    const StorageViewImage depth{.created_format = VK_FORMAT_D32_SFLOAT,
                                 .texel_bytes = 4,
                                 .view_formats = depth_list,
                                 .has_color = false};
    CHECK(StorageViewAllowed(depth, VK_FORMAT_R32_UINT, ImageFormat::R32_UINT, WithLists));
    CHECK(StorageViewAllowed(depth, VK_FORMAT_R32G32_UINT, ImageFormat::R32G32_UINT, WithLists));
    const StorageViewImage unknown{};
    CHECK(StorageViewAllowed(unknown, VK_FORMAT_R32G32_UINT, ImageFormat::R32G32_UINT, WithLists));
}

TEST_CASE("A refused access's typeless view is never the view it was refused",
          "[video_core][texture_cache][storage_view]") {
    // B10G11R11 is created as RGBA16F (8 bytes) where the device lacks a feature SurfaceFormat
    // asks of it, such as storage; an R32_UINT view of it,
    // in the same guest size class, stays R32_UINT (4 bytes). An R32_UINT access is refused, and
    // the typeless view falls back to the image's own format instead of R32_UINT again.
    constexpr std::array list{VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_B10G11R11_UFLOAT_PACK32,
                              VK_FORMAT_R32_UINT};
    const StorageViewImage image{.created_format = VK_FORMAT_R16G16B16A16_SFLOAT,
                                 .texel_bytes = 8,
                                 .view_formats = list};
    for (const bool lists : {WithLists, WithoutLists}) {
        REQUIRE_FALSE(StorageViewAllowed(image, VK_FORMAT_R32_UINT, ImageFormat::R32_UINT, lists));
        CHECK(TypelessStorageViewFormat(image, VK_FORMAT_R32_UINT, lists) ==
              VK_FORMAT_R16G16B16A16_SFLOAT);
    }
    // The other direction: an R32_UINT image whose B10G11R11 view is substituted as RGBA16F keeps
    // the image's own format.
    constexpr std::array r32_list{VK_FORMAT_R32_UINT, VK_FORMAT_R16G16B16A16_SFLOAT};
    const StorageViewImage r32{.created_format = VK_FORMAT_R32_UINT,
                               .texel_bytes = 4,
                               .view_formats = r32_list};
    for (const bool lists : {WithLists, WithoutLists}) {
        CHECK(TypelessStorageViewFormat(r32, VK_FORMAT_R16G16B16A16_SFLOAT, lists) ==
              VK_FORMAT_R32_UINT);
    }
}

TEST_CASE("A typeless view keeps the view's format where the image can be viewed in it",
          "[video_core][texture_cache][storage_view]") {
    // Same size: kept without lists, and with lists where listed on a mutable image.
    constexpr std::array list{VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_R32_UINT};
    const StorageViewImage image{.created_format = VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                                 .texel_bytes = 4,
                                 .view_formats = list};
    CHECK(TypelessStorageViewFormat(image, VK_FORMAT_R32_UINT, WithLists) == VK_FORMAT_R32_UINT);
    CHECK(TypelessStorageViewFormat(image, VK_FORMAT_R32_UINT, WithoutLists) ==
          VK_FORMAT_R32_UINT);
    // Not listed: the image's own format with lists, the view's without, as before.
    CHECK(TypelessStorageViewFormat(image, VK_FORMAT_R16G16_UNORM, WithLists) ==
          VK_FORMAT_A2B10G10R10_UNORM_PACK32);
    CHECK(TypelessStorageViewFormat(image, VK_FORMAT_R16G16_UNORM, WithoutLists) ==
          VK_FORMAT_R16G16_UNORM);
    // The ASTC overrides: a huge sRGB ASTC array is created as A8B8G8R8_SRGB, with the UNORM
    // and sRGB formats listed, and a UNORM view of it is made A8B8G8R8_UNORM, of the same size.
    constexpr std::array astc_list{VK_FORMAT_A8B8G8R8_UNORM_PACK32,
                                   VK_FORMAT_A8B8G8R8_SRGB_PACK32};
    const StorageViewImage astc{.created_format = VK_FORMAT_A8B8G8R8_SRGB_PACK32,
                                .texel_bytes = 4,
                                .view_formats = astc_list};
    CHECK(TypelessStorageViewFormat(astc, VK_FORMAT_A8B8G8R8_UNORM_PACK32, WithLists) ==
          VK_FORMAT_A8B8G8R8_UNORM_PACK32);
    CHECK(TypelessStorageViewFormat(astc, VK_FORMAT_A8B8G8R8_UNORM_PACK32, WithoutLists) ==
          VK_FORMAT_A8B8G8R8_UNORM_PACK32);
    // Depth images keep the view's format, even one their single-entry list lacks: the only
    // other would put the colour aspect on a depth format. And so do images of unknown format.
    constexpr std::array depth_list{VK_FORMAT_D32_SFLOAT};
    const StorageViewImage depth{.created_format = VK_FORMAT_D32_SFLOAT,
                                 .texel_bytes = 4,
                                 .view_formats = depth_list,
                                 .has_color = false};
    CHECK(TypelessStorageViewFormat(depth, VK_FORMAT_R32_SFLOAT, WithLists) ==
          VK_FORMAT_R32_SFLOAT);
    CHECK(TypelessStorageViewFormat(StorageViewImage{}, VK_FORMAT_R32_UINT, WithLists) ==
          VK_FORMAT_R32_UINT);
}

TEST_CASE("A refused access on an sRGB view gets a storage view in the linear format",
          "[video_core][texture_cache][storage_view]") {
    // An sRGB guest image is created in its linear format and listed with the sRGB one: mutable,
    // with storage usage because the linear format supports it. Its sRGB view's typeless storage
    // view would be sRGB, which has no storage support, and inherit that usage. A refused R8_UINT
    // access (another texel size) is given the linear format instead.
    constexpr std::array list{VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_A8B8G8R8_SRGB_PACK32};
    const StorageViewImage image{
        .created_format = VK_FORMAT_A8B8G8R8_UNORM_PACK32, .texel_bytes = 4, .view_formats = list};
    const auto no_srgb = [](VkFormat format) { return Vulkan::LinearFormat(format) == format; };
    for (const bool lists : {WithLists, WithoutLists}) {
        REQUIRE_FALSE(StorageViewAllowed(image, VK_FORMAT_R8_UINT, ImageFormat::R8_UINT, lists));
        REQUIRE(TypelessStorageViewFormat(image, VK_FORMAT_A8B8G8R8_SRGB_PACK32, lists) ==
                VK_FORMAT_A8B8G8R8_SRGB_PACK32);
        CHECK(TypelessStorageFormat(image, VK_FORMAT_A8B8G8R8_SRGB_PACK32, lists, no_srgb) ==
              VK_FORMAT_A8B8G8R8_UNORM_PACK32);
        // Where the device has storage in the view's format, nothing changes.
        CHECK(TypelessStorageFormat(image, VK_FORMAT_A8B8G8R8_SRGB_PACK32, lists, [](VkFormat) {
                  return true;
              }) == VK_FORMAT_A8B8G8R8_SRGB_PACK32);
    }
}

TEST_CASE("An image created sRGB and mutable through its list gets a linear storage view",
          "[video_core][texture_cache][storage_view]") {
    // Native sRGB formats are created in sRGB, and their list (R32_UINT, the linear twin, ...)
    // makes them mutable, with storage usage because a listed format supports it. The typeless
    // storage view's format is then the image's own, sRGB, without storage support.
    constexpr std::array list{VK_FORMAT_R32_UINT, VK_FORMAT_A8B8G8R8_UNORM_PACK32,
                              VK_FORMAT_A8B8G8R8_SRGB_PACK32};
    const StorageViewImage image{
        .created_format = VK_FORMAT_A8B8G8R8_SRGB_PACK32, .texel_bytes = 4, .view_formats = list};
    const auto no_srgb = [](VkFormat format) { return Vulkan::LinearFormat(format) == format; };
    for (const bool lists : {WithLists, WithoutLists}) {
        REQUIRE(TypelessStorageViewFormat(image, VK_FORMAT_A8B8G8R8_SRGB_PACK32, lists) ==
                VK_FORMAT_A8B8G8R8_SRGB_PACK32);
        CHECK(TypelessStorageFormat(image, VK_FORMAT_A8B8G8R8_SRGB_PACK32, lists, no_srgb) ==
              VK_FORMAT_A8B8G8R8_UNORM_PACK32);
    }
}

TEST_CASE("The linear format keeps the view's channel order, and must be one the image allows",
          "[video_core][texture_cache][storage_view]") {
    const auto no_srgb = [](VkFormat format) { return Vulkan::LinearFormat(format) == format; };
    // B8G8R8A8: its linear format where listed...
    constexpr std::array bgra{VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_B8G8R8A8_SRGB,
                              VK_FORMAT_B8G8R8A8_UNORM};
    const StorageViewImage listed{
        .created_format = VK_FORMAT_A8B8G8R8_UNORM_PACK32, .texel_bytes = 4, .view_formats = bgra};
    CHECK(TypelessStorageFormat(listed, VK_FORMAT_B8G8R8A8_SRGB, WithLists, no_srgb) ==
          VK_FORMAT_B8G8R8A8_UNORM);
    // ...and with lists, the image's own format where it is not.
    constexpr std::array bgra_srgb_only{VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_B8G8R8A8_SRGB};
    const StorageViewImage unlisted{.created_format = VK_FORMAT_A8B8G8R8_UNORM_PACK32,
                                    .texel_bytes = 4,
                                    .view_formats = bgra_srgb_only};
    CHECK(TypelessStorageFormat(unlisted, VK_FORMAT_B8G8R8A8_SRGB, WithLists, no_srgb) ==
          VK_FORMAT_A8B8G8R8_UNORM_PACK32);
    // An image that is not mutable is only viewed in its own format.
    constexpr std::array single{VK_FORMAT_A8B8G8R8_SRGB_PACK32};
    const StorageViewImage fixed{
        .created_format = VK_FORMAT_A8B8G8R8_SRGB_PACK32, .texel_bytes = 4, .view_formats = single};
    CHECK(TypelessStorageFormat(fixed, VK_FORMAT_A8B8G8R8_SRGB_PACK32, WithoutLists, no_srgb) ==
          VK_FORMAT_A8B8G8R8_SRGB_PACK32);
    // Where no format the image can be viewed in supports storage, the format is kept.
    CHECK(TypelessStorageFormat(listed, VK_FORMAT_B8G8R8A8_SRGB, WithLists,
                                [](VkFormat) { return false; }) == VK_FORMAT_B8G8R8A8_SRGB);
}

TEST_CASE("Without storage in the view's or the image's format, a listed one is taken",
          "[video_core][texture_cache][storage_view]") {
    // B8G8R8A8 has no storage support on some devices, sRGB or not. The image still gets storage
    // usage where its list has a format with it.
    const auto supports = [](std::initializer_list<VkFormat> formats) {
        return [supported = std::vector<VkFormat>(formats)](VkFormat format) {
            return std::ranges::find(supported, format) != supported.end();
        };
    };
    constexpr std::array list{VK_FORMAT_R8_UNORM,      VK_FORMAT_R32_UINT,
                              VK_FORMAT_R32_SFLOAT,    VK_FORMAT_B8G8R8A8_UNORM,
                              VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_A8B8G8R8_UNORM_PACK32};
    const StorageViewImage image{
        .created_format = VK_FORMAT_B8G8R8A8_SRGB, .texel_bytes = 4, .view_formats = list};
    for (const bool lists : {WithLists, WithoutLists}) {
        const auto choose = [&](const StorageViewImage& of, std::initializer_list<VkFormat> with) {
            return TypelessStorageFormat(of, VK_FORMAT_B8G8R8A8_SRGB, lists, supports(with));
        };
        CHECK(choose(image, {VK_FORMAT_R32_UINT}) == VK_FORMAT_R32_UINT);
        // One of the same numeric type goes first, wherever it is on the list
        CHECK(choose(image, {VK_FORMAT_R32_UINT, VK_FORMAT_A8B8G8R8_UNORM_PACK32}) ==
              VK_FORMAT_A8B8G8R8_UNORM_PACK32);
        // For an integer view, that is the integer one, though the float one is listed first
        constexpr std::array mixed{VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_SINT, VK_FORMAT_R32_UINT,
                                   VK_FORMAT_A8B8G8R8_UINT_PACK32};
        const StorageViewImage integer{.created_format = VK_FORMAT_A8B8G8R8_UINT_PACK32,
                                       .texel_bytes = 4,
                                       .view_formats = mixed};
        CHECK(TypelessStorageFormat(integer, VK_FORMAT_A8B8G8R8_UINT_PACK32, lists,
                                    supports({VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_SINT,
                                              VK_FORMAT_R32_UINT})) == VK_FORMAT_R32_UINT);
        // Never one of another texel size
        CHECK(choose(image, {VK_FORMAT_R8_UNORM}) == VK_FORMAT_B8G8R8A8_SRGB);
        CHECK(choose(image, {VK_FORMAT_R8_UNORM, VK_FORMAT_R32_UINT}) == VK_FORMAT_R32_UINT);
        CHECK(choose(image, {}) == VK_FORMAT_B8G8R8A8_SRGB);
        // The earlier choices still come before the list, in their order
        CHECK(choose(image, {VK_FORMAT_R32_SFLOAT, VK_FORMAT_B8G8R8A8_SRGB,
                             VK_FORMAT_B8G8R8A8_UNORM}) == VK_FORMAT_B8G8R8A8_SRGB);
        CHECK(choose(image, {VK_FORMAT_R32_SFLOAT, VK_FORMAT_B8G8R8A8_UNORM}) ==
              VK_FORMAT_B8G8R8A8_UNORM);
        StorageViewImage linear = image;
        linear.created_format = VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        CHECK(choose(linear, {VK_FORMAT_R32_SFLOAT, VK_FORMAT_A8B8G8R8_UNORM_PACK32}) ==
              VK_FORMAT_A8B8G8R8_UNORM_PACK32);
        // An image that isn't mutable has nothing else to be viewed in
        constexpr std::array single{VK_FORMAT_R32_UINT};
        StorageViewImage fixed = image;
        fixed.view_formats = single;
        CHECK(choose(fixed, {VK_FORMAT_R32_UINT}) == VK_FORMAT_B8G8R8A8_SRGB);
        // Depth images and images of unknown format keep the view made before
        StorageViewImage depth = image;
        depth.has_color = false;
        CHECK(choose(depth, {VK_FORMAT_R32_UINT}) == VK_FORMAT_B8G8R8A8_SRGB);
        StorageViewImage unknown = image;
        unknown.created_format = VK_FORMAT_UNDEFINED;
        CHECK(choose(unknown, {VK_FORMAT_R32_UINT}) == VK_FORMAT_B8G8R8A8_SRGB);
    }
}

TEST_CASE("On a real device, sRGB views get storage views in a format with storage support",
          "[video_core][texture_cache][storage_view][vulkan]") {
    // Every sRGB colour guest format, its image created as the texture cache creates it (in sRGB
    // for the native formats, linear for decoded or transcoded ones) and listed as
    // TextureCacheRuntime lists it, on a real driver (lavapipe in CI): where the image gets storage
    // usage (mutable, with a listed format that supports storage), so does the typeless storage
    // view's format.
    VideoCore::Tests::VulkanTestDevice vk;
    const auto supports_storage = [&vk](VkFormat format) {
        return vk.device->IsFormatSupported(format, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT,
                                            Vulkan::FormatType::Optimal);
    };
    u32 checked = 0;
    u32 created_srgb = 0;
    for (u32 a = 0; a < VideoCore::Surface::MaxPixelFormat; ++a) {
        const auto format = static_cast<PixelFormat>(a);
        if (!VideoCore::Surface::IsPixelFormatSRGB(format) ||
            VideoCore::Surface::GetFormatType(format) !=
                VideoCore::Surface::SurfaceType::ColorTexture) {
            continue;
        }
        const VkFormat created = Vulkan::MaxwellToVK::SurfaceFormat(
                                     *vk.device, Vulkan::FormatType::Optimal, false, format)
                                     .format;
        const VkFormat view = Vulkan::MaxwellToVK::SurfaceFormat(
                                  *vk.device, Vulkan::FormatType::Optimal, true, format)
                                  .format;
        // The list TextureCacheRuntime makes: every compatible view's host format of the same
        // size, then the image's own format.
        std::vector<VkFormat> list;
        const auto add = [&](VkFormat listed) {
            if (ListableViewFormat(created, listed) &&
                std::ranges::find(list, listed) == list.end()) {
                list.push_back(listed);
            }
        };
        for (u32 b = 0; b < VideoCore::Surface::MaxPixelFormat; ++b) {
            const auto view_format = static_cast<PixelFormat>(b);
            if (VideoCore::Surface::IsViewCompatible(format, view_format, false, true)) {
                add(Vulkan::MaxwellToVK::SurfaceFormat(*vk.device, Vulkan::FormatType::Optimal,
                                                       true, view_format)
                        .format);
            }
        }
        add(created);
        if (list.size() <= 1 || std::ranges::none_of(list, supports_storage)) {
            continue; // No storage usage: no storage view to make.
        }
        const StorageViewImage image{.created_format = created,
                                     .texel_bytes = HostTexelBytes(created),
                                     .view_formats = list};
        INFO("format " << a << ": created VkFormat " << static_cast<u32>(created) << ", view "
                       << static_cast<u32>(view));
        for (const bool lists : {WithLists, WithoutLists}) {
            const VkFormat chosen = TypelessStorageFormat(image, view, lists, supports_storage);
            // Where the image can be viewed in a format with storage support (its own is on the
            // list too), the storage view is made in one.
            const bool any = std::ranges::any_of(list, [&](VkFormat listed) {
                return supports_storage(listed) &&
                       TypelessStorageViewFormat(image, listed, lists) == listed;
            });
            if (any) {
                CHECK(supports_storage(chosen));
            }
        }
        ++checked;
        created_srgb += created == view ? 1 : 0;
    }
    if (checked == 0) {
        SKIP("This device has no sRGB colour format with storage usage");
    }
    INFO("checked " << checked << " formats, " << created_srgb << " of them created in sRGB");
    SUCCEED();
}

TEST_CASE("A typeless read is viewed in its declared format only where the image allows it",
          "[video_core][texture_cache][storage_view]") {
    using Vulkan::TypelessReadViewAllowed;
    // A read declared as R32_UINT of a B10G11R11 image created as RGBA16F, and a read declared as
    // B10G11R11 (whose host format is RGBA16F) of an R32_UINT image: both take the typeless
    // storage view instead.
    constexpr std::array rgba16f_list{VK_FORMAT_R16G16B16A16_SFLOAT,
                                      VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_R32_UINT};
    const StorageViewImage rgba16f{.created_format = VK_FORMAT_R16G16B16A16_SFLOAT,
                                   .texel_bytes = 8,
                                   .view_formats = rgba16f_list};
    constexpr std::array r32_list{VK_FORMAT_R32_UINT, VK_FORMAT_R16G16B16A16_SFLOAT};
    const StorageViewImage r32{.created_format = VK_FORMAT_R32_UINT,
                               .texel_bytes = 4,
                               .view_formats = r32_list};
    for (const bool lists : {WithLists, WithoutLists}) {
        CHECK_FALSE(TypelessReadViewAllowed(rgba16f, VK_FORMAT_R32_UINT, lists));
        CHECK_FALSE(TypelessReadViewAllowed(r32, VK_FORMAT_R16G16B16A16_SFLOAT, lists));
    }
    // The null image view, used without nullDescriptor: an A8B8G8R8_UNORM image with no view
    // format list, so with lists an R8G8B8A8_UNORM read of it is refused, and without lists kept.
    const StorageViewImage null_image{.created_format = VK_FORMAT_A8B8G8R8_UNORM_PACK32,
                                      .texel_bytes = 4};
    CHECK_FALSE(TypelessReadViewAllowed(null_image, VK_FORMAT_R8G8B8A8_UNORM, WithLists));
    CHECK(TypelessReadViewAllowed(null_image, VK_FORMAT_R8G8B8A8_UNORM, WithoutLists));
    CHECK(TypelessReadViewAllowed(null_image, VK_FORMAT_A8B8G8R8_UNORM_PACK32, WithLists));
    // A same-size read listed on a mutable image is viewed in its own format.
    constexpr std::array rgba8_list{VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_R8G8B8A8_UNORM,
                                    VK_FORMAT_R32_UINT};
    const StorageViewImage rgba8{.created_format = VK_FORMAT_A8B8G8R8_UNORM_PACK32,
                                 .texel_bytes = 4,
                                 .view_formats = rgba8_list};
    CHECK(TypelessReadViewAllowed(rgba8, VK_FORMAT_R8G8B8A8_UNORM, WithLists));
    CHECK(TypelessReadViewAllowed(rgba8, VK_FORMAT_R32_UINT, WithLists));
}

TEST_CASE("View format lists leave out formats of another texel size",
          "[video_core][texture_cache][storage_view][cross_size_views]") {
    // B10G11R11 substituted with RGBA16F: listed for an R32_UINT or A8B8G8R8 image of its class
    // it would be 8 bytes on a 4-byte image, and the B10G11R11 image's list would hold the
    // class's 4-byte formats on an 8-byte image.
    CHECK_FALSE(ListableViewFormat(VK_FORMAT_R32_UINT, VK_FORMAT_R16G16B16A16_SFLOAT));
    CHECK_FALSE(
        ListableViewFormat(VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT));
    CHECK_FALSE(ListableViewFormat(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_UINT));
    // Same size, its own format, and formats of no known size are listed as before.
    CHECK(ListableViewFormat(VK_FORMAT_R32_UINT, VK_FORMAT_B10G11R11_UFLOAT_PACK32));
    CHECK(ListableViewFormat(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT));
    CHECK(ListableViewFormat(VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32G32_UINT));
    CHECK(ListableViewFormat(VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_R32_UINT));
}

TEST_CASE("Views are made in the image's format where their host format has another texel size",
          "[video_core][texture_cache][storage_view][cross_size_views]") {
    // Both directions of a substituted B10G11R11.
    const StorageViewImage rgba16f{.created_format = VK_FORMAT_R16G16B16A16_SFLOAT,
                                   .texel_bytes = 8};
    CHECK(ImageViewFormat(rgba16f, VK_FORMAT_R32_UINT) == VK_FORMAT_R16G16B16A16_SFLOAT);
    CHECK(ImageViewFormat(rgba16f, VK_FORMAT_A8B8G8R8_UNORM_PACK32) ==
          VK_FORMAT_R16G16B16A16_SFLOAT);
    const StorageViewImage r32{.created_format = VK_FORMAT_R32_UINT, .texel_bytes = 4};
    CHECK(ImageViewFormat(r32, VK_FORMAT_R16G16B16A16_SFLOAT) == VK_FORMAT_R32_UINT);
    // Same size keeps the view's format.
    CHECK(ImageViewFormat(r32, VK_FORMAT_A8B8G8R8_SRGB_PACK32) == VK_FORMAT_A8B8G8R8_SRGB_PACK32);
    CHECK(ImageViewFormat(rgba16f, VK_FORMAT_R32G32_UINT) == VK_FORMAT_R32G32_UINT);
    // Depth images, images of unknown format and views of unknown size keep it too.
    const StorageViewImage depth{.created_format = VK_FORMAT_D32_SFLOAT,
                                 .texel_bytes = 4,
                                 .has_color = false};
    CHECK(ImageViewFormat(depth, VK_FORMAT_R16G16B16A16_SFLOAT) == VK_FORMAT_R16G16B16A16_SFLOAT);
    CHECK(ImageViewFormat(StorageViewImage{}, VK_FORMAT_R32_UINT) == VK_FORMAT_R32_UINT);
    CHECK(ImageViewFormat(r32, VK_FORMAT_D24_UNORM_S8_UINT) == VK_FORMAT_D24_UNORM_S8_UINT);
}

TEST_CASE("On a device that substitutes no size, view lists and view formats are unchanged",
          "[video_core][texture_cache][storage_view][cross_size_views][vulkan]") {
    // Every guest format's list and views, as TextureCacheRuntime and ImageView make them, on a
    // real driver (lavapipe in CI): neither rule drops or changes anything there.
    VideoCore::Tests::VulkanTestDevice vk;
    // Calls `pair` with the host formats of every image and view of compatible guest formats.
    const auto for_each_pair = [&vk](auto&& pair) {
        for (const auto recompression :
             {Settings::AstcRecompression::Uncompressed, Settings::AstcRecompression::Bc3}) {
            Settings::SetAstcRecompressionOverride(recompression);
            for (u32 a = 0; a < VideoCore::Surface::MaxPixelFormat; ++a) {
                const auto image_format = static_cast<PixelFormat>(a);
                const VkFormat created =
                    Vulkan::MaxwellToVK::SurfaceFormat(*vk.device, Vulkan::FormatType::Optimal,
                                                       false, image_format)
                        .format;
                for (u32 b = 0; b < VideoCore::Surface::MaxPixelFormat; ++b) {
                    const auto view_format = static_cast<PixelFormat>(b);
                    if (!VideoCore::Surface::IsViewCompatible(image_format, view_format, false,
                                                              true)) {
                        continue;
                    }
                    const VkFormat view =
                        Vulkan::MaxwellToVK::SurfaceFormat(*vk.device, Vulkan::FormatType::Optimal,
                                                           true, view_format)
                            .format;
                    pair(a, created, b, view);
                }
            }
        }
        Settings::SetAstcRecompressionOverride(std::nullopt);
    };
    // The precondition: a device that lacks a feature SurfaceFormat asks of a format creates it
    // in a substitute of another texel size (B10G11R11 as RGBA16F, say), and then the rules do
    // change the pairs it touches, as the tests above check.
    u32 substituted_pairs = 0;
    for_each_pair([&](u32, VkFormat created, u32, VkFormat view) {
        const u32 image_bytes = HostTexelBytes(created);
        const u32 view_bytes = HostTexelBytes(view);
        if (image_bytes != 0 && view_bytes != 0 && image_bytes != view_bytes) {
            ++substituted_pairs;
        }
    });
    if (substituted_pairs != 0) {
        SKIP("This device creates " << substituted_pairs
                                    << " compatible image and view formats at different texel "
                                       "sizes");
    }
    for_each_pair([](u32 a, VkFormat created, u32 b, VkFormat view) {
        const StorageViewImage image{.created_format = created,
                                     .texel_bytes = HostTexelBytes(created)};
        INFO("image " << a << " (VkFormat " << static_cast<u32>(created) << "), view " << b
                      << " (VkFormat " << static_cast<u32>(view) << ")");
        CHECK(ListableViewFormat(created, view));
        CHECK(ImageViewFormat(image, view) == view);
    });
}

TEST_CASE("Every host format SurfaceFormat creates an image in has a texel size",
          "[video_core][texture_cache][storage_view][vulkan]") {
    // The created format as Image's constructor takes it, on a real driver (lavapipe in CI),
    // before any ASTC override: decoded and substituted formats included. Only the packed
    // depth-stencil formats may have no size.
    VideoCore::Tests::VulkanTestDevice vk;
    const VideoCore::Tests::AstcRecompressionOverride recompression{
        Settings::AstcRecompression::Uncompressed};
    for (u32 index = 0; index < VideoCore::Surface::MaxPixelFormat; ++index) {
        const auto pixel_format = static_cast<PixelFormat>(index);
        const VkFormat created =
            Vulkan::MaxwellToVK::SurfaceFormat(*vk.device, Vulkan::FormatType::Optimal, false,
                                               pixel_format)
                .format;
        INFO("pixel format " << index << ", VkFormat " << static_cast<u32>(created));
        if (created == VK_FORMAT_D24_UNORM_S8_UINT || created == VK_FORMAT_D32_SFLOAT_S8_UINT ||
            created == VK_FORMAT_D16_UNORM_S8_UINT) {
            continue;
        }
        CHECK(HostTexelBytes(created) != 0);
        if (VideoCore::Surface::IsPixelFormatASTC(pixel_format) &&
            !vk.device->IsOptimalAstcSupported()) {
            // Decoded to RGBA8.
            CHECK(HostTexelBytes(created) == 4);
        }
    }
}
