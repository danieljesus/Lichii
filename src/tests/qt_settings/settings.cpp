// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QFile>
#include <QFontDatabase>
#include <QGlyphRun>
#include <QHBoxLayout>
#include <QHash>
#include <QHelpEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRawFont>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalSpy>
#include <QSpinBox>
#include <QStandardItem>
#include <QTemporaryDir>
#include <QTest>
#include <QTextDocument>
#include <QTextLayout>
#include <QToolTip>
#include <QTranslator>
#include <QVBoxLayout>
#include "common/fs/path_util.h"
#include "common/fs/profile_migration.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/file_sys/patch_manager.h"
#include "frontend_common/profile_import.h"
#include "lichii/configuration/configure_per_game_addons.h"
#include "lichii/configuration/display_names.h"
#include "lichii/configuration/shared_widget.h"
#include "lichii/play_build_offer_box.h"
#include "lichii/spotlight/fullscreen_hint.h"
#include "lichii/spotlight/quick_settings.h"
#include "lichii/spotlight/settings_page.h"
#include "qt_common/config/qt_config.h"
#include "qt_common/config/uisettings.h"
#include "lichii/spotlight/theme.h"

namespace {

QAbstractButton* FindButton(QWidget& parent, const QString& text) {
    for (auto* button : parent.findChildren<QAbstractButton*>()) {
        if (button->isVisible() && (button->text() == text || button->accessibleName() == text)) {
            return button;
        }
    }
    return nullptr;
}

// Spanish for a few DisplayNames texts, as a loaded .qm would give them.
class SpanishDisplayNames final : public QTranslator {
public:
    SpanishDisplayNames() {
        QCoreApplication::installTranslator(this);
    }
    ~SpanishDisplayNames() override {
        QCoreApplication::removeTranslator(this);
    }

    bool isEmpty() const override {
        return false;
    }

    QString translate(const char* context, const char* source, const char*, int) const override {
        static const QHash<QString, QString> spanish{
            {QStringLiteral("Home"), QStringLiteral("Inicio")},
            {QStringLiteral("Plus"), QStringLiteral("Más")},
            {QStringLiteral("D-pad ↑"), QStringLiteral("Cruceta ↑")},
            {QStringLiteral("Capture"), QStringLiteral("Captura")},
            {QStringLiteral("Unknown"), QStringLiteral("Desconocido")},
            {QStringLiteral("Keyboard Only"), QStringLiteral("Solo teclado")},
            {QStringLiteral("Max Resolution (built-in)"),
             QStringLiteral("Resolución máxima (integrado)")},
            {QStringLiteral("Text Speed Instant (built-in)"),
             QStringLiteral("Texto instantáneo (integrado)")},
            {QStringLiteral("FPS Unlock (built-in)"),
             QStringLiteral("Desbloqueo de FPS (integrado)")},
            {QStringLiteral("IPS, replaced by %1 when it applies"),
             QStringLiteral("IPS, sustituido por %1 si se aplica")},
        };
        if (qstrcmp(context, "DisplayNames") != 0) {
            return {};
        }
        return spanish.value(QString::fromUtf8(source));
    }
};

class SettingsTests final : public QObject {
    Q_OBJECT

private slots:
    void PresetsAndInheritance() {
        Settings::SetConfiguringGlobal(false);
        QWidget source;
        ConfigurationShared::Builder builder(&source, true);
        std::vector<std::function<void(bool)>> apply;
        auto& values = Settings::values;
        auto* fps = builder.BuildWidget(&values.fps_limit, apply);
        auto* scale = builder.BuildWidget(&values.resolution_setup, apply);
        QVERIFY(fps && scale);
        Spotlight::SettingsPage page(nullptr, true);
        const int quick = page.AddQuickCategory();
        Spotlight::AddQuickSettings(&page, quick, &source, &source, &source, false, [] {}, [] {});
        page.SetCategory(quick);
        page.show();
        auto* twice = FindButton(page, QStringLiteral("2×"));
        auto* sixty = FindButton(page, QStringLiteral("60"));
        auto* custom = FindButton(page, QStringLiteral("Custom"));
        QVERIFY(twice && sixty && custom);
        twice->click();
        sixty->click();
        QCOMPARE(scale->combobox->currentData().toUInt(),
                 static_cast<u32>(Settings::ResolutionSetup::Res2X));
        QCOMPARE(fps->spinbox->value(), 60);
        custom->click();
        auto* dialog = page.findChild<QDialog*>();
        QVERIFY(dialog);
        auto* edit = dialog->findChild<QLineEdit*>();
        auto* accept = FindButton(*dialog, QStringLiteral("Apply"));
        QVERIFY(edit && accept);
        edit->setText(QStringLiteral("481"));
        accept->click();
        QVERIFY(dialog->isVisible());
        QCOMPARE(fps->spinbox->value(), 60);
        edit->setText(QStringLiteral("90"));
        accept->click();
        QCOMPARE(fps->spinbox->value(), 90);
        for (const auto& save : apply) {
            save(false);
        }
        QCOMPARE(values.fps_limit.GetValue(), 90U);
        QCOMPARE(values.resolution_setup.GetValue(), Settings::ResolutionSetup::Res2X);
        QCOMPARE(values.fps_limit.GetValue(true), 0U);
        for (auto* reset : page.findChildren<QAbstractButton*>(QStringLiteral("overrideReset"))) {
            reset->click();
        }
        for (const auto& save : apply) {
            save(false);
        }
        QVERIFY(values.fps_limit.UsingGlobal());
        QVERIFY(values.resolution_setup.UsingGlobal());
        Settings::SetConfiguringGlobal(true);
    }

