// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <span>

#include "common/common_types.h"
#include "shader_recompiler/shader_info.h"
#include "video_core/texture_cache/storage_view_format.h"
#include "video_core/vulkan_common/vulkan.h"

namespace Vulkan {

/// The size of a texel (or block) of a host format an image can be created with, or 0 for the
/// packed depth-stencil formats, which have no single size, and for any format not listed: a
/// storage access is then never refused for its size (StorageAccessSizeMatches).
[[nodiscard]] constexpr u32 HostTexelBytes(VkFormat format) {
    // Every ASTC block is 128 bits; the core ASTC formats are one contiguous range.
    if (format >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && format <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) {
        return 16;
    }
    switch (format) {
    case VK_FORMAT_R4G4_UNORM_PACK8:
        return 1;
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R8_SNORM:
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R8_SINT:
    case VK_FORMAT_R8_SRGB:
    case VK_FORMAT_S8_UINT:
        return 1;
    case VK_FORMAT_R8G8_UNORM:
    case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_D16_UNORM:
    case VK_FORMAT_R5G6B5_UNORM_PACK16:
    case VK_FORMAT_B5G6R5_UNORM_PACK16:
    case VK_FORMAT_R5G5B5A1_UNORM_PACK16:
    case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16:
    case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
    case VK_FORMAT_B4G4R4A4_UNORM_PACK16:
    case VK_FORMAT_A4R4G4B4_UNORM_PACK16:
    case VK_FORMAT_A4B4G4R4_UNORM_PACK16:
        return 2;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_SNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_UINT_PACK32:
    case VK_FORMAT_A8B8G8R8_SINT_PACK32:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_R16G16_UNORM:
    case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32_SFLOAT:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:
    case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_X8_D24_UNORM_PACK32:
        return 4;
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32_SFLOAT:
    case VK_FORMAT_R64_UINT:
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
    case VK_FORMAT_BC4_UNORM_BLOCK:
    case VK_FORMAT_BC4_SNORM_BLOCK:
    case VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK:
    case VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK:
    case VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK:
    case VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK:
    case VK_FORMAT_EAC_R11_UNORM_BLOCK:
    case VK_FORMAT_EAC_R11_SNORM_BLOCK:
        return 8;
    case VK_FORMAT_R32G32B32_SFLOAT:
        return 12;
    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_R32G32B32A32_SFLOAT:
    case VK_FORMAT_BC2_UNORM_BLOCK:
    case VK_FORMAT_BC2_SRGB_BLOCK:
    case VK_FORMAT_BC3_UNORM_BLOCK:
    case VK_FORMAT_BC3_SRGB_BLOCK:
    case VK_FORMAT_BC5_UNORM_BLOCK:
    case VK_FORMAT_BC5_SNORM_BLOCK:
    case VK_FORMAT_BC6H_UFLOAT_BLOCK:
    case VK_FORMAT_BC6H_SFLOAT_BLOCK:
    case VK_FORMAT_BC7_UNORM_BLOCK:
    case VK_FORMAT_BC7_SRGB_BLOCK:
    case VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK:
    case VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK:
    case VK_FORMAT_EAC_R11G11_UNORM_BLOCK:
    case VK_FORMAT_EAC_R11G11_SNORM_BLOCK:
        return 16;
    default:
        return 0;
    }
}

/// Whether `view_format` may be in the view format list of an image created as `created_format`:
/// unless the two have different texel sizes (where both are known). A guest format's view class
/// holds formats of one size, but the host can substitute a format of another size for some
/// (B10G11R11 becomes RGBA16F where the device lacks a feature SurfaceFormat asks of it), and a
/// listed format must be one the image can be viewed in.
[[nodiscard]] constexpr bool ListableViewFormat(VkFormat created_format, VkFormat view_format) {
    const u32 created_bytes = HostTexelBytes(created_format);
    const u32 view_bytes = HostTexelBytes(view_format);
    return created_bytes == 0 || view_bytes == 0 || created_bytes == view_bytes;
}

/// What ImageView::StorageView knows of the image behind a view.
struct StorageViewImage {
    /// The format the image was created with (its host format, after any ASTC override), or
    /// VK_FORMAT_UNDEFINED where the view does not know it.
    VkFormat created_format{};
    /// HostTexelBytes(created_format).
    u32 texel_bytes{};
    /// The formats the image was created mutable for: more than one makes it mutable, and with
    /// VK_KHR_image_format_list they are its view format list.
    std::span<const VkFormat> view_formats;
    /// Whether the image has a colour aspect. A depth or stencil image has none, so the only view
    /// a refused access could get, a colour-aspect one, is no better.
    bool has_color{true};
};

/// Whether a sized storage access (`access`, whose VkFormat is `requested`) may view `image` in
/// that format. Refused where the view would be one Vulkan forbids:
/// - a texel of another size than the image's (when that size is known);
/// - with VK_KHR_image_format_list (`format_lists`), a format other than the image's own that is
///   not in its view format list, or any other format of an image that is not mutable.
/// Without format lists a same-size format is allowed: it is what has always been done. The
/// image's own format, an image whose format is not known, and an image without a colour aspect
/// are always allowed, which keeps the view made before.
[[nodiscard]] constexpr bool StorageViewAllowed(const StorageViewImage& image, VkFormat requested,
                                                Shader::ImageFormat access, bool format_lists) {
    if (!image.has_color || image.created_format == VK_FORMAT_UNDEFINED ||
        requested == image.created_format) {
        return true;
    }
    if (!VideoCommon::StorageAccessSizeMatches(image.texel_bytes, access)) {
        return false;
    }
    if (!format_lists) {
        return true;
    }
    return image.view_formats.size() > 1 &&
           std::ranges::find(image.view_formats, requested) != image.view_formats.end();
}

/// The format a typeless storage access, or a refused sized one, views `image` in: `view_format`
/// (the view's own host format, with the image's ASTC overrides) where the image can be viewed in
/// it, otherwise the image's own format. A view's guest format is in its image's size class, but
/// the host can substitute a format of another size for one of the two (B10G11R11 becomes
/// RGBA16F where the device lacks a feature SurfaceFormat asks of it, while R32_UINT stays), and
/// a view in a format of another size, or one the image's view format list lacks, is one Vulkan
/// forbids: for a refused access, the very view it was refused.
[[nodiscard]] constexpr VkFormat TypelessStorageViewFormat(const StorageViewImage& image,
                                                           VkFormat view_format,
                                                           bool format_lists) {
    if (!image.has_color || image.created_format == VK_FORMAT_UNDEFINED ||
        view_format == image.created_format) {
        return view_format;
    }
    const u32 view_bytes = HostTexelBytes(view_format);
    if (view_bytes != 0 && image.texel_bytes != 0 && view_bytes != image.texel_bytes) {
        return image.created_format;
    }
    if (format_lists &&
        (image.view_formats.size() <= 1 ||
         std::ranges::find(image.view_formats, view_format) == image.view_formats.end())) {
        return image.created_format;
    }
    return view_format;
}

/// The linear format of an uncompressed sRGB format (the same texels without the sRGB
/// conversion), or `format` itself. Storage images have no sRGB formats on most devices.
[[nodiscard]] constexpr VkFormat LinearFormat(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R8_SRGB:
        return VK_FORMAT_R8_UNORM;
    case VK_FORMAT_R8G8_SRGB:
        return VK_FORMAT_R8G8_UNORM;
    case VK_FORMAT_R8G8B8_SRGB:
        return VK_FORMAT_R8G8B8_UNORM;
    case VK_FORMAT_B8G8R8_SRGB:
        return VK_FORMAT_B8G8R8_UNORM;
    case VK_FORMAT_R8G8B8A8_SRGB:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_SRGB:
        return VK_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
        return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
    default:
        return format;
    }
}

