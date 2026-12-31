// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The Add-Ons list's items and the keys they are stored under, apart from the page so that tests
// can build them without a System.

#include <QStandardItem>
#include "core/file_sys/patch_manager.h"
#include "lichii/configuration/configure_per_game_addons.h"
#include "lichii/configuration/display_names.h"

QStandardItem* ConfigurePerGameAddons::MakeNameItem(const FileSys::Patch& patch) {
    auto* const item = new QStandardItem;
    DisplayNames::SetAddonName(*item, QString::fromStdString(patch.name), STORED_NAME);
    item->setCheckable(true);
    item->setData(static_cast<int>(patch.type), PATCH_TYPE);
    if (!patch.description.empty()) {
        item->setToolTip(QString::fromStdString(patch.description));
    }

    const bool is_external_update = patch.type == FileSys::PatchType::Update &&
                                    patch.source == FileSys::PatchSource::External &&
                                    patch.numeric_version != 0;
    if (is_external_update) {
        item->setData(static_cast<quint32>(patch.numeric_version), NUMERIC_VERSION);
    } else if (patch.type == FileSys::PatchType::Mod) {
        item->setData(QString::fromStdString(patch.location), PATCH_LOCATION);
    }
    return item;
}

QString ConfigurePerGameAddons::AddonKey(const QStandardItem& item) {
    // The stored name, not the text shown, which may be translated.
    const QString name = DisplayNames::StoredAddonName(item, STORED_NAME);
    const auto version = item.data(NUMERIC_VERSION);
    if (version.isValid() &&
        item.data(PATCH_TYPE).toInt() == static_cast<int>(FileSys::PatchType::Update)) {
        return QStringLiteral("Update@%1").arg(version.toUInt());
    }
    return name;
}