    void UnlimitedSpeedInheritance() {
        auto& values = Settings::values;
        const auto limited = values.use_speed_limit.GetValue(true);
        values.use_speed_limit.SetValue(false);
        Settings::SetConfiguringGlobal(false);
        QWidget source;
        ConfigurationShared::Builder builder(&source, true);
        std::vector<std::function<void(bool)>> apply;
        auto* speed = builder.BuildWidget(&values.speed_limit, apply);
        QVERIFY(speed && speed->checkbox && speed->spinbox);
        auto* control = Spotlight::SettingsPage::BindSetting(speed);
        control->setParent(&source);
        const auto* status = control->findChild<QLabel*>(QStringLiteral("overrideStatus"));
        QVERIFY(status);
        QCOMPARE(status->text(), QStringLiteral("Global · Unlimited"));
        speed->checkbox->click();
        QCOMPARE(status->text(), QStringLiteral("Changed · Global: Unlimited"));
        Settings::SetConfiguringGlobal(true);
        values.use_speed_limit.SetValue(limited);
    }

    void StoredControllerSequencesShowTranslated() {
        const SpanishDisplayNames spanish;
        // The Shortcuts rows, the binding chip, the conflict message and the main window's
        // hints show a stored sequence through ControllerSequence.
        QCOMPARE(DisplayNames::ControllerSequence(QStringLiteral("Home+Dpad_Up")),
                 QStringLiteral("Inicio + Cruceta ↑"));
        QCOMPARE(DisplayNames::ControllerSequence(QStringLiteral("Screenshot+Plus"),
                                                  QStringLiteral("+")),
                 QStringLiteral("Captura+Más"));
        QCOMPARE(DisplayNames::ControllerSequence(QStringLiteral("A+Plus...")),
                 QStringLiteral("A + Más..."));
        QCOMPARE(DisplayNames::ControllerSequence(QStringLiteral("ZL+ZR")),
                 QStringLiteral("ZL + ZR"));
        QCOMPARE(DisplayNames::ControllerSequence(QStringLiteral("[waiting]")),
                 QStringLiteral("[waiting]"));
        QCOMPARE(DisplayNames::ControllerSequence(QString{}), QString{});
        QCOMPARE(DisplayNames::InputDevice(QStringLiteral("Keyboard Only")),
                 QStringLiteral("Solo teclado"));
        QCOMPARE(DisplayNames::InputDevice(QStringLiteral("Unknown")),
                 QStringLiteral("Desconocido"));
        QCOMPARE(DisplayNames::InputDevice(QStringLiteral("Xbox 360 Controller")),
                 QStringLiteral("Xbox 360 Controller"));
    }

    void AddonItemsKeepTheirStoredKey() {
        // The items as ConfigurePerGameAddons::LoadConfiguration builds them, and the key
        // ApplyConfiguration stores for each.
        const SpanishDisplayNames spanish;
        const auto make = [](std::string name, FileSys::PatchType type, FileSys::PatchSource source,
                             std::string location, u32 numeric_version) {
            return std::unique_ptr<QStandardItem>(
                ConfigurePerGameAddons::MakeNameItem(FileSys::Patch{
                    .enabled = true,
                    .name = std::move(name),
                    .version = "IPS",
                    .type = type,
                    .program_id = 0,
                    .title_id = 0,
                    .source = source,
                    .location = std::move(location),
                    .numeric_version = numeric_version,
                }));
        };
        const auto builtin = make("Max Resolution (built-in)", FileSys::PatchType::Mod,
                                  FileSys::PatchSource::Unknown, {}, 0);
        const auto mod =
            make("My mod", FileSys::PatchType::Mod, FileSys::PatchSource::SDMC, "/mods/My mod", 0);
        const auto update =
            make("Update", FileSys::PatchType::Update, FileSys::PatchSource::External, {}, 65536);
        QCOMPARE(builtin->text(), QStringLiteral("Resolución máxima (integrado)"));
        QCOMPARE(ConfigurePerGameAddons::AddonKey(*builtin),
                 QStringLiteral("Max Resolution (built-in)"));
        QCOMPARE(mod->text(), QStringLiteral("My mod"));
        QCOMPARE(ConfigurePerGameAddons::AddonKey(*mod), QStringLiteral("My mod"));
        QCOMPARE(ConfigurePerGameAddons::AddonKey(*update), QStringLiteral("Update@65536"));

        // Max Resolution unchecked and Text Speed Instant (off by default) checked, in Spanish:
        // the unchecked items' keys, as ApplyConfiguration lists them, store the English names.
        const auto text_speed = make("Text Speed Instant (built-in)", FileSys::PatchType::Mod,
                                     FileSys::PatchSource::Unknown, {}, 0);
        QCOMPARE(text_speed->text(), QStringLiteral("Texto instantáneo (integrado)"));
        constexpr u64 ocarina = 0x0400486024DEC000;
        const auto stored = FileSys::StoredDisabledAddons(
            ocarina, {ConfigurePerGameAddons::AddonKey(*builtin).toStdString()});
        const auto has = [&stored](std::string_view key) {
            return std::ranges::find(stored, key) != stored.end();
        };
#ifdef __APPLE__
        // Off by default on macOS: unchecked is stored as nothing.
        QVERIFY(!has("Max Resolution (built-in)"));
#else
        QVERIFY(has("Max Resolution (built-in)"));
#endif
        QVERIFY(has("+Text Speed Instant (built-in)"));

        // The version column names the replacing built-in add-on as the list does.
        QCOMPARE(DisplayNames::AddonVersion(
                     QStringLiteral("IPS, replaced by FPS Unlock (built-in) when it applies")),
                 QStringLiteral("IPS, sustituido por Desbloqueo de FPS (integrado) si se aplica"));
        QCOMPARE(DisplayNames::AddonVersion(QStringLiteral("IPS")), QStringLiteral("IPS"));
        // Prefix and suffix overlapping, with no name between them.
        const auto overlap = QStringLiteral("IPS, replaced by when it applies");
        QCOMPARE(DisplayNames::AddonVersion(overlap), overlap);
    }