/// The numeric type a shader accesses a host format an image can be created with as.
enum class HostNumericType { Float, Uint, Sint };

[[nodiscard]] constexpr HostNumericType NumericType(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_A8B8G8R8_UINT_PACK32:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32B32A32_UINT:
        return HostNumericType::Uint;
    case VK_FORMAT_R8_SINT:
    case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_A8B8G8R8_SINT_PACK32:
    case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32B32A32_SINT:
        return HostNumericType::Sint;
    default:
        return HostNumericType::Float;
    }
}

/// The format a typeless storage access, or a refused sized one, gets its storage view of `image`
/// in: TypelessStorageViewFormat's, where the device supports storage images in it
/// (`supports_storage`). Otherwise the first the image can be viewed in that does: its linear
/// format (on a mutable image), then the image's own format, then on a mutable image one of its
/// view format list, of the same numeric type where there is one. A mutable image has storage usage
/// where any listed format supports it, and a view inherits that usage, so a view in a format
/// without storage support (an sRGB view of an image created linear) is one Vulkan forbids. In a
/// listed format of the same numeric type but another layout, the access takes the texel's bits in
/// that layout: the wrong channels or values. One of another numeric type gives it undefined
/// values. With none, TypelessStorageViewFormat's format is kept, as before.
template <typename SupportsStorage>
[[nodiscard]] constexpr VkFormat TypelessStorageFormat(const StorageViewImage& image,
                                                       VkFormat view_format, bool format_lists,
                                                       SupportsStorage&& supports_storage) {
    const VkFormat format = TypelessStorageViewFormat(image, view_format, format_lists);
    if (supports_storage(format)) {
        return format;
    }
    const VkFormat linear = LinearFormat(format);
    if (linear != format && image.view_formats.size() > 1 &&
        TypelessStorageViewFormat(image, linear, format_lists) == linear &&
        supports_storage(linear)) {
        return linear;
    }
    if (image.created_format != VK_FORMAT_UNDEFINED && image.created_format != format &&
        supports_storage(image.created_format)) {
        return image.created_format;
    }
    if (image.has_color && image.created_format != VK_FORMAT_UNDEFINED &&
        image.view_formats.size() > 1) {
        VkFormat other_type = VK_FORMAT_UNDEFINED;
        for (const VkFormat listed : image.view_formats) {
            if (TypelessStorageViewFormat(image, listed, format_lists) != listed ||
                !supports_storage(listed)) {
                continue;
            }
            if (NumericType(listed) == NumericType(format)) {
                return listed;
            }
            if (other_type == VK_FORMAT_UNDEFINED) {
                other_type = listed;
            }
        }
        if (other_type != VK_FORMAT_UNDEFINED) {
            return other_type;
        }
    }
    return format;
}

/// The format the views of `image` are made in, for a view whose host format is `view_format`:
/// that format, unless it has another texel size than the image's created format (both known, on
/// a colour image), which Vulkan forbids for any view of the image; then the created format. The
/// view then reads the image's texels in the image's own format, not as the guest view would.
[[nodiscard]] constexpr VkFormat ImageViewFormat(const StorageViewImage& image,
                                                 VkFormat view_format) {
    if (!image.has_color || image.texel_bytes == 0) {
        return view_format;
    }
    const u32 view_bytes = HostTexelBytes(view_format);
    return view_bytes == 0 || view_bytes == image.texel_bytes ? view_format : image.created_format;
}

/// Whether a typeless read may view `image` in `read_format`, the host format of the format the
/// read was declared with (ImageView::TypelessReadView): only where TypelessStorageViewFormat
/// keeps it. Otherwise the read takes the typeless storage view.
[[nodiscard]] constexpr bool TypelessReadViewAllowed(const StorageViewImage& image,
                                                     VkFormat read_format, bool format_lists) {
    return TypelessStorageViewFormat(image, read_format, format_lists) == read_format;
}

} // namespace Vulkan
