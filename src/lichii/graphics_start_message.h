// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <QObject>
#include "video_core/video_core.h"

inline QString GraphicsStartMessage(const VideoCore::StartFailure& start,
                                    std::size_t settings_gpu_count) {
    const auto error = start.vulkan_error;
    QString message;
    if (error == "VK_ERROR_OUT_OF_DEVICE_MEMORY") {
        message = QObject::tr("Vulkan could not allocate graphics memory. Close other apps that "
                              "use the GPU and check available system memory, then try again.");
    } else if (error == "VK_ERROR_OUT_OF_HOST_MEMORY") {
        message = QObject::tr("Vulkan could not allocate system memory. Close other apps and "
                              "check your paging file or swap space, then try again.");
    } else if (error == "VK_ERROR_INCOMPATIBLE_DRIVER") {
        message = QObject::tr("Lichii could not find a compatible Vulkan driver. Install the "
                              "latest driver for your GPU.");
    } else if (error == "VK_ERROR_EXTENSION_NOT_PRESENT") {
        message = QObject::tr("A required Vulkan extension is unavailable. Update your graphics "
                              "driver and try again.");
    } else if (error == "VK_ERROR_FEATURE_NOT_PRESENT") {
        if (settings_gpu_count > 1 && start.graphics_cards == settings_gpu_count) {
            message = QObject::tr("A required Vulkan feature is unavailable. Update your graphics "
                                  "driver or select another GPU in Graphics settings.");
        } else {
            message = QObject::tr("A required Vulkan feature is unavailable. Update your graphics "
                                  "driver and try again.");
        }
    }
    if (!message.isEmpty()) {
        message += QStringLiteral("\n\n");
    }
    if (start.graphics_cards && *start.graphics_cards != settings_gpu_count) {
        message += QObject::tr("Vulkan found a different number of GPUs at launch. Restart Lichii "
                               "to refresh the list in Graphics settings.");
        message += QStringLiteral("\n\n");
    }
    if (!error.empty()) {
        message += QString::fromUtf8(error) + QLatin1Char('\n');
    }
    return message + QObject::tr("For details, open File > Open Lichii Folders > Log Folder.");
}