    void AliasDestinations() {
        Spotlight::SettingsPage page(nullptr, false);
        const int quick = page.AddQuickCategory();
        const int graphics =
            page.AddCategory(QStringLiteral("Graphics"), {}, QStringLiteral("monitor"), Qt::yellow);
        const auto shader_key = QStringLiteral("use_asynchronous_shaders");
        const auto skip_key = QStringLiteral("skip_cpu_inner_invalidation");
        const auto present_key = QStringLiteral("async_presentation");
        page.SetAdvancedSections(
            graphics, {{{}, {}, {shader_key, skip_key}, QStringLiteral("Advanced graphics")},
                       {{}, {}, {present_key}, QStringLiteral("Vulkan")}});
        auto* shader = new QCheckBox;
        auto* invalidation = new QCheckBox;
        auto* presentation = new QCheckBox;
        page.AddAdvancedRow(graphics, shader_key, QStringLiteral("Shader"), {}, shader);
        page.AddAdvancedRow(graphics, skip_key, QStringLiteral("Invalidation"), {}, invalidation);
        page.AddAdvancedRow(graphics, present_key, QStringLiteral("Presentation"), {},
                            presentation);
        page.SetCategory(quick);
        page.show();
        auto* search = page.findChild<QLineEdit*>();
        QVERIFY(search);
        search->setText(QStringLiteral("async"));
        QVERIFY(shader->isVisible() && presentation->isVisible());
        QVERIFY(!invalidation->isVisible());
        search->setText(QStringLiteral("skip CPU inner validation"));
        QVERIFY(!shader->isVisible() && !presentation->isVisible());
        QVERIFY(invalidation->isVisible());
        auto* link =
            FindButton(page, QStringLiteral("Show Invalidation in Graphics › Advanced graphics"));
        QVERIFY(link);
        link->click();
        QVERIFY(search->text().isEmpty());
        QVERIFY(invalidation->isVisible() && shader->isVisible());
        QVERIFY(!presentation->isVisible());
    }

    void ShowLibraryBannerPersistence() {
        QTemporaryDir temp_dir;
        QVERIFY(temp_dir.isValid());
        const std::filesystem::path root{temp_dir.path().toStdU16String()};
        const std::filesystem::path eden_dir = root / "eden";
        const std::filesystem::path config_dir = root / "config";
        QVERIFY(std::filesystem::create_directories(eden_dir));
        QVERIFY(std::filesystem::create_directories(config_dir));

        const auto orig_eden = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir);
        const auto orig_config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
        const bool orig_banner = UISettings::values.show_library_banner.GetValue();
        const bool orig_global = UISettings::values.show_library_banner.UsingGlobal();
        SCOPE_EXIT {
            Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, orig_eden);
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, orig_config);
            UISettings::values.show_library_banner.SetGlobal(orig_global);
            UISettings::values.show_library_banner.SetValue(orig_banner);
        };

        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, eden_dir);
        Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, config_dir);
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());

        UISettings::values.show_library_banner.SetGlobal(true);
        QVERIFY(UISettings::values.show_library_banner.GetValue());

        {
            QtConfig config{"qt-config", Config::ConfigType::GlobalConfig};
            QVERIFY(UISettings::values.show_library_banner.GetValue());
            UISettings::values.show_library_banner.SetValue(false);
            config.SaveAllValues();
        }

        UISettings::values.show_library_banner.SetValue(true);
        {
            QtConfig reloaded{"qt-config", Config::ConfigType::GlobalConfig};
            QCOMPARE(UISettings::values.show_library_banner.GetValue(), false);
            UISettings::values.show_library_banner.SetValue(true);
            reloaded.SaveAllValues();
        }

        UISettings::values.show_library_banner.SetValue(false);
        {
            QtConfig reloaded_true{"qt-config", Config::ConfigType::GlobalConfig};
            QCOMPARE(UISettings::values.show_library_banner.GetValue(), true);
        }
    }

    void PrecompiledPrepareKeptOnLowMemory() {
        QTemporaryDir temp_dir;
        QVERIFY(temp_dir.isValid());
        const std::filesystem::path root{temp_dir.path().toStdU16String()};
        const std::filesystem::path eden_dir = root / "eden";
        const std::filesystem::path config_dir = root / "config";
        QVERIFY(std::filesystem::create_directories(eden_dir));
        QVERIFY(std::filesystem::create_directories(config_dir));

        auto& values = Settings::values;
        const auto orig_eden = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir);
        const auto orig_config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
        const auto orig_memory = values.precompiled_memory.GetValue();
        const auto orig_prepare = values.precompiled_prepare.GetValue(true);
        SCOPE_EXIT {
            Settings::SetConfiguringGlobal(true);
            values.precompiled_prepare.SetGlobal(true);
            Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, orig_eden);
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, orig_config);
            values.precompiled_memory.SetValue(orig_memory);
            values.precompiled_prepare.SetValue(orig_prepare);
        };
        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, eden_dir);
        Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, config_dir);
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());

        // The whole profile, as written.
        const auto stored_file = [&config_dir] {
            QFile file(QString::fromStdU16String((config_dir / "qt-config.ini").u16string()));
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
        };
        using Prepare = Settings::PrecompiledPrepare;
        // Opens the setting's widget as Configure builds it, picks the items in `picks` as the
        // player would (Qt reports each pick, the same item's too), and accepts.
        const auto open_and_accept = [&](std::initializer_list<Prepare> picks,
                                         std::vector<u32>* offered) {
            QWidget parent;
            ConfigurationShared::Builder builder(&parent, true);
            std::vector<std::function<void(bool)>> apply;
            auto* widget = builder.BuildWidget(&values.precompiled_prepare, apply);
            QVERIFY(widget && widget->combobox);
            if (offered) {
                for (int i = 0; i < widget->combobox->count(); ++i) {
                    offered->push_back(widget->combobox->itemData(i).toUInt());
                }
            }
            for (const Prepare pick : picks) {
                const int index = widget->combobox->findData(static_cast<u32>(pick));
                QVERIFY(index != -1);
                widget->combobox->setCurrentIndex(index);
                emit widget->combobox->activated(index);
            }
            for (const auto& save : apply) {
                save(false);
            }
        };
        const std::vector<u32> low_items{static_cast<u32>(Prepare::BeforeStart),
                                         static_cast<u32>(Prepare::Never)};

        // One config throughout: constructing another would load the file into the settings,
        // the override among them, and saving through it would write back what it read.
        QtConfig config{"qt-config", Config::ConfigType::GlobalConfig};
        const auto check_kept = [&](Prepare stored, std::initializer_list<Prepare> picks) {
            values.precompiled_memory.SetValue(Settings::PrecompiledMemory::Low);
            values.precompiled_prepare.SetValue(stored);
            config.SaveAllValues();
            const QByteArray before = stored_file();
            QVERIFY(before.contains("precompiled_prepare"));
            std::vector<u32> offered;
            open_and_accept(picks, &offered);
            QCOMPARE(offered, low_items);
            QCOMPARE(values.precompiled_prepare.GetValue(), stored);
            config.SaveAllValues();
            QCOMPARE(stored_file(), before);
        };
        // Opened and accepted with no change, While playing (the default) among them.
        for (const Prepare stored : {Prepare::WhilePlaying, Prepare::BeforeStart, Prepare::Never}) {
            check_kept(stored, {});
        }
        // Another item picked and then the one it was shown as again.
        check_kept(Prepare::WhilePlaying, {Prepare::BeforeStart, Prepare::Never});
        check_kept(Prepare::WhilePlaying, {Prepare::Never});

        check_kept(Prepare::Never, {Prepare::BeforeStart, Prepare::Never});

        // A change the player makes is stored.
        values.precompiled_prepare.SetValue(Prepare::WhilePlaying);
        open_and_accept({Prepare::BeforeStart}, nullptr);
        QCOMPARE(values.precompiled_prepare.GetValue(), Prepare::BeforeStart);
        // Never picked over Before the game starts stores While playing, which works alike
        // there and keeps the key form an explicit Never would change; in any order of dialogs.
        open_and_accept({Prepare::Never}, nullptr);
        QCOMPARE(values.precompiled_prepare.GetValue(), Prepare::WhilePlaying);
        open_and_accept({Prepare::BeforeStart}, nullptr);
        open_and_accept({Prepare::Never}, nullptr);
        QCOMPARE(values.precompiled_prepare.GetValue(), Prepare::WhilePlaying);
        QCOMPARE(ConfigurationShared::StoredComboValue(
                     values.precompiled_prepare, static_cast<u32>(Prepare::Never),
                     static_cast<u32>(Prepare::BeforeStart), true),
                 static_cast<u32>(Prepare::WhilePlaying));
        QCOMPARE(ConfigurationShared::StoredComboValue(values.precompiled_prepare,
                                                       static_cast<u32>(Prepare::Never),
                                                       static_cast<u32>(Prepare::Never), true),
                 static_cast<u32>(Prepare::Never));
        QCOMPARE(ConfigurationShared::StoredComboValue(
                     values.precompiled_prepare, static_cast<u32>(Prepare::Never),
                     static_cast<u32>(Prepare::BeforeStart), false),
                 static_cast<u32>(Prepare::Never));

        // A dialog applied twice (a language change applies and then accepts) after its memory
        // override changed stores what the items it showed mean: the machine it was built for.
        {
            values.precompiled_prepare.SetValue(Prepare::WhilePlaying);
            QWidget parent;
            ConfigurationShared::Builder builder(&parent, true);
            std::vector<std::function<void(bool)>> apply;
            auto* widget = builder.BuildWidget(&values.precompiled_prepare, apply);
            QVERIFY(widget && widget->combobox);
            values.precompiled_memory.SetValue(Settings::PrecompiledMemory::Ample);
            for (int pass = 0; pass < 2; ++pass) {
                for (const auto& save : apply) {
                    save(false);
                }
                QCOMPARE(values.precompiled_prepare.GetValue(), Prepare::WhilePlaying);
            }
            values.precompiled_memory.SetValue(Settings::PrecompiledMemory::Low);
        }

        // A game's own While playing is kept the same way, and so is its use of the global value.
        Settings::SetConfiguringGlobal(false);
        values.precompiled_prepare.SetValue(Prepare::BeforeStart);
        values.precompiled_prepare.SetGlobal(false);
        values.precompiled_prepare.SetValue(Prepare::WhilePlaying);
        std::vector<u32> offered;
        open_and_accept({}, &offered);
        QCOMPARE(offered, low_items);
        QVERIFY(!values.precompiled_prepare.UsingGlobal());
        QCOMPARE(values.precompiled_prepare.GetValue(), Prepare::WhilePlaying);
        QCOMPARE(values.precompiled_prepare.GetValue(true), Prepare::BeforeStart);
        // The same rule for a game's own Before the game starts.
        values.precompiled_prepare.SetValue(Prepare::BeforeStart);
        open_and_accept({Prepare::Never}, nullptr);
        QVERIFY(!values.precompiled_prepare.UsingGlobal());
        QCOMPARE(values.precompiled_prepare.GetValue(), Prepare::WhilePlaying);
        values.precompiled_prepare.SetGlobal(true);
        open_and_accept({}, nullptr);
        QVERIFY(values.precompiled_prepare.UsingGlobal());
        QCOMPARE(values.precompiled_prepare.GetValue(true), Prepare::BeforeStart);
        Settings::SetConfiguringGlobal(true);

        // Every other machine is offered all three, and keeps what it has.
        values.precompiled_memory.SetValue(Settings::PrecompiledMemory::Ample);
        values.precompiled_prepare.SetValue(Prepare::WhilePlaying);
        offered.clear();
        open_and_accept({}, &offered);
        QCOMPARE(offered, (std::vector<u32>{static_cast<u32>(Prepare::WhilePlaying),
                                            static_cast<u32>(Prepare::BeforeStart),
                                            static_cast<u32>(Prepare::Never)}));
        QCOMPARE(values.precompiled_prepare.GetValue(), Prepare::WhilePlaying);
    }

    void GameValueReadWithoutLoading() {
        QTemporaryDir temp_dir;
        QVERIFY(temp_dir.isValid());
        const std::filesystem::path root{temp_dir.path().toStdU16String()};
        const std::filesystem::path eden_dir = root / "eden";
        const std::filesystem::path config_dir = root / "config";
        QVERIFY(std::filesystem::create_directories(eden_dir));
        QVERIFY(std::filesystem::create_directories(config_dir / "custom"));
        const auto orig_eden = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir);
        const auto orig_config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
        SCOPE_EXIT {
            Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, orig_eden);
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, orig_config);
        };
        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, eden_dir);
        Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, config_dir);
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());
        auto& setting = Settings::values.precompiled_prepare;
        const auto global = setting.GetValue(true);

        // A game without a config file uses the global value, and reading creates none.
        QVERIFY(!Config::ReadGameValue("0100000000001000", setting).has_value());
        QVERIFY(!std::filesystem::exists(config_dir / "custom" / "0100000000001000.ini"));

        Config::SaveGameValue(
            "0100000000001000", setting,
            std::to_string(static_cast<u32>(Settings::PrecompiledPrepare::BeforeStart)));
        const auto game_file = config_dir / "custom" / "0100000000001000.ini";
        const auto bytes = [&game_file] {
            QFile file(QString::fromStdU16String(game_file.u16string()));
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
        };
        const QByteArray written = bytes();
        const auto game = Config::ReadGameValue("0100000000001000", setting);
        QVERIFY(game.has_value());
        // Read only: the file is as it was.
        QCOMPARE(bytes(), written);
        QCOMPARE(*game,
                 std::to_string(static_cast<u32>(Settings::PrecompiledPrepare::BeforeStart)));
        // The game's own value is not loaded into the settings.
        QCOMPARE(setting.GetValue(true), global);
        QVERIFY(setting.UsingGlobal());
    }

    void PlayBuildOfferDoesNotBlockTheLibrary() {
        QWidget library;
        library.show();
        // What QDialog::open() does, which the offer used: the box is window-modal and the
        // library under it blocked, whatever modality was set before.
        {
            auto* const modal = new QMessageBox(QMessageBox::Question, QStringLiteral("Offer"),
                                                QStringLiteral("Build?"), QMessageBox::NoButton,
                                                &library);
            modal->setWindowModality(Qt::NonModal);
            modal->open();
            QCOMPARE(modal->windowModality(), Qt::WindowModal);
            QCOMPARE(QApplication::activeModalWidget(), modal);
            delete modal;
        }
        auto* const box = new QMessageBox(QMessageBox::Question, QStringLiteral("Offer"),
                                          QStringLiteral("Build?"), QMessageBox::NoButton,
                                          &library);
        box->setAttribute(Qt::WA_DeleteOnClose);
        PlayBuildOffer::ShowWithoutBlocking(box);
        QVERIFY(box->isVisible());
        QCOMPARE(box->windowModality(), Qt::NonModal);
        QCOMPARE(QApplication::activeModalWidget(), nullptr);
        QVERIFY(library.isEnabled());
        delete box;
    }

    void WindowsChineseFallbackFont() {
#ifndef _WIN32
        QSKIP("Windows Chinese fallback test");
#else
        const QString yahei = QStringLiteral("Microsoft YaHei");
        if (!QFontDatabase::hasFamily(yahei)) {
            const QString msyh_path = QStringLiteral("C:/Windows/Fonts/msyh.ttc");
            if (!QFile::exists(msyh_path)) {
                QSKIP("Microsoft YaHei font not available on this host");
            }
            const int id = QFontDatabase::addApplicationFont(msyh_path);
            QVERIFY2(id != -1, "Failed to load C:/Windows/Fonts/msyh.ttc");
        }
        QVERIFY(QFontDatabase::hasFamily(yahei));

        Spotlight::LoadFonts();

        const QString sample = QStringLiteral("Lichii \u4e2d\u6587");
        const auto verify_fallback = [&](const QFont& font, const QString& expected_latin) {
            QTextLayout layout(sample, font);
            layout.beginLayout();
            layout.createLine();
            layout.endLayout();

            bool saw_latin = false;
            bool saw_cjk = false;
            for (const QGlyphRun& run :
                 layout.glyphRuns(-1, -1, QTextLayout::RetrieveStringIndexes)) {
                const QString family = run.rawFont().familyName();
                for (const int index : run.stringIndexes()) {
                    const QChar ch = sample.at(index);
                    if (ch.isLetter() && ch.unicode() < 0x80) {
                        saw_latin = true;
                        QCOMPARE(family, expected_latin);
                    } else if (ch.unicode() >= 0x4e00 && ch.unicode() <= 0x9fff) {
                        saw_cjk = true;
                        QVERIFY2(family.startsWith(yahei),
                                 qPrintable(QStringLiteral("Expected Microsoft YaHei, got %1")
                                                .arg(family)));
                        QVERIFY(family != QStringLiteral("SimSun"));
                    }
                }
            }
            QVERIFY(saw_latin);
            QVERIFY(saw_cjk);
        };

        verify_fallback(Spotlight::Font(13), QStringLiteral("Lexend"));
        verify_fallback(Spotlight::DisplayFont(24), QStringLiteral("Cal Sans"));

        QLabel label(sample);
        label.setStyleSheet(QStringLiteral("font: 600 13px \"Lexend\";"));
        label.ensurePolished();
        verify_fallback(label.font(), QStringLiteral("Lexend"));
#endif
    }

    void FullscreenHintDismissalAndPersistence() {
        QWidget anchor;
        anchor.resize(800, 600);
        anchor.show();

        Spotlight::FullscreenHint controls(Spotlight::FullscreenHint::Kind::Controls, &anchor);
        QSignalSpy dismissed(&controls, &Spotlight::FullscreenHint::Dismissed);

        controls.ShowControls(&anchor, QStringLiteral("F10"), QStringLiteral("Home"),
                              QStringLiteral("F11"));
        QVERIFY(controls.isVisible());

        // Auto-fade hides directly without emitting Dismissed so ignored hints reappear.
        controls.hide();
        QVERIFY(!controls.isVisible());
        QCOMPARE(dismissed.count(), 0);

        controls.ShowControls(&anchor, QStringLiteral("F10"), QStringLiteral("Home"),
                              QStringLiteral("F11"));
        QVERIFY(controls.isVisible());
        QTest::mouseClick(&controls, Qt::LeftButton, Qt::NoModifier,
                          controls.DismissRect().center());
        QVERIFY(!controls.isVisible());
        QCOMPARE(dismissed.count(), 1);

        const QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto temp_root = std::filesystem::path{dir.path().toStdU16String()};
        const auto temp_eden = temp_root / "eden";
        const auto temp_config = temp_root / "config";
        std::error_code create_error;
        std::filesystem::create_directories(temp_eden, create_error);
        QVERIFY(!create_error && std::filesystem::is_directory(temp_eden));
        std::filesystem::create_directories(temp_config, create_error);
        QVERIFY(!create_error && std::filesystem::is_directory(temp_config));

        const auto previous_eden = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir);
        const auto previous_config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
        const auto previous_show = UISettings::values.show_fullscreen_hint.GetValue();
        SCOPE_EXIT {
            std::error_code error;
            std::filesystem::create_directories(previous_eden, error);
            std::filesystem::create_directories(previous_config, error);
            Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, previous_eden);
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, previous_config);
            UISettings::values.show_fullscreen_hint = previous_show;
        };

        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, temp_eden);
        Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, temp_config);
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());
        {
            QtConfig config;
            config.SaveShowFullscreenHint(false);
        }
        UISettings::values.show_fullscreen_hint = true;
        {
            QtConfig reloaded;
            QCOMPARE(UISettings::values.show_fullscreen_hint.GetValue(), false);
        }
    }

    void AddonsLongMetadataStaysWithinViewport() {
        using Spotlight::SettingsPage;

        SettingsPage page(nullptr, true);
        const int addons = page.AddCategory(QStringLiteral("Add-ons"), {},
                                            QStringLiteral("puzzle-piece"), Qt::magenta);

        auto* add_folder = new QPushButton(QStringLiteral("Add folder"));
        add_folder->setFixedSize(128, 36);
        auto* add_zip = new QPushButton(QStringLiteral("Add ZIP"));
        add_zip->setFixedSize(110, 36);
        auto* browse = new QPushButton(QStringLiteral("Browse the Mod Store"));
        browse->setFixedSize(202, 36);
        auto* mod_actions = SettingsPage::ActionBar({add_folder, add_zip, browse});

        const QString mods_chip = QStringLiteral("Mods and cheats");
        page.SetAdvancedSections(
            addons,
            {{QStringLiteral("Your own files"), QStringLiteral("Cheats included"),
              {QStringLiteral("addon_own")}, mods_chip, mod_actions},
             {QStringLiteral("From the Mod Store"), {}, {QStringLiteral("addon_store")}, mods_chip}});

        const QString long_version =
            QStringLiteral("a1b2c3d4e5f60718293a4b5c6d7e8f9000000000000000000000000000000000-"
                           "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
        const QString long_detail =
            QStringLiteral("Mod Store · %1 · by <b>SurrogateAuthor</b> &amp; Co").arg(long_version);
        const QString short_detail = QStringLiteral("Mod Store · 1.0");

        QLabel* long_title_label = nullptr;
        QLabel* long_detail_label = nullptr;
        QLabel* short_detail_label = nullptr;
        QPushButton* update_button = nullptr;
        QPushButton* more_button = nullptr;

        page.SetAdvancedBuilder(addons, [&] {
            auto* own_holder = new QWidget;
            own_holder->setProperty("spotlightTransparent", true);
            auto* own_rows = new QVBoxLayout(own_holder);
            own_rows->setContentsMargins(0, 0, 0, 0);
            own_rows->addWidget(SettingsPage::Text(QStringLiteral("No mods yet"), 14, 600));
            page.AddAdvancedWidget(addons, QStringLiteral("addon_own"), own_holder,
                                   QStringLiteral("Your own files"));

            auto* store_holder = new QWidget;
            store_holder->setObjectName(QStringLiteral("addonRows"));
            store_holder->setProperty("spotlightTransparent", true);
            auto* store_rows = new QVBoxLayout(store_holder);
            store_rows->setContentsMargins(0, 0, 0, 0);
            store_rows->setSpacing(0);

            auto make_row = [&](const QString& title, const QString& detail,
                                QWidget* trailing) -> std::pair<QLabel*, QLabel*> {
                auto* row = new QWidget;
                row->setObjectName(QStringLiteral("settingsRow"));
                row->setProperty("spotlightTransparent", true);
                row->setProperty("searchText", QString(title + QLatin1Char('\n') + detail));
                row->setMinimumHeight(56);
                auto* layout = new QHBoxLayout(row);
                layout->setContentsMargins(14, 8, 16, 8);
                layout->setSpacing(12);
                auto* copy = new QVBoxLayout;
                copy->setSpacing(2);
                auto* title_label = SettingsPage::ElidingText(title, 14, 600);
                auto* detail_label =
                    SettingsPage::ElidingText(detail, 12, 400, true, Qt::ElideMiddle);
                copy->addWidget(title_label);
                copy->addWidget(detail_label);
                layout->addLayout(copy, 1);
                layout->addWidget(trailing, 0, Qt::AlignVCenter);
                store_rows->addWidget(row);
                return {title_label, detail_label};
            };

            auto* long_trailing = new QWidget;
            auto* trailing_layout = new QHBoxLayout(long_trailing);
            trailing_layout->setContentsMargins(0, 0, 0, 0);
            trailing_layout->setSpacing(10);
            update_button = new QPushButton(QStringLiteral("Update"));
            update_button->setFixedSize(80, 30);
            more_button = new QPushButton(QStringLiteral("More"));
            more_button->setFixedSize(32, 32);
            trailing_layout->addWidget(update_button);
            trailing_layout->addWidget(more_button);
            std::tie(long_title_label, long_detail_label) =
                make_row(QStringLiteral("Static 60 FPS"), long_detail, long_trailing);

            auto* short_more = new QPushButton(QStringLiteral("ShortMore"));
            short_more->setFixedSize(32, 32);
            short_detail_label = make_row(QStringLiteral("Fast UI"), short_detail, short_more).second;

            page.AddAdvancedWidget(addons, QStringLiteral("addon_store"), store_holder,
                                   QStringLiteral("From the Mod Store"));
        });

        page.SetCategory(addons);
        page.resize(1287, 724);
        page.show();
        QVERIFY(QTest::qWaitForWindowExposed(&page));

        auto find_main_scroll = [&]() -> QScrollArea* {
            QScrollArea* widest = nullptr;
            for (auto* sa : page.findChildren<QScrollArea*>()) {
                if (sa->isVisible() && (widest == nullptr || sa->width() > widest->width())) {
                    widest = sa;
                }
            }
            return widest;
        };

        QScrollArea* scroll = find_main_scroll();
        QVERIFY(scroll != nullptr && scroll->widget() != nullptr);

        auto verify_bounds = [&](const QSize& size) {
            page.resize(size);
            QCoreApplication::processEvents();
            QTest::qWait(20);
            QCoreApplication::processEvents();

            const QWidget* vp = scroll->viewport();
            const QWidget* body = scroll->widget();
            QVERIFY2(body->width() <= vp->width(),
                     qPrintable(QStringLiteral("Horizontal overflow at %1x%2: body=%3 vp=%4")
                                    .arg(size.width())
                                    .arg(size.height())
                                    .arg(body->width())
                                    .arg(vp->width())));
            QCOMPARE(scroll->horizontalScrollBar()->maximum(), 0);

            const QList<QAbstractButton*> buttons{add_folder, add_zip, browse, update_button,
                                                  more_button};
            for (auto* button : buttons) {
                QVERIFY(button != nullptr && button->isVisible());
                const QRect in_vp(button->mapTo(vp, QPoint(0, 0)), button->size());
                QVERIFY2(in_vp.left() >= 0 && in_vp.right() < vp->width(),
                         qPrintable(QStringLiteral("Button %1 clipped horizontally at %2x%3: %4 vs %5")
                                        .arg(button->text())
                                        .arg(size.width())
                                        .arg(size.height())
                                        .arg(in_vp.right())
                                        .arg(vp->width())));
                QVERIFY(in_vp.height() == button->height());
            }

            // Verify toolbar pills do not overlap each other and stay inside their header.
            QWidget* header = mod_actions->parentWidget();
            QVERIFY(header != nullptr);
            QCOMPARE(header->height(), header->heightForWidth(header->width()));
            const QList<QWidget*> pills{add_folder, add_zip, browse};
            for (int i = 0; i < pills.size(); ++i) {
                const QRect a(pills[i]->mapTo(header, QPoint(0, 0)), pills[i]->size());
                QVERIFY(header->rect().contains(a));
                for (int j = i + 1; j < pills.size(); ++j) {
                    const QRect b(pills[j]->mapTo(header, QPoint(0, 0)), pills[j]->size());
                    QVERIFY(!a.intersects(b));
                }
            }
        };

        verify_bounds({1287, 724});
        // Wide viewport: toolbar stays on a single horizontal row next to the section title.
        QCOMPARE(add_folder->mapTo(mod_actions, QPoint(0, 0)).y(),
                 browse->mapTo(mod_actions, QPoint(0, 0)).y());
        QCOMPARE(long_detail_label->text(), long_detail);
        QCOMPARE(long_detail_label->toolTip(),
                 QStringLiteral("<qt>%1</qt>").arg(long_detail.toHtmlEscaped()));
        // Exercise the real Qt tooltip path to verify literal markup is preserved.
        const QPoint tip_local = long_detail_label->rect().center();
        QHelpEvent tip_event(QEvent::ToolTip, tip_local,
                             long_detail_label->mapToGlobal(tip_local));
        QCoreApplication::sendEvent(long_detail_label, &tip_event);
        QCoreApplication::processEvents();
        QLabel* tip_label = nullptr;
        for (auto* widget : QApplication::topLevelWidgets()) {
            if (widget->inherits("QTipLabel")) {
                tip_label = qobject_cast<QLabel*>(widget);
                break;
            }
        }
        QVERIFY(tip_label != nullptr);
        QTextDocument rendered_tip;
        rendered_tip.setHtml(tip_label->text());
        QCOMPARE(rendered_tip.toPlainText(), long_detail);
        QToolTip::hideText();
        QCOMPARE(short_detail_label->text(), short_detail);
        QVERIFY(short_detail_label->toolTip().isEmpty());

        verify_bounds({1600, 900});
        verify_bounds({800, 640});
        // Narrow viewport: toolbar stacks beneath the title instead of overflowing.
        QVERIFY(mod_actions->y() > 0);

        verify_bounds({760, 640});
        verify_bounds({620, 640});
        // Ultra-narrow viewport: ActionBar wraps its third pill onto a second row.
        QVERIFY(browse->mapTo(mod_actions, QPoint(0, 0)).y() >
                add_folder->mapTo(mod_actions, QPoint(0, 0)).y());

        // Resizing back to desktop width restores the single-row header layout.
        verify_bounds({1287, 724});
        QCOMPARE(mod_actions->y(), 0);
        QCOMPARE(add_folder->mapTo(mod_actions, QPoint(0, 0)).y(),
                 browse->mapTo(mod_actions, QPoint(0, 0)).y());

        // Toolbar and trailing row actions remain clickable without scrolling.
        QSignalSpy browse_clicks(browse, &QAbstractButton::clicked);
        QSignalSpy more_clicks(more_button, &QAbstractButton::clicked);
        QTest::mouseClick(browse, Qt::LeftButton);
        QTest::mouseClick(more_button, Qt::LeftButton);
        QCOMPARE(browse_clicks.count(), 1);
        QCOMPARE(more_clicks.count(), 1);

        // Settings search still finds rows by untruncated version ID and literal author text.
        auto* search = page.findChild<QLineEdit*>();
        QVERIFY(search != nullptr);
        search->setText(QStringLiteral("6d7e8f90000000"));
        QCoreApplication::processEvents();
        QVERIFY(long_title_label->isVisible());
        QVERIFY(!short_detail_label->isVisible());
        search->setText(QStringLiteral("<b>SurrogateAuthor</b>"));
        QCoreApplication::processEvents();
        QVERIFY(long_title_label->isVisible());
        QVERIFY(!short_detail_label->isVisible());
    }
};

} // namespace

QTEST_MAIN(SettingsTests)
#include "settings.moc"

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif
