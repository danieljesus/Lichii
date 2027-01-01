// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2024 Torzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <string_view>
#include <vulkan/vulkan_core.h>
#include "common/assert.h"
#include "common/common_types.h"
#include "common/logging.h"
#include "video_core/vulkan_common/vk_enum_string_helper.h"

#include "video_core/host_shaders/present_area_frag_spv.h"
#include "video_core/host_shaders/present_bicubic_frag_spv.h"
#include "video_core/host_shaders/present_gaussian_frag_spv.h"
#include "video_core/host_shaders/present_lanczos_frag_spv.h"
#include "video_core/host_shaders/present_spline1_frag_spv.h"
#include "video_core/host_shaders/present_mitchell_frag_spv.h"
#include "video_core/host_shaders/present_bspline_frag_spv.h"
#include "video_core/host_shaders/present_zero_tangent_frag_spv.h"
#include "video_core/host_shaders/present_mmpx_frag_spv.h"
#include "video_core/host_shaders/vulkan_present_frag_spv.h"
#include "video_core/host_shaders/vulkan_present_bilinear_frag_spv.h"
#include "video_core/host_shaders/vulkan_present_reduce_frag_spv.h"
#include "video_core/host_shaders/vulkan_present_scaleforce_fp16_frag_spv.h"
#include "video_core/host_shaders/vulkan_present_scaleforce_fp32_frag_spv.h"
#include "video_core/renderer_vulkan/present/filters.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

std::unique_ptr<WindowAdaptPass> MakeNearestNeighbor(const Device& device, VkFormat frame_format) {
    return std::make_unique<WindowAdaptPass>(device, frame_format, CreateNearestNeighborSampler(device),
        BuildShader(device, VULKAN_PRESENT_FRAG_SPV));
}

std::unique_ptr<WindowAdaptPass> MakeBilinear(const Device& device, VkFormat frame_format) {
    return std::make_unique<WindowAdaptPass>(device, frame_format, CreateBilinearSampler(device),
        BuildShader(device, VULKAN_PRESENT_BILINEAR_FRAG_SPV));
}

std::unique_ptr<WindowAdaptPass> MakeFsr(const Device& device, VkFormat frame_format) {
    return std::make_unique<WindowAdaptPass>(device, frame_format, CreateBilinearSampler(device),
        BuildShader(device, VULKAN_PRESENT_FRAG_SPV), BuildShader(device, VULKAN_PRESENT_REDUCE_FRAG_SPV));
}

std::unique_ptr<WindowAdaptPass> MakeSpline1(const Device& device, VkFormat frame_format) {
    return std::make_unique<WindowAdaptPass>(device, frame_format, CreateBilinearSampler(device),
        BuildShader(device, PRESENT_SPLINE1_FRAG_SPV));
}

std::unique_ptr<WindowAdaptPass> MakeBicubic(const Device& device, VkFormat frame_format, VkCubicFilterWeightsQCOM qcom_weights) {
    // No need for handrolled shader -- if the VK impl can do it for us ;)
    // Catmull-Rom is default bicubic for all implementations...
    if (device.IsExtFilterCubicSupported() && (device.IsQcomFilterCubicWeightsSupported() || qcom_weights == VK_CUBIC_FILTER_WEIGHTS_CATMULL_ROM_QCOM)) {
        return std::make_unique<WindowAdaptPass>(device, frame_format, CreateCubicSampler(device,
            qcom_weights), BuildShader(device, VULKAN_PRESENT_FRAG_SPV));
    } else {
        return std::make_unique<WindowAdaptPass>(device, frame_format, CreateBilinearSampler(device), [&](){
            switch (qcom_weights) {
            case VK_CUBIC_FILTER_WEIGHTS_CATMULL_ROM_QCOM:
                return BuildShader(device, PRESENT_BICUBIC_FRAG_SPV);
            case VK_CUBIC_FILTER_WEIGHTS_ZERO_TANGENT_CARDINAL_QCOM:
                return BuildShader(device, PRESENT_ZERO_TANGENT_FRAG_SPV);
            case VK_CUBIC_FILTER_WEIGHTS_B_SPLINE_QCOM:
                return BuildShader(device, PRESENT_BSPLINE_FRAG_SPV);
            case VK_CUBIC_FILTER_WEIGHTS_MITCHELL_NETRAVALI_QCOM:
                return BuildShader(device, PRESENT_MITCHELL_FRAG_SPV);
            default:
                UNREACHABLE();
            }
        }());
    }
}

std::unique_ptr<WindowAdaptPass> MakeGaussian(const Device& device, VkFormat frame_format) {
    return std::make_unique<WindowAdaptPass>(device, frame_format, CreateBilinearSampler(device),
        BuildShader(device, PRESENT_GAUSSIAN_FRAG_SPV));
}

std::unique_ptr<WindowAdaptPass> MakeLanczos(const Device& device, VkFormat frame_format) {
    return std::make_unique<WindowAdaptPass>(device, frame_format, CreateBilinearSampler(device),
        BuildShader(device, PRESENT_LANCZOS_FRAG_SPV));
}

std::unique_ptr<WindowAdaptPass> MakeScaleForce(const Device& device, VkFormat frame_format) {
    auto const select_fn = [&]() {
        return device.IsFloat16Supported()
            ? BuildShader(device, VULKAN_PRESENT_SCALEFORCE_FP16_FRAG_SPV)
            : BuildShader(device, VULKAN_PRESENT_SCALEFORCE_FP32_FRAG_SPV);
    };
    return std::make_unique<WindowAdaptPass>(device, frame_format, CreateBilinearSampler(device), select_fn());
}

std::unique_ptr<WindowAdaptPass> MakeArea(const Device& device, VkFormat frame_format) {
    return std::make_unique<WindowAdaptPass>(device, frame_format, CreateBilinearSampler(device),
        BuildShader(device, PRESENT_AREA_FRAG_SPV));
}

std::unique_ptr<WindowAdaptPass> MakeMmpx(const Device& device, VkFormat frame_format) {
    return std::make_unique<WindowAdaptPass>(device, frame_format, CreateNearestNeighborSampler(device),
                                             BuildShader(device, PRESENT_MMPX_FRAG_SPV));
}

namespace {

std::string_view ScalingFilterName(Settings::ScalingFilter filter) {
    for (const auto& [name, value] :
         Settings::EnumMetadata<Settings::ScalingFilter>::Canonicalizations()) {
        if (value == filter) {
            return name;
        }
    }
    return "Unknown";
}

} // Anonymous namespace

Settings::ScalingFilter ScalingFilterFallback::Resolve(Settings::ScalingFilter requested) {
    if (refused && *refused != requested) {
        refused.reset();
    }
    if (refused) {
        return Settings::ScalingFilter::Bilinear;
    }
    return requested;
}

void ScalingFilterFallback::Refuse(Settings::ScalingFilter filter, VkResult result) {
    if (refused && *refused == filter) {
        return;
    }
    LOG_WARNING(Render_Vulkan,
                "Scaling filter {} could not create its pipeline ({}); using Bilinear",
                ScalingFilterName(filter), string_VkResult(result));
    refused = filter;
}

bool WindowAdaptUsesFilterPass(Settings::ScalingFilter filter) {
    switch (filter) {
    case Settings::ScalingFilter::NearestNeighbor:
    case Settings::ScalingFilter::Bicubic:
    case Settings::ScalingFilter::Gaussian:
    case Settings::ScalingFilter::Lanczos:
    case Settings::ScalingFilter::ScaleForce:
    case Settings::ScalingFilter::Fsr:
    case Settings::ScalingFilter::Area:
    case Settings::ScalingFilter::ZeroTangent:
    case Settings::ScalingFilter::BSpline:
    case Settings::ScalingFilter::Mitchell:
    case Settings::ScalingFilter::Spline1:
    case Settings::ScalingFilter::Mmpx:
    case Settings::ScalingFilter::Fsr3:
        return true;
    default:
        return false;
    }
}

std::unique_ptr<WindowAdaptPass> MakeWindowAdaptPass(const Device& device, VkFormat frame_format,
                                                     Settings::ScalingFilter filter,
                                                     ScalingFilterFallback& fallback) {
    const Settings::ScalingFilter selected = fallback.Resolve(filter);
    if (!WindowAdaptUsesFilterPass(selected)) {
        return MakeBilinear(device, frame_format);
    }
    try {
        switch (selected) {
        case Settings::ScalingFilter::NearestNeighbor:
            return MakeNearestNeighbor(device, frame_format);
        case Settings::ScalingFilter::Bicubic:
            return MakeBicubic(device, frame_format, VK_CUBIC_FILTER_WEIGHTS_CATMULL_ROM_QCOM);
        case Settings::ScalingFilter::ZeroTangent:
            return MakeBicubic(device, frame_format,
                               VK_CUBIC_FILTER_WEIGHTS_ZERO_TANGENT_CARDINAL_QCOM);
        case Settings::ScalingFilter::BSpline:
            return MakeBicubic(device, frame_format, VK_CUBIC_FILTER_WEIGHTS_B_SPLINE_QCOM);
        case Settings::ScalingFilter::Mitchell:
            return MakeBicubic(device, frame_format,
                               VK_CUBIC_FILTER_WEIGHTS_MITCHELL_NETRAVALI_QCOM);
        case Settings::ScalingFilter::Spline1:
            return MakeSpline1(device, frame_format);
        case Settings::ScalingFilter::Gaussian:
            return MakeGaussian(device, frame_format);
        case Settings::ScalingFilter::Lanczos:
            return MakeLanczos(device, frame_format);
        case Settings::ScalingFilter::ScaleForce:
            return MakeScaleForce(device, frame_format);
        case Settings::ScalingFilter::Area:
            return MakeArea(device, frame_format);
        case Settings::ScalingFilter::Mmpx:
            return MakeMmpx(device, frame_format);
        case Settings::ScalingFilter::Fsr:
        case Settings::ScalingFilter::Fsr3:
            return MakeFsr(device, frame_format);
        default:
            break;
        }
    } catch (const vk::Exception& exception) {
        if (exception.GetResult() == VK_ERROR_DEVICE_LOST) {
            throw;
        }
        fallback.Refuse(selected, exception.GetResult());
        return MakeBilinear(device, frame_format);
    }
    UNREACHABLE();
}

} // namespace Vulkan
