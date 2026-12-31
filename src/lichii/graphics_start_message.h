// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string_view>
#include <QObject>

inline QString GraphicsStartMessage(std::string_view error) {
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
        message = QObject::tr("A required Vulkan feature is unavailable. Update your graphics "
                              "driver or select another GPU in Graphics settings.");
    }
    if (!message.isEmpty()) {
        message += QStringLiteral("\n\n");
    }
    if (!error.empty()) {
        message += QString::fromUtf8(error) + QLatin1Char('\n');
    }
    return message + QObject::tr("For details, open File > Open Lichii Folders > Log Folder.");
}
