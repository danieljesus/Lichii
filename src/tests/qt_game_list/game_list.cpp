// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdlib>
#include <filesystem>

#include <QTemporaryDir>
#include <QTest>

#include "common/fs/path_util.h"
#include "common/fs/profile_migration.h"
#include "common/scope_exit.h"
#include "core/core.h"
#include "core/file_sys/vfs/vfs_real.h"
#include "frontend_common/play_time_manager.h"
#include "frontend_common/profile_import.h"
#include "lichii/game/game_list.h"
#include "lichii/shader_warm_dialog.h"
#include "lichii/spotlight/hero_art.h"
#include "lichii/spotlight/ingame_bar.h"
#include "qt_common/config/qt_config.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"

using Mode = Settings::GameListMode;

// The menu entries and the artwork lookup behind these aren't used here.
bool ShaderWarmFilesExist(u64) {
    return false;
}
bool ShaderWarmRequested(u64) {
    return false;
}
bool SetShaderWarmRequested(u64, bool) {
    return false;
}
Spotlight::HeroArt& Spotlight::HeroArt::Instance() {
    std::abort();
}
void Spotlight::HeroArt::Prefetch(u64, const QString&) {}

class GameListTests final : public QObject {
    Q_OBJECT

private slots:
    void GraphicsPathInStatusBar() {
        QtCommon::system = std::make_unique<Core::System>();
        SCOPE_EXIT { QtCommon::system.reset(); };
        Spotlight::InGameBar bar(nullptr);
        const auto tooltip = QStringLiteral("VTX-HLE only supports Switch 2 games.");
        bar.SetConfiguration(QStringLiteral("Vulkan"), QStringLiteral("Docked"),
                             QStringLiteral("Emulated GPU"), tooltip);
        const auto labels = bar.findChildren<QWidget*>();
        const auto label = std::ranges::find_if(labels, [&](const QWidget* widget) {
            return widget->toolTip().endsWith(tooltip);
        });
        QVERIFY(label != labels.end());
        QCOMPARE((*label)->toolTip(), QStringLiteral("Vulkan · Docked · Emulated GPU\n") + tooltip);
        bar.SetConfiguration(QStringLiteral("Vulkan"), QStringLiteral("Handheld"),
                             QStringLiteral("NVN"), {});
        QCOMPARE((*label)->toolTip(), QStringLiteral("Vulkan · Handheld · NVN"));
    }

    void BigPictureViewRemembered() {
        QTemporaryDir temp_dir;
        QVERIFY(temp_dir.isValid());
        const std::filesystem::path root{temp_dir.path().toStdU16String()};
        const auto old_eden = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir);
        const auto old_config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
        SCOPE_EXIT {
            Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, old_eden);
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, old_config);
        };
        for (const char* dir : {"eden", "player", "new player"}) {
            QVERIFY(std::filesystem::create_directories(root / dir));
        }
        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, root / "eden");
        const auto load_config = [&](const char* dir) {
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, root / dir);
            Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());
            return QtConfig{"qt-config", Config::ConfigType::GlobalConfig};
        };
        auto& desktop_mode = UISettings::values.game_list_mode;

        auto config = load_config("player");
        {
            GameList games{vfs, nullptr, play_time, system};
            QCOMPARE(games.EffectiveViewMode(), Mode::GridView);
            games.SetBigPictureViewOverride(true);
            QCOMPARE(games.EffectiveViewMode(), Mode::CarouselView);

            games.SetBigPictureViewMode(Mode::GridView);
            QCOMPARE(games.EffectiveViewMode(), Mode::GridView);
            games.SetBigPictureViewOverride(false);
            desktop_mode = Mode::TreeView;
            games.ResetViewMode();
            QCOMPARE(games.EffectiveViewMode(), Mode::TreeView);

            games.SetBigPictureViewOverride(true);
            QCOMPARE(games.EffectiveViewMode(), Mode::GridView);
            QCOMPARE(desktop_mode.GetValue(), Mode::TreeView);
            games.SetBigPictureViewOverride(false);
            QCOMPARE(games.EffectiveViewMode(), Mode::TreeView);
        }
        config.SaveAllValues();

        const auto fresh = load_config("new player");
        {
            GameList games{vfs, nullptr, play_time, system};
            games.SetBigPictureViewOverride(true);
            QCOMPARE(games.EffectiveViewMode(), Mode::CarouselView);
        }

        const auto restarted = load_config("player");
        GameList games{vfs, nullptr, play_time, system};
        QCOMPARE(games.EffectiveViewMode(), Mode::TreeView);
        games.SetBigPictureViewOverride(true);
        QCOMPARE(games.EffectiveViewMode(), Mode::GridView);
    }

private:
    Core::System system;
    PlayTime::PlayTimeManager play_time;
    std::shared_ptr<FileSys::VfsFilesystem> vfs = std::make_shared<FileSys::RealVfsFilesystem>();
};

QTEST_MAIN(GameListTests)
#include "game_list.moc"

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif
