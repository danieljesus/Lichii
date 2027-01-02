// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <httplib.h>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QFontDatabase>
#include <QGlyphRun>
#include <QHBoxLayout>
#include <QHelpEvent>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLockFile>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProgressDialog>
#include <QPushButton>
#include <QRawFont>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalSpy>
#include <QSpinBox>
#include <QTemporaryDir>
#include <QTest>
#include <QTextDocument>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QToolTip>
#include <QVBoxLayout>
#include <SDL3/SDL.h>
#include "common/fs/path_util.h"
#include "common/fs/profile_migration.h"
#include "common/net/net.h"
#include "common/scope_exit.h"
#include <QTextLayout>
#include "common/settings.h"
#include "core/core.h"
#include "core/crypto/ncz_decompressor.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "core/internal_network/network_interface.h"
#include "frontend_common/profile_import.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "input_common/drivers/keyboard.h"
#include "input_common/main.h"
#include "qt_common/render/ncz_cache_notice.h"
#include "lichii/automatic_reports_dialog.h"
#include "lichii/bootmanager.h"
#include "lichii/bug_report_dialog.h"
#include "lichii/bug_report_privacy_dialog.h"
#include "lichii/graphics_start_message.h"
#include "lichii/hotkeys.h"
#include "lichii/multiplayer/host_room.h"
#include "lichii/multiplayer/state.h"
#include "lichii/sent_reports.h"
#include "lichii/unpack_progress.h"
#include "lichii/util/controller_navigation.h"
#include "lichii/configuration/configure_audio.h"
#include "lichii/configuration/configure_filesystem.h"
#include "lichii/configuration/configure_input_advanced.h"
#include "lichii/configuration/configure_input_per_game.h"
#include "lichii/configuration/configure_input_player.h"
#include "lichii/configuration/configure_touch_from_button.h"
#include "lichii/configuration/input_profiles.h"
#include "lichii/configuration/shared_widget.h"
#ifdef HAS_LSFG4
#include "lichii/configuration/lsfg4_panel.h"
#include "lichii/configuration/lsfg4_steam.h"
#include "video_core/frame_gen/lossless_dll.h"
#endif
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/fullscreen_hint.h"
#include "lichii/spotlight/quick_settings.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/widgets.h"
#include "network/network.h"
#include "qt_common/config/qt_config.h"
#include "qt_common/config/shared_translation.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/game_list/game_list_p.h"
#include "tests/qt_text_contrast.h"
#include "lichii/spotlight/theme.h"
#include "lichii/updater/update_dialog.h"

bool MultiplayerState::OnCloseRoom() {
    return true;
}

InputCommon::MouseButton GRenderWindow::QtButtonToMouseButton(Qt::MouseButton) {
    return {};
}

namespace {

struct ProfileTestContext {
    bool Initialize() {
        using namespace Common::FS;
        if (!temp.isValid()) {
            return false;
        }
        const auto root = QDir(temp.path()).filesystemPath();
        if (!std::filesystem::create_directories(root / "config")) {
            return false;
        }
        SetEdenPath(EdenPath::EdenDir, root);
        SetEdenPath(EdenPath::ConfigDir, root / "config");
        ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());
        Settings::SetConfiguringGlobal(true);
        input.Initialize();
        initialized = true;
        return true;
    }

    ~ProfileTestContext() {
        using namespace Common::FS;
        if (initialized) {
            input.Shutdown();
        }
        Settings::SetConfiguringGlobal(configuring_global);
        Settings::RestoreGlobalState(false);
        Settings::values.players = saved;
        SetEdenPath(EdenPath::EdenDir, eden);
        SetEdenPath(EdenPath::ConfigDir, config);
    }

    QTemporaryDir temp;
    const std::filesystem::path eden = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir);
    const std::filesystem::path config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
    const decltype(Settings::values.players) saved = Settings::values.players;
    const bool configuring_global = Settings::IsConfiguringGlobal();
    InputCommon::InputSubsystem input;
    bool initialized = false;
};

QAbstractButton* FindButton(QWidget& parent, const QString& text) {
    for (auto* button : parent.findChildren<QAbstractButton*>()) {
        if (button->isVisible() && (button->text() == text || button->accessibleName() == text)) {
            return button;
        }
    }
    return nullptr;
}

/// A solid NCZ on a slow disk: reading all of it takes at least 1.28 s.
class SlowNcz final : public FileSys::VectorVfsFile {
public:
    static constexpr std::size_t Header = 0x4000;
    static constexpr std::size_t Size = 64 << 20;

    SlowNcz() : FileSys::VectorVfsFile(Make(), "synthetic.ncz") {}

    std::size_t Read(u8* out, std::size_t length, std::size_t offset) const override {
        if (length == 1 << 20) {
            QThread::msleep(20);
        }
        return FileSys::VectorVfsFile::Read(out, length, offset);
    }

private:
    static std::vector<u8> Make() {
        std::vector<u8> out(Header);
        const auto put = [&out](u64 value) {
            for (int i = 0; i < 8; ++i) {
                out.push_back(static_cast<u8>(value >> (i * 8)));
            }
        };
        out.insert(out.end(), {'N', 'C', 'Z', 'S', 'E', 'C', 'T', 'N'});
        for (const u64 value : {u64{1}, u64{Header}, u64{Size}, u64{1}, u64{0}}) {
            put(value);
        }
        out.resize(out.size() + 32);
        // One Zstandard frame of raw blocks, with a 1 MiB window.
        out.insert(out.end(), {0x28, 0xb5, 0x2f, 0xfd, 0x00, 0x50});
        constexpr std::size_t Block = 128 << 10;
        for (std::size_t at = 0; at < Size; at += Block) {
            const u32 head = static_cast<u32>(Block << 3) | (at + Block == Size ? 1 : 0);
            out.insert(out.end(), {static_cast<u8>(head), static_cast<u8>(head >> 8),
                                   static_cast<u8>(head >> 16)});
            out.resize(out.size() + Block, static_cast<u8>(at / Block));
        }
        return out;
    }
};

constexpr const char* ReplyReport = "LR-7K3M-0001";

/// A report server with one report. It answers a reply with `reply` and a question with `known`.
struct ReplyServer {
    ReplyServer() {
        const auto answer = [](httplib::Response& response, int status) {
            response.status = status;
            response.set_content(status == 404 ? R"({"error": {"code": "not_found"}})" : "{}",
                                 "application/json");
        };
        const std::string path = std::string{"/v1/reports/"} + ReplyReport;
        server.Post(path + "/reply", [this, answer](const auto& request, auto& response) {
            std::scoped_lock lock{mutex};
            got.push_back(request.get_header_value("Authorization") + " " + request.body);
            answer(response, reply);
        });
        server.Get(path, [this, answer](const auto&, auto& response) { answer(response, known); });
        const int port = server.bind_to_any_port("127.0.0.1");
        url = "http://127.0.0.1:" + std::to_string(port);
        thread = std::thread{[this] { server.listen_after_bind(); }};
        server.wait_until_ready();
    }
    ~ReplyServer() {
        server.stop();
        thread.join();
    }

    std::vector<std::string> Got() {
        std::scoped_lock lock{mutex};
        return got;
    }

    std::atomic<int> reply{200};
    std::atomic<int> known{200};
    std::string url;

private:
    httplib::Server server;
    std::thread thread;
    std::mutex mutex;
    std::vector<std::string> got;
};

/// Keeps a sent report that has an answer, as the queue does.
void WriteAnsweredReport(const QTemporaryDir& directory, bool automatic, const char* answer) {
    const auto now = QDateTime::currentSecsSinceEpoch();
    nlohmann::json record = {{"version", 1},
                             {"id", ReplyReport},
                             {"key", "made-up-key"},
                             {"bytes", 1},
                             {"sha256", ""},
                             {"queued", now - 86400},
                             {"sent", now - 86400},
                             {"asked", now},
                             {"outcome", {{"status", "in_progress"}, {"answer", answer}}}};
    if (automatic) {
        record["automatic"] = true;
        record["title"] = "Lychee Kart";
        record["summary"] = {{"kind", "crash"}};
    } else {
        record["summary"] = {{"game", {{"title", "Lychee Kart"}}},
                             {"description", "The road is black in the second race"}};
    }
    std::ofstream{directory.filePath(QStringLiteral("report.json")).toStdString()} << record;
}

QLabel* FindLabel(QWidget& parent, const QString& text) {
    for (auto* label : parent.findChildren<QLabel*>()) {
        if (label->isVisible() && label->text() == text) {
            return label;
        }
    }
    return nullptr;
}

class SettingsTests final : public QObject {
    Q_OBJECT

private slots:
    void NczCacheNoticeAtShutdown() {
        Core::System system;
        auto& fs = system.GetFileSystemController();
        enum class Timing { BeforePoll, Queued, Shown, DuringDrain };
        for (const auto timing :
             {Timing::BeforePoll, Timing::Queued, Timing::Shown, Timing::DuringDrain}) {
            QList<u64> received;
            const auto show = [&](u64 size) { received.append(size); };
            {
                NczCacheNotice session;
                if (timing != Timing::DuringDrain) {
                    fs.NoteNczCacheFailure(123);
                }
                if (timing == Timing::Queued || timing == Timing::Shown) {
                    session.Queue(fs.FailedNczCacheSize(), show);
                    QVERIFY(received.isEmpty());
                }
                if (timing == Timing::Shown) {
                    QCoreApplication::processEvents();
                    session.Queue(fs.FailedNczCacheSize(), show);
                    QCOMPARE(received, QList<u64>{123});
                }
                auto stop = std::unique_ptr<QThread>{QThread::create([&] {
                    if (timing == Timing::DuringDrain) {
                        fs.NoteNczCacheFailure(123);
                    }
                    fs.Reset();
                })};
                stop->start();
                QVERIFY(stop->wait());
                QCOMPARE(fs.FailedNczCacheSize(), u64{0});
                if (const u64 pending = session.TakeAfterJoin(fs.TakeStoppedNczCacheSize())) {
                    show(pending);
                }
                QCOMPARE(received, QList<u64>{123});
                QCOMPARE(fs.TakeStoppedNczCacheSize(), u64{0});
            }
            NczCacheNotice next;
            next.Queue(fs.FailedNczCacheSize(), show);
            QCoreApplication::processEvents();
            QCOMPARE(received, QList<u64>{123});
            next.Queue(456, show);
            QCoreApplication::processEvents();
            QCOMPARE(received, (QList<u64>{123, 456}));
            QCOMPARE(next.TakeAfterJoin(456), u64{0});
        }
    }

    void UnpackingKeepsTheWindowAnswering() {
        QWidget window;
        window.show();
        constexpr std::size_t Last = SlowNcz::Header + SlowNcz::Size - 1;
        const auto open = [] {
            return Core::Crypto::DecompressNCZ(std::make_shared<SlowNcz>(), "synthetic.nca");
        };
        u8 byte = 0;
        {
            // Desktops ask the window for an answer, and offer to end Lichii without one.
            QElapsedTimer since_answer;
            qint64 longest = 0;
            QTimer desktop;
            connect(&desktop, &QTimer::timeout, &window,
                    [&] { longest = qMax(longest, since_answer.restart()); });
            const auto file = open();
            QVERIFY(file != nullptr);
            const UnpackProgress unpacking{&window};
            desktop.start(10);
            since_answer.start();
            QCOMPARE(file->Read(&byte, 1, Last), std::size_t{1});
            longest = qMax(longest, since_answer.elapsed());
            QCOMPARE(byte, static_cast<u8>(SlowNcz::Size / (128 << 10) - 1));
            QVERIFY(!unpacking.Cancelled());
            QVERIFY2(longest < 1000, qPrintable(QString::number(longest)));
        }
        QVERIFY(QApplication::activeModalWidget() == nullptr);
        {
            const auto file = open();
            const UnpackProgress unpacking{&window};
            QTimer::singleShot(600, &window, [] {
                auto* const dialog =
                    qobject_cast<QProgressDialog*>(QApplication::activeModalWidget());
                QVERIFY(dialog != nullptr);
                QVERIFY(dialog->value() > 0 && dialog->value() < 100);
                dialog->cancel();
            });
            QCOMPARE(file->Read(&byte, 1, Last), std::size_t{0});
            QVERIFY(unpacking.Cancelled());
            QVERIFY(QApplication::activeModalWidget() == nullptr);
        }
        const auto file = open();
        const UnpackProgress unpacking{&window, [] { return true; }};
        QCOMPARE(file->Read(&byte, 1, Last), std::size_t{0});
        QVERIFY(unpacking.Cancelled());
    }

    void GamepadNavigation() {
        using namespace Common::FS;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const std::filesystem::path root{temp.path().toStdU16String()};
        const auto nand = GetEdenPath(EdenPath::NANDDir);
        const auto sdmc = GetEdenPath(EdenPath::SDMCDir);
        std::filesystem::create_directories(nand);
        std::filesystem::create_directories(sdmc);
        SetEdenPath(EdenPath::NANDDir, root);
        SetEdenPath(EdenPath::SDMCDir, root);
        SCOPE_EXIT {
            SetEdenPath(EdenPath::NANDDir, nand);
            SetEdenPath(EdenPath::SDMCDir, sdmc);
        };
        const bool old = Settings::values.controller_navigation.GetValue();
        Settings::values.controller_navigation = false;
        InputCommon::InputSubsystem input;
        input.Initialize();
        SCOPE_EXIT {
            input.Shutdown();
            Settings::values.controller_navigation = old;
        };
        Core::System system;
        QTimer pump;
        connect(&pump, &QTimer::timeout, &pump, [&] { input.PumpEvents(); });
        pump.start(16);
        ControllerNavigation nav(system.HIDCore());
        QList<ControllerNavAction> actions;
        connect(&nav, &ControllerNavigation::TriggerAction, &nav,
                [&](ControllerNavAction action) { actions.append(action); });
        nav.SetBigPictureEnabled(true, input);
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.vendor_id = 0x054c;
        desc.product_id = 0x0ce6;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        const auto id = SDL_AttachVirtualJoystick(&desc);
        QVERIFY(id);
        auto* joystick = SDL_OpenJoystick(id);
        SCOPE_EXIT {
            SDL_CloseJoystick(joystick);
            SDL_DetachVirtualJoystick(id);
        };
        QVERIFY(joystick);
        input.PumpEvents();
        const auto tap = [&](SDL_GamepadButton button) {
            QVERIFY(SDL_SetJoystickVirtualButton(joystick, button, true));
            input.PumpEvents();
            QVERIFY(SDL_SetJoystickVirtualButton(joystick, button, false));
            input.PumpEvents();
        };
        tap(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
        QVERIFY(SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTY, -26000));
        input.PumpEvents();
        QVERIFY(SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTY, 0));
        input.PumpEvents();
        tap(SDL_GAMEPAD_BUTTON_START);
        tap(SDL_GAMEPAD_BUTTON_EAST);
        tap(SDL_GAMEPAD_BUTTON_SOUTH);
        tap(SDL_GAMEPAD_BUTTON_GUIDE);
        using A = ControllerNavAction;
        const QList<A> expected{A::Right, A::Up, A::Settings, A::Confirm, A::Back, A::Guide};
        QTRY_COMPARE(actions, expected);
        auto* p1 = system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
        p1->SetNpadStyleIndex(Core::HID::NpadStyleIndex::Fullkey);
        const auto device = input.GetGamepadDevice(id);
        const auto mapping = input.GetButtonMappingForDevice(device);
        p1->SetButtonParam(Settings::NativeButton::A, mapping.at(Settings::NativeButton::A));
        actions.clear();
        tap(SDL_GAMEPAD_BUTTON_EAST);
        QTRY_COMPARE(actions, QList<A>{A::Confirm});
        p1->SetButtonParam(Settings::NativeButton::A, mapping.at(Settings::NativeButton::Y));
        actions.clear();
        tap(SDL_GAMEPAD_BUTTON_WEST);
        tap(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
        tap(SDL_GAMEPAD_BUTTON_SOUTH);
        tap(SDL_GAMEPAD_BUTTON_EAST);
        QTRY_COMPARE(actions, (QList<A>{A::Search, A::Down, A::Back, A::Confirm}));
        p1->SetButtonParam(Settings::NativeButton::A, mapping.at(Settings::NativeButton::A));
        using Core::HID::ControllerInputMode;
        system.HIDCore().SetControllerInputMode(ControllerInputMode::Overlay);
        actions.clear();
        QVERIFY(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, true));
        input.PumpEvents();
        QTRY_COMPARE(actions, QList<A>{A::Confirm});
        QVERIFY(!p1->GetNpadButtons().a.Value());
        system.HIDCore().SetControllerInputMode(ControllerInputMode::BigPictureGameplay);
        QVERIFY(!p1->GetNpadButtons().a.Value());
        QVERIFY(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, false));
        input.PumpEvents();
        QVERIFY(!p1->GetNpadButtons().a.Value());
        actions.clear();
        QVERIFY(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, true));
        input.PumpEvents();
        QTRY_COMPARE(actions, QList<A>{A::Confirm});
        QVERIFY(p1->GetNpadButtons().a.Value());
        QVERIFY(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST, false));
        input.PumpEvents();
        system.HIDCore().SetControllerInputMode(ControllerInputMode::Normal);
        nav.SetBigPictureEnabled(false, input);
        tap(SDL_GAMEPAD_BUTTON_START);
        QCoreApplication::processEvents();
        QCOMPARE(actions, QList<A>{A::Confirm});
    }

    void HeldControllerHotkeyFiresOnce() {
        InputCommon::InputSubsystem input;
        input.Initialize();
        SCOPE_EXIT {
            input.Shutdown();
        };
        Core::HID::EmulatedController controller(Core::HID::NpadIdType::Player1);
        const auto bind = [&](Settings::NativeButton::Values button, Qt::Key key) {
            controller.SetButtonParam(
                button, Common::ParamPackage{InputCommon::GenerateKeyboardParam(key)});
        };
        bind(Settings::NativeButton::Screenshot, Qt::Key_P);
        bind(Settings::NativeButton::A, Qt::Key_C);
        ControllerShortcut shortcut(&controller);
        shortcut.SetKey(std::string("Screenshot"));
        QSignalSpy activated(&shortcut, &ControllerShortcut::Activated);
        auto* const keyboard = input.GetKeyboard();

        keyboard->PressKey(Qt::Key_P);
        QCOMPARE(activated.size(), 1);
        for (int i = 0; i < 10; ++i) {
            keyboard->PressKey(Qt::Key_C);
            keyboard->ReleaseKey(Qt::Key_C);
        }
        QCOMPARE(activated.size(), 1);

        keyboard->ReleaseKey(Qt::Key_P);
        keyboard->PressKey(Qt::Key_P);
        QCOMPARE(activated.size(), 2);

        // A hotkey can open the settings, so its button may be released while they are open.
        controller.EnableConfiguration();
        keyboard->ReleaseKey(Qt::Key_P);
        controller.DisableConfiguration();
        keyboard->PressKey(Qt::Key_P);
        QCOMPARE(activated.size(), 3);
        keyboard->ReleaseKey(Qt::Key_P);
    }

    void ControllerHotkeyCombinationRepeatsPerPress() {
        InputCommon::InputSubsystem input;
        input.Initialize();
        SCOPE_EXIT {
            input.Shutdown();
        };
        Core::HID::EmulatedController controller(Core::HID::NpadIdType::Player1);
        const auto bind = [&](Settings::NativeButton::Values button, Qt::Key key) {
            controller.SetButtonParam(
                button, Common::ParamPackage{InputCommon::GenerateKeyboardParam(key)});
        };
        bind(Settings::NativeButton::Home, Qt::Key_H);
        bind(Settings::NativeButton::DUp, Qt::Key_Up);
        bind(Settings::NativeButton::A, Qt::Key_C);
        ControllerShortcut shortcut(&controller);
        shortcut.SetKey(std::string("Home+Dpad_Up"));
        QSignalSpy activated(&shortcut, &ControllerShortcut::Activated);
        auto* const keyboard = input.GetKeyboard();

        // Volume Up: Home stays held and every press of Up counts.
        keyboard->PressKey(Qt::Key_H);
        QCOMPARE(activated.size(), 0);
        for (int i = 1; i <= 3; ++i) {
            keyboard->PressKey(Qt::Key_Up);
            QCOMPARE(activated.size(), i);
            keyboard->PressKey(Qt::Key_C);
            keyboard->ReleaseKey(Qt::Key_C);
            QCOMPARE(activated.size(), i);
            keyboard->ReleaseKey(Qt::Key_Up);
        }
    }

    void UnnamedKeyPressesNoButton() {
        InputCommon::InputSubsystem input;
        input.Initialize();
        SCOPE_EXIT {
            input.Shutdown();
        };
        Core::HID::EmulatedController controller(Core::HID::NpadIdType::Player1);
        // Settings files store the default keyboard binding of Home and Screenshot like this.
        const Common::ParamPackage no_key{"engine:keyboard,code:0,toggle:0"};
        controller.SetButtonParam(Settings::NativeButton::Home, no_key);
        controller.SetButtonParam(Settings::NativeButton::Screenshot, no_key);
        ControllerShortcut shortcut(&controller);
        shortcut.SetKey(std::string("Screenshot"));
        QSignalSpy activated(&shortcut, &ControllerShortcut::Activated);

        // Qt reports a key it has no name for as 0.
        input.GetKeyboard()->PressKey(0);
        QCOMPARE(activated.size(), 0);
        QVERIFY(!controller.GetHomeButtons().home.Value());
    }

    void TouchMappingRefusesUnnamedKey() {
        InputCommon::InputSubsystem input;
        input.Initialize();
        SCOPE_EXIT {
            input.Shutdown();
        };
        const std::vector maps{Settings::TouchFromButtonMap{"default", {}}};
        QWidget parent;
        ConfigureTouchFromButton dialog(&parent, maps, &input);
        dialog.NewBinding({10, 20});
        for (const int key : {0, int{Qt::Key_C}}) {
            QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
            QCoreApplication::sendEvent(&dialog, &press);
        }
        dialog.ApplyConfiguration();
        const auto buttons = dialog.GetMaps().front().buttons;
        QCOMPARE(buttons.size(), std::size_t{1});
        QCOMPARE(Common::ParamPackage{buttons.front()}.Get("code", 0), int{Qt::Key_C});
    }

    void ControlsShowsNoKeyAsNotSet() {
        InputCommon::InputSubsystem input;
        input.Initialize();
        SCOPE_EXIT {
            input.Shutdown();
        };
        auto& players = Settings::values.players.GetValue();
        const auto old_players = players;
        SCOPE_EXIT {
            players = old_players;
        };
        Core::System system;
        auto* const controller =
            system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
        const auto bind = [&](Settings::NativeButton::Values button, int key) {
            controller->SetButtonParam(
                button, Common::ParamPackage{InputCommon::GenerateKeyboardParam(key)});
        };
        bind(Settings::NativeButton::A, Qt::Key_C);
        bind(Settings::NativeButton::Home, 0);
        bind(Settings::NativeButton::Screenshot, 0);

        InputProfiles profiles;
        QWidget parent;
        ConfigureInputPlayer page(&parent, 0, nullptr, &input, &profiles, system.HIDCore(), false);
        const auto label = [&](const char* name) {
            return page.findChild<QPushButton*>(QLatin1String(name))->text();
        };
        QCOMPARE(label("buttonA"), QStringLiteral("C"));
        QCOMPARE(label("buttonHome"), QStringLiteral("[not set]"));
        QCOMPARE(label("buttonScreenshot"), QStringLiteral("[not set]"));
    }

    void ControlsShowsTemporaryControllerAndKeepsSaved() {
        InputCommon::InputSubsystem input;
        input.Initialize();
        auto& players = Settings::values.players.GetValue();
        const auto old_players = players;
        SCOPE_EXIT {
            input.Shutdown();
            players = old_players;
        };
        constexpr auto A = Settings::NativeButton::A;
        const auto saved = InputCommon::GenerateKeyboardParam(Qt::Key_C);
        players[0].buttons[A] = saved;
        Core::System system;
        auto* const controller =
            system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
        controller->ReloadFromSettings();
        Core::HID::ButtonParams buttons;
        buttons[A] = Common::ParamPackage{InputCommon::GenerateKeyboardParam(Qt::Key_J)};
        controller->SetTemporaryInputParams(buttons, {}, {});

        InputProfiles profiles;
        QWidget parent;
        ConfigureInputPlayer page(&parent, 0, nullptr, &input, &profiles, system.HIDCore(), false);
        QCOMPARE(page.findChild<QPushButton*>(QStringLiteral("buttonA"))->text(),
                 QStringLiteral("J"));
        page.ApplyConfiguration();
        QCOMPARE(players[0].buttons[A], saved);
        controller->SetButtonParam(
            A, Common::ParamPackage{InputCommon::GenerateKeyboardParam(Qt::Key_K)});
        page.ApplyConfiguration();
        QCOMPARE(Common::ParamPackage{players[0].buttons[A]}.Get("code", 0), int{Qt::Key_K});
    }

    void ControlsRemembersSelectedProfile_data() {
        QTest::addColumn<bool>("running");
        QTest::newRow("stopped") << false;
        QTest::newRow("running") << true;
    }

    void ControlsRemembersSelectedProfile() {
        QFETCH(bool, running);
        ProfileTestContext context;
        QVERIFY(context.Initialize());
        auto& players = Settings::values.players;
        auto& input = context.input;
        Core::System system;
        QtConfig global;
        InputProfiles profiles;
        auto& button = players.GetValue(true)[0].buttons[Settings::NativeButton::A];
        button = InputCommon::GenerateKeyboardParam(Qt::Key_C);
        QVERIFY(profiles.CreateProfile("Custom", 0));
        button = InputCommon::GenerateKeyboardParam(Qt::Key_D);
        QVERIFY(profiles.CreateProfile("Other", 0));
        global.SaveAllValues();
        if (running) {
            QtConfig game{"game", Config::ConfigType::PerGameConfig};
            QVERIFY(!players.UsingGlobal());
        }
        system.HIDCore().ReloadInputDevices();
        {
            ConfigureInputPlayer page(nullptr, 0, nullptr, &input, &profiles, system.HIDCore(),
                                      running);
            auto* combo = page.findChild<QComboBox*>(QStringLiteral("comboProfiles"));
            QVERIFY(combo);
            QCOMPARE(combo->currentIndex(), -1);
            Spotlight::SettingsPage::SetComboIndex(combo, 0);
            QCOMPARE(combo->currentText(), QStringLiteral("Custom"));
            page.UpdateInputProfiles();
            QCOMPARE(combo->currentText(), QStringLiteral("Custom"));
            QVERIFY(players.GetValue(true)[0].profile_name.empty());
            players.SetGlobal(true);
            page.ApplyConfiguration();
            players.SetGlobal(!running);
            global.SaveAllValues();
        }
        players.GetValue()[0] = {};
        QtConfig reloaded;
        QCOMPARE(Common::ParamPackage{button}.Get("code", 0), int{Qt::Key_C});
        system.HIDCore().ReloadInputDevices();
        {
            ConfigureInputPlayer reopened(nullptr, 0, nullptr, &input, &profiles, system.HIDCore(),
                                          running);
            auto* combo = reopened.findChild<QComboBox*>(QStringLiteral("comboProfiles"));
            QVERIFY(combo);
            QCOMPARE(combo->currentText(), QStringLiteral("Custom"));
            Spotlight::SettingsPage::SetComboIndex(combo, 1);
            QCOMPARE(combo->currentText(), QStringLiteral("Other"));
            reopened.RestoreConfiguration();
            QCOMPARE(players.GetValue()[0].profile_name, std::string{"Custom"});
            QCOMPARE(Common::ParamPackage{button}.Get("code", 0), int{Qt::Key_C});
        }

        Settings::SetConfiguringGlobal(false);
        {
            QtConfig game{"game", Config::ConfigType::PerGameConfig};
            ConfigureInputPerGame page(system, &game);
            auto* combo = page.ProfileComboBoxes()[0];
            QCOMPARE(combo->currentIndex(), 0);
            Spotlight::SettingsPage::SetComboIndex(combo, combo->findText(QStringLiteral("Other")));
            page.ApplyConfiguration();
            game.SaveAllValues();
        }
        Settings::RestoreGlobalState(running);
        system.HIDCore().ReloadInputDevices();
        auto* controller = system.HIDCore().GetEmulatedControllerByIndex(0);
        QCOMPARE(controller->GetButtonParam(Settings::NativeButton::A).Get("code", 0),
                 int(running ? Qt::Key_D : Qt::Key_C));
        QCOMPARE(players.GetValue(true)[0].profile_name, std::string{"Custom"});
        {
            QtConfig game{"game", Config::ConfigType::PerGameConfig};
            ConfigureInputPerGame reopened(system, &game);
            QCOMPARE(reopened.ProfileComboBoxes()[0]->currentText(), QStringLiteral("Other"));
        }
        Settings::RestoreGlobalState(running);
        QCOMPARE(controller->GetButtonParam(Settings::NativeButton::A).Get("code", 0),
                 int(running ? Qt::Key_D : Qt::Key_C));
    }

    void GlobalControlsPreserveUneditedGameBindings() {
        ProfileTestContext context;
        QVERIFY(context.Initialize());
        auto& players = Settings::values.players;
        auto& input = context.input;
        Core::System system;
        QtConfig global;
        InputProfiles profiles;
        auto& defaults = players.GetValue(true);
        constexpr auto a = Settings::NativeButton::A;
        constexpr auto b = Settings::NativeButton::B;
        defaults[0].buttons[a] = InputCommon::GenerateKeyboardParam(Qt::Key_E);
        defaults[0].buttons[b] = InputCommon::GenerateKeyboardParam(Qt::Key_F);
        const auto stick = defaults[0].analogs[0];
        const auto motion = defaults[0].motions[0];
        defaults[1].buttons[a] = InputCommon::GenerateKeyboardParam(Qt::Key_G);
        defaults[1].connected = true;
        QVERIFY(profiles.CreateProfile("Named", 0));
        global.SaveAllValues();
        {
            QtConfig game{"game", Config::ConfigType::PerGameConfig};
            auto& first = players.GetValue()[0];
            first.profile_name = "Named";
            first.buttons[a] = InputCommon::GenerateKeyboardParam(Qt::Key_H);
            first.buttons[b] = InputCommon::GenerateKeyboardParam(Qt::Key_I);
            first.analogs[0] = InputCommon::GenerateAnalogParamFromKeys(
                Qt::Key_I, Qt::Key_K, Qt::Key_J, Qt::Key_L, Qt::Key_Control, 0.3f);
            first.motions[0] = InputCommon::GenerateKeyboardParam(Qt::Key_M);
            game.SaveAllValues();
        }
        system.HIDCore().ReloadInputDevices();
        auto* p1 = system.HIDCore().GetEmulatedControllerByIndex(0);
        auto* p2 = system.HIDCore().GetEmulatedControllerByIndex(1);
        const auto code = [](const std::string& binding) {
            return Common::ParamPackage{binding}.Get("code", 0);
        };
        for (int visit = 0; visit < 4; ++visit) {
            ConfigureInputPlayer first(nullptr, 0, nullptr, &input, &profiles, system.HIDCore(),
                                       true);
            ConfigureInputPlayer second(nullptr, 1, nullptr, &input, &profiles, system.HIDCore(),
                                        true);
            if (visit == 1 || visit == 2) {
                p1->SetButtonParam(
                    a, Common::ParamPackage{InputCommon::GenerateKeyboardParam(Qt::Key_J)});
                p2->SetButtonParam(
                    a, Common::ParamPackage{InputCommon::GenerateKeyboardParam(Qt::Key_U)});
            }
            if (visit == 1) {
                first.RestoreConfiguration();
                second.RestoreConfiguration();
            } else {
                first.ApplyConfiguration();
                second.ApplyConfiguration();
                defaults[0].vibration_strength = 78;
                global.SaveAllValues();
            }
            QCOMPARE(code(defaults[0].buttons[a]), int(visit < 2 ? Qt::Key_E : Qt::Key_J));
            QCOMPARE(code(defaults[0].buttons[b]), int{Qt::Key_F});
            QCOMPARE(defaults[0].analogs[0], stick);
            QCOMPARE(defaults[0].motions[0], motion);
            QCOMPARE(code(defaults[1].buttons[a]), int(visit < 2 ? Qt::Key_G : Qt::Key_U));
            QCOMPARE(p1->GetButtonParam(a).Get("code", 0), int(visit < 2 ? Qt::Key_H : Qt::Key_J));
            QCOMPARE(p1->GetButtonParam(b).Get("code", 0), int{Qt::Key_I});
            QCOMPARE(p2->GetButtonParam(a).Get("code", 0), int(visit < 2 ? Qt::Key_G : Qt::Key_U));
            QCOMPARE(players.GetValue()[0].vibration_strength, 78);
            QCOMPARE(players.GetValue()[0].profile_name, std::string{"Named"});
        }
        Settings::RestoreGlobalState(false);
        system.HIDCore().ReloadInputDevices();
        QCOMPARE(p1->GetButtonParam(b).Get("code", 0), int{Qt::Key_F});
        QtConfig reloaded;
        QCOMPARE(code(defaults[0].buttons[a]), int{Qt::Key_J});
        QCOMPARE(code(defaults[0].buttons[b]), int{Qt::Key_F});
        QCOMPARE(code(defaults[1].buttons[a]), int{Qt::Key_U});
        QtConfig game{"game", Config::ConfigType::PerGameConfig};
        QCOMPARE(code(players.GetValue()[0].buttons[a]), int{Qt::Key_H});
        QCOMPARE(code(players.GetValue()[0].buttons[b]), int{Qt::Key_I});
        QCOMPARE(code(players.GetValue()[1].buttons[a]), int{Qt::Key_U});
    }

    void NamedGameProfileApply_data() {
        QTest::addColumn<bool>("handheld");
        QTest::addColumn<bool>("select_profile");
        QTest::newRow("handheld untouched") << true << false;
        QTest::newRow("handheld selection") << true << true;
        QTest::newRow("player one selection") << false << true;
    }

    void NamedGameProfileApply() {
        QFETCH(bool, handheld);
        QFETCH(bool, select_profile);
        ProfileTestContext context;
        QVERIFY(context.Initialize());
        auto& players = Settings::values.players;
        Core::System system;
        QtConfig global;
        InputProfiles profiles;
        constexpr auto a = Settings::NativeButton::A;
        const auto code = [&](std::size_t index) {
            return Common::ParamPackage{players.GetValue(true)[index].buttons[a]}.Get("code", 0);
        };
        auto& first = players.GetValue(true)[0];
        first.buttons[a] = InputCommon::GenerateKeyboardParam(Qt::Key_J);
        QVERIFY(profiles.CreateProfile("Chosen", 0));
        first.buttons[a] = InputCommon::GenerateKeyboardParam(Qt::Key_H);
        QVERIFY(profiles.CreateProfile("Title", 0));
        first.buttons[a] = InputCommon::GenerateKeyboardParam(Qt::Key_E);
        first.connected = true;
        first.controller_type = Settings::ControllerType::ProController;
        auto& portable = players.GetValue(true)[8];
        portable.connected = false;
        portable.buttons[a] = InputCommon::GenerateKeyboardParam(Qt::Key_F);
        global.SaveAllValues();
        {
            QtConfig game{"game", Config::ConfigType::PerGameConfig};
            auto& live = players.GetValue()[0];
            live.profile_name = "Title";
            live.buttons[a] = InputCommon::GenerateKeyboardParam(Qt::Key_H);
            if (handheld) {
                live.controller_type = Settings::ControllerType::Handheld;
                players.GetValue()[8] = live;
            }
            game.SaveAllValues();
        }
        system.HIDCore().ReloadInputDevices();
        for (int visit = 0; visit < 2; ++visit) {
            ConfigureInputPlayer page(nullptr, 0, nullptr, &context.input, &profiles,
                                      system.HIDCore(), true);
            auto* combo = page.findChild<QComboBox*>(QStringLiteral("comboProfiles"));
            QVERIFY(combo);
            QCOMPARE(combo->currentText(), select_profile && visit == 1 ? QStringLiteral("Chosen")
                                                                       : QStringLiteral("Title"));
            if (select_profile && visit == 0) {
                const int chosen = combo->findText(QStringLiteral("Chosen"));
                Spotlight::SettingsPage::SetComboIndex(combo, chosen);
            }
            page.ApplyConfiguration();
            page.ApplyConfiguration();
            global.SaveAllValues();
            QCOMPARE(code(0), int(select_profile && !handheld ? Qt::Key_J : Qt::Key_E));
            QCOMPARE(code(8), int(select_profile && handheld ? Qt::Key_J : Qt::Key_F));
            if (!select_profile) {
                QVERIFY(first.connected);
                QVERIFY(!portable.connected);
                QCOMPARE(first.controller_type, Settings::ControllerType::ProController);
                if (visit == 1) {
                    auto* type = page.findChild<QComboBox*>(QStringLiteral("comboControllerType"));
                    QVERIFY(type);
                    const int pro = type->findText(QStringLiteral("Pro Controller"));
                    QVERIFY(pro >= 0);
                    type->setCurrentIndex(pro);
                    page.ApplyConfiguration();
                    QVERIFY(first.connected);
                    QVERIFY(!portable.connected);
                    QCOMPARE(first.controller_type, Settings::ControllerType::ProController);
                    page.ConnectPlayer(false);
                    page.ApplyConfiguration();
                    QVERIFY(!first.connected);
                    QVERIFY(!portable.connected);
                }
            } else if (visit == 1) {
                auto* save = page.findChild<QPushButton*>(QStringLiteral("buttonProfilesSave"));
                QVERIFY(save);
                save->click();
                QVERIFY(profiles.LoadProfile("Title", 1));
                const auto& saved = players.GetValue()[1].buttons[a];
                QCOMPARE(Common::ParamPackage{saved}.Get("code", 0), int{Qt::Key_H});
            }
        }
        Settings::RestoreGlobalState(false);
        QtConfig game{"game", Config::ConfigType::PerGameConfig};
        QCOMPARE(players.GetValue()[0].profile_name, std::string{"Title"});
    }

    void NamedPlayerTwoStyleDoesNotChangeGlobalConnection() {
        ProfileTestContext context;
        QVERIFY(context.Initialize());
        auto& players = Settings::values.players;
        Core::System system;
        QtConfig global;
        InputProfiles profiles;
        auto& second = players.GetValue(true)[1];
        second.connected = false;
        second.controller_type = Settings::ControllerType::DualJoyconDetached;
        QVERIFY(profiles.CreateProfile("Title", 1));
        global.SaveAllValues();
        QtConfig game{"game", Config::ConfigType::PerGameConfig};
        auto& live = players.GetValue()[1];
        live.profile_name = "Title";
        live.connected = true;
        system.HIDCore().ReloadInputDevices();
        ConfigureInputPlayer page(nullptr, 1, nullptr, &context.input, &profiles,
                                  system.HIDCore(), true);
        auto* type = page.findChild<QComboBox*>(QStringLiteral("comboControllerType"));
        QVERIFY(type);
        const int pro = type->findText(QStringLiteral("Pro Controller"));
        QVERIFY(pro >= 0);
        type->setCurrentIndex(pro);
        page.ApplyConfiguration();
        global.SaveAllValues();
        QCOMPARE(second.controller_type, Settings::ControllerType::ProController);
        QVERIFY(live.connected);
        QVERIFY(!second.connected);
    }

    void SaveProfileKeepsCancelBaseline_data() {
        QTest::addColumn<bool>("handheld");
        QTest::newRow("player one") << false;
        QTest::newRow("handheld") << true;
    }

    void SaveProfileKeepsCancelBaseline() {
        QFETCH(bool, handheld);
        ProfileTestContext context;
        QVERIFY(context.Initialize());
        auto& players = Settings::values.players;
        auto& input = context.input;
        Core::System system;
        QtConfig global;
        InputProfiles profiles;
        constexpr auto a = Settings::NativeButton::A;
        auto& first = players.GetValue()[0];
        first.buttons[a] = InputCommon::GenerateKeyboardParam(Qt::Key_J);
        first.controller_type = Settings::ControllerType::LeftJoycon;
        QVERIFY(profiles.CreateProfile("Preview", 0));
        first.connected = !handheld;
        first.controller_type = Settings::ControllerType::ProController;
        auto& active = players.GetValue()[handheld ? 8 : 0];
        if (handheld) {
            active.connected = true;
            active.controller_type = Settings::ControllerType::Handheld;
        }
        active.buttons[a] = InputCommon::GenerateKeyboardParam(Qt::Key_E);
        system.HIDCore().ReloadInputDevices();
        auto* pad = system.HIDCore().GetEmulatedControllerByIndex(handheld ? 8 : 0);
        ConfigureInputPlayer page(nullptr, 0, nullptr, &input, &profiles, system.HIDCore(), false);
        auto* combo = page.findChild<QComboBox*>(QStringLiteral("comboProfiles"));
        auto* save = page.findChild<QPushButton*>(QStringLiteral("buttonProfilesSave"));
        QVERIFY(combo && save);
        Spotlight::SettingsPage::SetComboIndex(combo, 0);
        QCOMPARE(pad->GetButtonParam(a).Get("code", 0), int{Qt::Key_J});
        if (handheld) {
            QCOMPARE(pad->GetNpadStyleIndex(true), Core::HID::NpadStyleIndex::Handheld);
        }
        save->click();
        page.RestoreConfiguration();
        QCOMPARE(pad->GetButtonParam(a).Get("code", 0), int{Qt::Key_E});
        QVERIFY(first.profile_name.empty());
    }

    void ProfileNameStaysWithItsBindings_data() {
        QTest::addColumn<bool>("handheld");
        QTest::addColumn<bool>("apply_first");
        QTest::newRow("handheld to player one") << true << false;
        QTest::newRow("handheld to player one, applied") << true << true;
        QTest::newRow("player one to handheld") << false << false;
        QTest::newRow("player one to handheld, applied") << false << true;
    }

    void ProfileNameStaysWithItsBindings() {
        QFETCH(bool, handheld);
        QFETCH(bool, apply_first);
        ProfileTestContext context;
        QVERIFY(context.Initialize());
        auto& players = Settings::values.players.GetValue();
        Core::System system;
        InputProfiles profiles;
        constexpr auto a = Settings::NativeButton::A;
        const std::size_t from = handheld ? 8 : 0;
        const std::size_t to = handheld ? 0 : 8;
        players[0].controller_type = Settings::ControllerType::ProController;
        players[0].buttons[a] = InputCommon::GenerateKeyboardParam(Qt::Key_J);
        QVERIFY(profiles.CreateProfile("Chosen", 0));
        players[0].buttons[a] = InputCommon::GenerateKeyboardParam(Qt::Key_H);
        QVERIFY(profiles.CreateProfile("Old", 0));
        players[0].profile_name = "Old";
        players[to].buttons[a] = InputCommon::GenerateKeyboardParam(Qt::Key_E);
        players[from].connected = true;
        players[to].connected = false;
        players[8].controller_type = Settings::ControllerType::Handheld;
        system.HIDCore().ReloadInputDevices();
        ConfigureInputPlayer page(nullptr, 0, nullptr, &context.input, &profiles, system.HIDCore(),
                                  false);
        auto* combo = page.findChild<QComboBox*>(QStringLiteral("comboProfiles"));
        auto* type = page.findChild<QComboBox*>(QStringLiteral("comboControllerType"));
        QVERIFY(combo && type);
        Spotlight::SettingsPage::SetComboIndex(combo, combo->findText(QStringLiteral("Chosen")));
        if (apply_first) {
            page.ApplyConfiguration();
            QCOMPARE(players[0].profile_name, std::string{"Chosen"});
        }
        const int other =
            type->findText(handheld ? QStringLiteral("Pro Controller") : QStringLiteral("Handheld"));
        QVERIFY(other >= 0);
        type->setCurrentIndex(other);
        page.ApplyConfiguration();
        const auto code = [&](std::size_t index) {
            return Common::ParamPackage{players[index].buttons[a]}.Get("code", 0);
        };
        QCOMPARE(code(from), int{Qt::Key_J});
        QCOMPARE(code(to), int{Qt::Key_E});
        QVERIFY(players[0].profile_name.empty());
        ConfigureInputPlayer reopened(nullptr, 0, nullptr, &context.input, &profiles,
                                      system.HIDCore(), false);
        combo = reopened.findChild<QComboBox*>(QStringLiteral("comboProfiles"));
        QVERIFY(combo);
        QCOMPARE(combo->currentIndex(), -1);
    }

    void SavingProfileKeepsTemporaryController() {
        using namespace Common::FS;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto old_config = GetEdenPath(EdenPath::ConfigDir);
        SetEdenPath(EdenPath::ConfigDir, QDir(temp.path()).filesystemPath());
        InputCommon::InputSubsystem input;
        input.Initialize();
        auto& players = Settings::values.players.GetValue();
        const auto old_players = players;
        SCOPE_EXIT {
            input.Shutdown();
            players = old_players;
            SetEdenPath(EdenPath::ConfigDir, old_config);
        };
        constexpr auto A = Settings::NativeButton::A;
        players[0].buttons[A] = InputCommon::GenerateKeyboardParam(Qt::Key_C);
        InputProfiles profiles;
        QVERIFY(profiles.CreateProfile("Pad", 0));
        players[0].profile_name = "Pad";
        Core::System system;
        auto* const controller =
            system.HIDCore().GetEmulatedController(Core::HID::NpadIdType::Player1);
        controller->ReloadFromSettings();
        Core::HID::ButtonParams buttons;
        buttons[A] = Common::ParamPackage{InputCommon::GenerateKeyboardParam(Qt::Key_J)};
        controller->SetTemporaryInputParams(buttons, {}, {});

        QWidget parent;
        ConfigureInputPlayer page(&parent, 0, nullptr, &input, &profiles, system.HIDCore(), false);
        auto* const save = page.findChild<QPushButton*>(QStringLiteral("buttonProfilesSave"));
        QVERIFY(save);
        save->click();
        QVERIFY(profiles.LoadProfile("Pad", 1));
        QCOMPARE(Common::ParamPackage{players[1].buttons[A]}.Get("code", 0), int{Qt::Key_J});
    }

    void MousePanningUsesPendingMouseMode_data() {
        QTest::addColumn<bool>("pending_mouse");
        QTest::newRow("disable emulated mouse") << false;
        QTest::newRow("enable emulated mouse") << true;
    }

    void MousePanningUsesPendingMouseMode() {
        QFETCH(bool, pending_mouse);
        auto& values = Settings::values;
        const auto players = values.players.GetValue();
        const bool mouse = values.mouse_enabled.GetValue();
        const bool panning = values.mouse_panning.GetValue();
        InputCommon::InputSubsystem input;
        input.Initialize();
        SCOPE_EXIT {
            input.Shutdown();
            values.players.GetValue() = players;
            values.mouse_enabled = mouse;
            values.mouse_panning = panning;
        };
        values.mouse_enabled = !pending_mouse;
        values.mouse_panning = false;
        Core::System system;
        InputProfiles profiles;
        ConfigureInputAdvanced advanced(system.HIDCore());
        ConfigureInputPlayer player(nullptr, 0, nullptr, &input, &profiles, system.HIDCore(), false);
        player.BindMousePanning(advanced);
        auto* toggle = advanced.findChild<QCheckBox*>(QStringLiteral("mouse_enabled"));
        auto* configure = player.findChild<QPushButton*>(QStringLiteral("mousePanningButton"));
        QVERIFY(toggle && configure);
        toggle->click();
        QCOMPARE(toggle->isChecked(), pending_mouse);
        bool warned = false;
        bool accepted = false;
        QTimer::singleShot(0, &player, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            QVERIFY(dialog);
            SCOPE_EXIT {
                if (dialog->isVisible()) {
                    dialog->reject();
                }
            };
            auto* enable = dialog->findChild<QAbstractButton*>(QStringLiteral("enable"));
            auto* buttons = dialog->findChild<QDialogButtonBox*>();
            QVERIFY(enable && buttons);
            enable->click();
            QTimer::singleShot(0, dialog, [&] {
                if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                    warned = true;
                    box->accept();
                }
            });
            buttons->button(QDialogButtonBox::Save)->click();
            accepted = dialog->result() == QDialog::Accepted;
        });
        configure->click();
        QCOMPARE(warned, pending_mouse);
        QCOMPARE(accepted, !pending_mouse);
        QCOMPARE(values.mouse_panning.GetValue(), !pending_mouse);
        QCOMPARE(values.mouse_enabled.GetValue(), !pending_mouse);
    }

    void BigPictureDefaults() {
        QVERIFY(!UISettings::values.big_picture_mode.GetDefault());
        const auto& hotkeys = UISettings::default_hotkeys;
        const auto menu = std::ranges::find(hotkeys, "In-game Menu", &UISettings::Shortcut::name);
        QVERIFY(menu != hotkeys.end());
        QCOMPARE(menu->shortcut.keyseq, std::string("Ctrl+G"));
        QVERIFY(menu->shortcut.controller_keyseq.empty());
        const auto toggle =
            std::ranges::find(hotkeys, "Toggle Big Picture Mode", &UISettings::Shortcut::name);
        QVERIFY(toggle != hotkeys.end());
        QVERIFY(toggle->shortcut.keyseq.empty());
        QVERIFY(toggle->shortcut.controller_keyseq.empty());
    }

    void FrameGeneratorProfileRoundTrip() {
        using Type = Settings::FrameGenType;
        auto& setting = Settings::values.frame_gen_type;
        const auto original = setting.GetValue(true);
        const bool global = setting.UsingGlobal();
        const bool configuring = Settings::IsConfiguringGlobal();
        Settings::SetConfiguringGlobal(true);
        setting.SetGlobal(true);
        SCOPE_EXIT {
            setting.SetValue(original);
            setting.SetGlobal(global);
            Settings::SetConfiguringGlobal(configuring);
        };
        setting.SetValue(Type::Lsfg4);
        QWidget source;
        ConfigurationShared::Builder builder(&source, true);
        std::vector<std::function<void(bool)>> apply;
        auto* widget = builder.BuildWidget(&setting, apply);
        QVERIFY(widget && widget->combobox);
        auto* combo = widget->combobox;
        const int legacy = combo->findData(static_cast<u32>(Type::Lsfg));
        QVERIFY(legacy >= 0);
        const int lsfg4 = combo->findData(static_cast<u32>(Type::Lsfg4));
#ifdef HAS_LSFG4
        QVERIFY(lsfg4 >= 0);
        QCOMPARE(combo->currentIndex(), lsfg4);
#else
        QCOMPARE(lsfg4, -1);
        QCOMPARE(combo->currentData().toUInt(), static_cast<u32>(setting.GetDefault()));
#endif
        QCOMPARE(apply.size(), 1U);
        apply.front()(false);
        QCOMPARE(setting.GetValue(), Type::Lsfg4);
        combo->setCurrentIndex(legacy);
        combo->activated(legacy);
        apply.front()(false);
        QCOMPARE(setting.GetValue(), Type::Lsfg);
    }

#ifdef HAS_LSFG4
    void Lsfg4SteamLibraries() {
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const QString path = QDir(temp.path()).canonicalPath();
        QVERIFY(!path.isEmpty());
        const QDir base(path);
        const QString client = base.filePath(QStringLiteral("Steam"));
        const QString modern = base.filePath(QStringLiteral("游戏 Library"));
        const QString legacy = base.filePath(QStringLiteral("Legacy"));
        const QString ignored = base.filePath(QStringLiteral("Ignored"));
        const QString folder = QStringLiteral("/steamapps/common/Lossless Scaling");
        const QString model = folder + QStringLiteral("/Lossless.dll");
        for (const QString& root : {client, modern, legacy, ignored}) {
            QVERIFY(QDir().mkpath(root + folder));
            QFile dll(root + model);
            QVERIFY(dll.open(QIODevice::WriteOnly));
        }

        const auto escape = [](const QString& root) {
            QString native = QDir::toNativeSeparators(root);
            return native.replace(QStringLiteral("\\"), QStringLiteral("\\\\"));
        };
        const QByteArray data = QStringLiteral(R"vdf("LibraryFolders"
        {
            "0" { "path" "%1" "apps" { "123" "%3" } }
            "1" "%2"
            "2" { "path" "%1" }
            // "3" "%3"
            "4" { "path" "%3/../Ignored" }
        })vdf")
                                    .arg(escape(modern), escape(legacy), escape(ignored))
                                    .toUtf8();
        QFile vdf(client + QStringLiteral("/steamapps/libraryfolders.vdf"));
        QVERIFY(vdf.open(QIODevice::WriteOnly));
        QCOMPARE(vdf.write(data), data.size());
        vdf.close();

        const QStringList expected{client + model, modern + model, legacy + model};
        QCOMPARE(Lsfg4::FindSteamModels({client, client}), expected);
    }

    void Lsfg4ModelFiles() {
        using namespace VideoCore::FrameGen;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QFile file(temp.filePath(QStringLiteral("Lossless.dll")));
        const auto path = QFileInfo(file).filesystemFilePath();
        std::vector<u8> bytes;
        LosslessModels models{true, true, true, true, true};
        QCOMPARE(ReadLosslessModels(path, bytes, models), LosslessStatus::NotInstalled);
        QVERIFY(!models.needs_translation_without_fp16);
        QVERIFY(!models.classic && !models.lsfg4 && !models.native_fp16 && !models.fp16_only);
        QCOMPARE(ReadLsfg4Model(path, bytes), LosslessStatus::NotInstalled);
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("MZ not a model"), 14);
        file.close();
        QCOMPARE(ReadLsfg4Model(path, bytes), LosslessStatus::MissingShaders);
        QCOMPARE(ReadLosslessModels(path, bytes, models), LosslessStatus::MissingShaders);
        QVERIFY(!models.needs_translation_without_fp16);
        QVERIFY(!models.classic && !models.lsfg4 && !models.native_fp16 && !models.fp16_only);
        QVERIFY(file.resize(129 * 1024 * 1024));
        QCOMPARE(ReadLsfg4Model(path, bytes), LosslessStatus::FileTooLarge);
        QCOMPARE(ReadLosslessModels(path, bytes, models), LosslessStatus::FileTooLarge);
    }

    void Lsfg4DialogStatus_data() {
        QTest::addColumn<bool>("big_picture");
        QTest::newRow("desktop") << false;
        QTest::newRow("controller") << true;
    }

    void Lsfg4DialogStatus() {
        QFETCH(bool, big_picture);
        using namespace Common::FS;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto original = GetEdenPath(EdenPath::LosslessDir);
        const bool old_big_picture = Spotlight::IsBigPictureActive();
        SCOPE_EXIT {
            SetEdenPath(EdenPath::LosslessDir, original);
            Spotlight::SetBigPictureActive(old_big_picture);
        };
        SetEdenPath(EdenPath::LosslessDir, QDir(temp.path()).filesystemPath());
        Spotlight::SetBigPictureActive(big_picture);
        const auto path = QFileInfo(VideoCore::FrameGen::GetLosslessDllPath()).filePath();
        QLockFile other_import(path + QStringLiteral(".lock"));
        QVERIFY(other_import.tryLock());
        QWidget parent;
        QTimer::singleShot(0, &parent, [&] {
            auto* dialog = parent.findChild<QDialog*>();
            QVERIFY(dialog);
            SCOPE_EXIT {
                dialog->reject();
            };
            auto* notice = dialog->findChild<QWidget*>(QStringLiteral("graphicsPanelNotice"));
            QVERIFY(notice && notice->isVisible());
            for (auto* label : notice->findChildren<QLabel*>()) {
                if (label->wordWrap()) {
                    label->setText(
                        QStringLiteral("An import failed. Please try again. ").repeated(12));
                    const int needed = label->heightForWidth(label->width());
                    QTRY_VERIFY_WITH_TIMEOUT(label->height() >= needed, 250);
                    dialog->setMaximumHeight(350);
                    auto* scroll = dialog->findChild<QScrollArea*>();
                    QVERIFY(scroll);
                    QTRY_VERIFY(scroll->verticalScrollBar()->maximum() > 0);
                    QTRY_VERIFY(label->height() >= label->heightForWidth(label->width()));
                    auto* close = FindButton(*dialog, QStringLiteral("Close"));
                    QVERIFY(close && close->isVisible() && !scroll->isAncestorOf(close));
                    const auto center = close->mapTo(dialog, close->rect().center());
                    QVERIFY(dialog->rect().contains(center));
                    return;
                }
            }
            QFAIL("Missing status text");
        });
        Lsfg4Panel::OpenDialog(&parent);
    }

    void Lsfg4Import_data() {
        QTest::addColumn<bool>("per_game");
        QTest::newRow("global") << false;
        QTest::newRow("per-game") << true;
    }

    // Opt in locally with a licensed Steam installation. Never write to the real user directory.
    void Lsfg4Import() {
        QFETCH(bool, per_game);
        if (!qEnvironmentVariableIsSet("LICHII_TEST_LSFG4_STEAM")) {
            QSKIP("Requires a local Steam copy of Lossless Scaling with both models");
        }
        using namespace Common::FS;
        using namespace VideoCore::FrameGen;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const auto original = GetEdenPath(EdenPath::LosslessDir);
        // Keep the files used by Browse outside the watched model directory.
        QDir root(temp.filePath(QStringLiteral("user")));
        QVERIFY(root.mkpath(QStringLiteral("lossless")));
        const auto dir = QDir(root.filePath(QStringLiteral("lossless"))).filesystemPath();
        const bool native_disabled = QApplication::testAttribute(Qt::AA_DontUseNativeDialogs);
        const bool global = Settings::IsConfiguringGlobal();
        SCOPE_EXIT {
            SetEdenPath(EdenPath::LosslessDir, original);
            QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, native_disabled);
            Settings::SetConfiguringGlobal(global);
        };
        SetEdenPath(EdenPath::LosslessDir, dir);
        QCOMPARE(GetLosslessDllPath().parent_path(), dir);
        QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
        Settings::SetConfiguringGlobal(!per_game);
        QWidget source;
        ConfigurationShared::Builder builder(&source, true);
        std::vector<std::function<void(bool)>> apply;
        auto* enabled = builder.BuildWidget(&Settings::values.frame_gen, apply);
        auto* type = builder.BuildWidget(&Settings::values.frame_gen_type, apply);
        auto* hdr = builder.BuildWidget(&Settings::values.hdr_mode, apply);
        QVERIFY(enabled && enabled->checkbox && type && type->combobox && hdr && hdr->combobox);
        enabled->checkbox->setChecked(true);
        const auto initial =
            per_game ? Settings::FrameGenType::Lsfg : Settings::FrameGenType::Lsfg4;
        type->combobox->setCurrentIndex(type->combobox->findData(static_cast<u32>(initial)));
        hdr->combobox->setCurrentIndex(
            hdr->combobox->findData(static_cast<u32>(Settings::HdrMode::Off)));
        Spotlight::SettingsPage page(nullptr, per_game);
        const int category =
            page.AddCategory(QStringLiteral("Graphics"), {}, QStringLiteral("gear"), Qt::magenta);
        page.SetAdvancedSections(category,
                                 {{ QStringLiteral("Frame generation"),
                                    {},
                                    {QStringLiteral("lsfg4_model")},
                                    QStringLiteral("Graphics") }});
        page.SetAdvancedBuilder(
            category, [&] { Lsfg4Panel::AddToSettings(&page, category, &source, false); });
        page.resize(1000, 700);
        page.show();
        page.SetCategory(category);
        auto* steam = FindButton(page, QStringLiteral("Import from Steam"));
        auto* browse = FindButton(page, QStringLiteral("Browse…"));
        QVERIFY(steam && browse);
        QTRY_VERIFY(steam->isEnabled());
        const QString destination = QFileInfo(GetLosslessDllPath()).filePath();
        QVERIFY(!QFile::exists(destination));
        const auto message = [&](const QString& text) {
            return std::ranges::any_of(page.findChildren<QLabel*>(), [&](const auto* label) {
                return label->isVisible() && label->text().contains(text);
            });
        };
        QVERIFY(message(QStringLiteral("Import once to use either model")));
        QCOMPARE(message(QStringLiteral("SPIR-V 1.4")), per_game);
        QLockFile other_import(destination + QStringLiteral(".lock"));
        QVERIFY(other_import.tryLock(0));
        steam->click();
        QVERIFY(!QFile::exists(destination));
        QVERIFY(message(QStringLiteral("Another import is in progress")));
        QVERIFY(message(QStringLiteral("Lossless.dll.lock")));
        QVERIFY(message(QStringLiteral("any computer")));
        QVERIFY(!steam->isEnabled() && !browse->isEnabled());
        other_import.unlock();
        QTRY_VERIFY(steam->isEnabled() && browse->isEnabled());
        QVERIFY(message(QStringLiteral("Import once to use either model")));
        steam->click();
        QTRY_VERIFY(browse->isEnabled());
        QVERIFY(!steam->isEnabled());
        std::vector<u8> bytes;
        QCOMPARE(ReadLsfg4Model(GetLosslessDllPath(), bytes), LosslessStatus::Ok);
        QVERIFY(message(QStringLiteral("LSFG 3.1 and 4.0 detected")));
        QCOMPARE(message(QStringLiteral("SPIR-V 1.4")), per_game);
        LosslessModels models;
        std::vector<u8> inspected;
        QCOMPARE(ReadLosslessModels(GetLosslessDllPath(), inspected, models), LosslessStatus::Ok);
        QVERIFY(models.classic && models.lsfg4 && inspected == bytes);
        QCOMPARE(GetInstalledLosslessStatus(), LosslessStatus::Ok);
        ShaderModules modules;
        auto variant = ShaderVariant::NativeFp16;
        QCOMPARE(LoadShaderModules(variant, modules), LosslessStatus::Ok);
        QCOMPARE(variant, ShaderVariant::ClassicDxbc);
        QVERIFY(!models.native_fp16 && !models.fp16_only);
        QVERIFY(models.needs_translation_without_fp16);
        QCOMPARE(modules.size(), 25U);
        ShaderModules cached;
        variant = ShaderVariant::NativeFp32;
        QCOMPARE(LoadShaderModules(variant, cached), LosslessStatus::Ok);
        QCOMPARE(variant, ShaderVariant::ClassicDxbc);
        QVERIFY(modules == cached);
        const QString copy = temp.filePath(QStringLiteral("Manual copy.dll"));
        QVERIFY(QFile::rename(destination, copy));
        QTRY_VERIFY(steam->isEnabled());
        // Extra data outside the resources must not apply the 4.0 limit to classic shaders.
        QFile large(temp.filePath(QStringLiteral("Large.dll")));
        QVERIFY(QFile::copy(copy, large.fileName()));
        QVERIFY(large.resize(65 * 1024 * 1024));
        const auto large_path = QFileInfo(large).filesystemFilePath();
        QCOMPARE(ReadLsfg4Model(large_path, inspected), LosslessStatus::FileTooLarge);
        QCOMPARE(ReadLosslessModels(large_path, inspected, models), LosslessStatus::Ok);
        QVERIFY(models.classic && !models.lsfg4);
        const auto choose = [&](const QString& file, std::function<void()> on_confirm = {}) {
            QTimer::singleShot(0, &page, [file, on_confirm, &page] {
                auto* dialog = qobject_cast<QFileDialog*>(QApplication::activeModalWidget());
                QVERIFY(dialog);
                dialog->selectFile(file);
                static_cast<QDialog*>(dialog)->accept();
                if (on_confirm) {
                    QTimer::singleShot(0, &page, on_confirm);
                }
            });
            browse->click();
        };
        QFile bad(temp.filePath(QStringLiteral("Wrong.dll")));
        QVERIFY(bad.open(QIODevice::WriteOnly));
        bad.write("bad");
        bad.close();
        choose(bad.fileName());
        QVERIFY(!QFile::exists(destination));
        QVERIFY(message(QStringLiteral("no supported LSFG model")));
        choose(copy);
        QTRY_VERIFY(browse->isEnabled());
        std::vector<u8> imported;
        QCOMPARE(ReadLsfg4Model(GetLosslessDllPath(), imported), LosslessStatus::Ok);
        QVERIFY(imported == bytes);
        choose(bad.fileName());
        QCOMPARE(ReadLsfg4Model(GetLosslessDllPath(), imported), LosslessStatus::Ok);
        QVERIFY(imported == bytes);
        choose(copy);
        QTRY_VERIFY(browse->isEnabled());
        const auto backup = destination + QStringLiteral(".bak");
        QVERIFY(!QFile::exists(backup));
        // Another instance can replace the DLL after the scan has already finished.
        // Leave the panel open without changing any settings.
        QVERIFY(QFile::remove(destination));
        QTRY_VERIFY_WITH_TIMEOUT(steam->isEnabled(), 3000);
        QVERIFY(message(QStringLiteral("Found LSFG 3.1 and 4.0")));
        if (per_game) {
            // A directory at the target forces a backup failure after taking the import lock.
            QVERIFY(QDir().mkdir(destination));
            QTimer::singleShot(0, &page, [] {
                QTest::keyClick(QApplication::activeModalWidget(), Qt::Key_Return);
            });
            steam->click();
            QVERIFY(message(QStringLiteral("Could not back up")));
            QVERIFY(other_import.tryLock(0));
            QTRY_VERIFY(message(QStringLiteral("Another import is in progress")));
            other_import.unlock();
            QTRY_VERIFY(steam->isEnabled());
            QVERIFY(message(QStringLiteral("Could not back up")));
            QVERIFY(QDir().rmdir(destination));
        } else {
            // Recreate the folder while the panel stays open, then replace the DLL again.
            QVERIFY(root.rename(QStringLiteral("lossless"), QStringLiteral("previous")));
            QVERIFY(root.mkdir(QStringLiteral("lossless")));
            QVERIFY(QFile::copy(copy, destination));
            QTRY_VERIFY(message(QStringLiteral("LSFG 3.1 and 4.0 detected")));
            QVERIFY(QFile::remove(destination));
            QTRY_VERIFY(steam->isEnabled());
        }
        QVERIFY(other_import.tryLock(0));
        steam->click();
        QVERIFY(!message(QStringLiteral("Could not back up")));
        QVERIFY(QFile::copy(copy, destination));
        QTest::qWait(600); // Keep the lock across a retry, even with a valid model on disk.
        QVERIFY(message(QStringLiteral("Another import is in progress")));
        QVERIFY(!steam->isEnabled() && !browse->isEnabled());
        other_import.unlock();
        QTRY_VERIFY(browse->isEnabled());
        QVERIFY(!steam->isEnabled());
        QVERIFY(message(QStringLiteral("LSFG 3.1 and 4.0 detected")));
        QVERIFY(!QFile::exists(backup));
        QVERIFY(QFile::remove(destination));
        // Finish the scan of the empty folder without processing its queued GUI callback.
        // A competing import commits and releases its lock before that callback runs.
        enabled->checkbox->setChecked(false);
        enabled->checkbox->setChecked(true);
        QVERIFY(message(QStringLiteral("Checking the installed model")));
        QVERIFY(QThreadPool::globalInstance()->waitForDone(5000));
        QVERIFY(other_import.tryLock(0));
        QVERIFY(QFile::copy(copy, destination));
        other_import.unlock();
        QTRY_VERIFY(browse->isEnabled());
        QVERIFY(!steam->isEnabled());
        QVERIFY(message(QStringLiteral("LSFG 3.1 and 4.0 detected")));
        QVERIFY(QFile::remove(destination));
        QVERIFY(QFile::copy(bad.fileName(), destination));
        enabled->checkbox->setChecked(false);
        enabled->checkbox->setChecked(true);
        QTRY_VERIFY(steam->isEnabled());
        bool locked_during_confirmation = false;
        bool warned_unknown = false;
        bool warned_translation = false;
        QTimer::singleShot(0, &page, [&] {
            locked_during_confirmation = !other_import.tryLock(0) &&
                                         other_import.error() == QLockFile::LockFailedError;
            auto* dialog = QApplication::activeModalWidget();
            QVERIFY(dialog);
            warned_unknown = std::ranges::any_of(dialog->findChildren<QLabel*>(), [](auto* label) {
                return label->text().contains(QStringLiteral("could not verify"));
            });
            warned_translation =
                std::ranges::any_of(dialog->findChildren<QLabel*>(), [](auto* label) {
                    return label->text().contains(QStringLiteral("SPIR-V 1.4"));
                });
            QTest::keyClick(dialog, Qt::Key_Escape);
        });
        steam->click();
        QVERIFY(locked_during_confirmation);
        QVERIFY(warned_unknown);
        QVERIFY(warned_translation);
        QCOMPARE(QFileInfo(destination).size(), 3);
        QVERIFY(!QFile::exists(backup));
        QVERIFY(other_import.tryLock(0));
        steam->click();
        QVERIFY(message(QStringLiteral("Another import is in progress")));
        QCOMPARE(QFileInfo(destination).size(), 3);
        QVERIFY(!QFile::exists(backup));
        other_import.unlock();
        QTRY_VERIFY(steam->isEnabled());
        QTimer::singleShot(
            0, &page, [] { QTest::keyClick(QApplication::activeModalWidget(), Qt::Key_Return); });
        steam->click();
        QTRY_VERIFY(browse->isEnabled());
        QCOMPARE(QFileInfo(backup).size(), 3);
        QCOMPARE(ReadLsfg4Model(GetLosslessDllPath(), imported), LosslessStatus::Ok);
        QVERIFY(imported == bytes);
        type->combobox->setCurrentIndex(
            type->combobox->findData(static_cast<u32>(Settings::FrameGenType::Lsfg4)));
        QTRY_VERIFY(browse->isEnabled());
        hdr->combobox->setCurrentIndex(
            hdr->combobox->findData(static_cast<u32>(Settings::HdrMode::On)));
        QVERIFY(message(QStringLiteral("Turn HDR off")));
        enabled->checkbox->setChecked(false);
        QVERIFY(!browse->isVisible());
        enabled->checkbox->setChecked(true);
        QTRY_VERIFY(browse->isEnabled() && browse->isVisible());
        // Switching models starts a scan synchronously. Take the lock before the event
        // loop can deliver the watcher's completion, even if the worker already finished.
        type->combobox->setCurrentIndex(
            type->combobox->findData(static_cast<u32>(Settings::FrameGenType::Lsfg)));
        QVERIFY(message(QStringLiteral("Checking the installed model")));
        QVERIFY(other_import.tryLock(0));
        QTRY_VERIFY(message(QStringLiteral("Another import is in progress")));
        QVERIFY(!steam->isEnabled() && !browse->isEnabled());
        other_import.unlock();
        QTRY_VERIFY(browse->isVisible() && browse->isEnabled());
        QVERIFY(!steam->isEnabled());
        QVERIFY(!message(QStringLiteral("Turn HDR off")));
        QVERIFY(message(QStringLiteral("LSFG 3.1 and 4.0 detected")));
        // Damage one model in a disposable copy. The other must remain detectable, and
        // choosing the wrong file must never overwrite the shared installation.
        ShaderResources resources;
        QCOMPARE(ReadShaderResources(GetLosslessDllPath(), resources), LosslessStatus::Ok);
        const u32 damaged_id = per_game ? 401 : PerformanceShader::MIPMAPS;
        QVERIFY(resources.contains(damaged_id));
        const auto resource = std::ranges::search(imported, resources.at(damaged_id));
        QVERIFY(!resource.empty());
        *resource.begin() ^= 1;
        QFile partial(temp.filePath(QStringLiteral("Partial.dll")));
        QVERIFY(partial.open(QIODevice::WriteOnly));
        const auto size = static_cast<qint64>(imported.size());
        QCOMPARE(partial.write(reinterpret_cast<const char*>(imported.data()), size), size);
        partial.close();
        QCOMPARE(ReadLosslessModels(QFileInfo(partial).filesystemFilePath(), inspected, models),
                 LosslessStatus::Ok);
        QCOMPARE(models.classic, per_game);
        QCOMPARE(models.lsfg4, !per_game);
        if (per_game) {
            choose(partial.fileName(), [] {
                auto* dialog = QApplication::activeModalWidget();
                QVERIFY(dialog);
                const bool warned =
                    std::ranges::any_of(dialog->findChildren<QLabel*>(), [](const auto* label) {
                        return label->text().contains(QStringLiteral("removes LSFG 4.0"));
                    });
                QTest::keyClick(dialog, Qt::Key_Escape);
                QVERIFY(warned);
            });
        } else {
            choose(partial.fileName());
            QVERIFY(message(QStringLiteral("only supports LSFG 4.0")));
        }
        QCOMPARE(ReadLsfg4Model(GetLosslessDllPath(), imported), LosslessStatus::Ok);
        QVERIFY(imported == bytes);
        QVERIFY(!QFile::exists(backup + QStringLiteral(".1")));
        type->combobox->setCurrentIndex(
            type->combobox->findData(static_cast<u32>(Settings::FrameGenType::OpticalFlow)));
        QVERIFY(!browse->isVisible());
    }
#endif

#ifdef LICHII_ENABLE_VTX_HLE
    void GraphicsPathRows_data() {
        QTest::addColumn<bool>("per_game");
        QTest::newRow("global") << false;
        QTest::newRow("per game") << true;
    }

    void GraphicsPathRows() {
        QFETCH(bool, per_game);
        using Settings::GraphicsPath;
        using Spotlight::SettingsPage;
        auto& path = Settings::values.graphics_path;
        const auto original = path.GetValue(true);
        SCOPE_EXIT {
            path.SetGlobal(true);
            path.SetValue(original);
            Settings::SetConfiguringGlobal(true);
        };
        path.SetGlobal(true);
        path.SetValue(GraphicsPath::Emulated);
        Settings::SetConfiguringGlobal(!per_game);
        QWidget source;
        ConfigurationShared::Builder builder(&source, true);
        std::vector<std::function<void(bool)>> apply;
        auto* editor = builder.BuildWidget(&path, apply);
        QVERIFY(editor && editor->combobox);
        (new QVBoxLayout(&source))->addWidget(editor);
        SettingsPage page(nullptr, per_game);
        const int quick = page.AddQuickCategory();
        const int graphics = page.AddCategory(QStringLiteral("Graphics"), {}, {}, {});
        Spotlight::AddQuickSettings(&page, quick, &source, &source, &source, false, [] {}, [] {});
        page.SetAdvancedSections(graphics, {{{}, {}, {QStringLiteral("graphics_path")},
                                             QStringLiteral("Picture")}});
        page.AddPage(graphics, &source, QStringLiteral("Picture"));
        page.SetCategory(quick);
        page.show();
        auto* buttons = page.CurrentPanel()->findChild<Spotlight::SegmentedControl*>();
        QVERIFY(buttons);
        const int nvn = editor->combobox->findData(static_cast<u32>(GraphicsPath::Hle));
        const int gpu = editor->combobox->findData(static_cast<u32>(GraphicsPath::Emulated));
        QCOMPARE(buttons->CurrentIndex(), gpu);
        buttons->SetCurrentIndex(nvn);
        page.SetCategory(graphics);
        auto* combo = page.CurrentPanel()->findChild<QComboBox*>();
        QVERIFY(combo && combo != editor->combobox);
        QCOMPARE(combo->currentIndex(), nvn);
        SettingsPage::SetComboIndex(combo, gpu);
        QCOMPARE(buttons->CurrentIndex(), gpu);
        QCOMPARE(path.GetValue(), GraphicsPath::Emulated);
        SettingsPage::SetComboIndex(combo, nvn);
        QCOMPARE(buttons->CurrentIndex(), nvn);
        QCOMPARE(path.GetValue(), GraphicsPath::Emulated);
        auto* search = page.findChild<QLineEdit*>();
        QVERIFY(search);
        search->setText(QStringLiteral("nvn"));
        QVERIFY(combo->isVisible());
        QVERIFY(!buttons->isVisible());
        search->clear();
        for (const auto& save : apply) {
            save(false);
        }
        QCOMPARE(path.GetValue(), GraphicsPath::Hle);
        if (per_game) {
            QCOMPARE(path.GetValue(true), GraphicsPath::Emulated);
            page.SetCategory(quick);
            auto* reset =
                page.CurrentPanel()->findChild<QAbstractButton*>(QStringLiteral("overrideReset"));
            QVERIFY(reset);
            reset->click();
            QCOMPARE(combo->currentIndex(), gpu);
            QCOMPARE(buttons->CurrentIndex(), gpu);
            for (const auto& save : apply) {
                save(false);
            }
            QVERIFY(path.UsingGlobal());
        }
    }

    void GraphicsPathStatus() {
        using ConfigurationShared::GetGraphicsPathStatus;
        using Settings::GraphicsPath;
        auto& path = Settings::values.graphics_path;
        const auto original = path.GetValue(true);
        const bool switch2 = Settings::CurrentProgramIsSwitch2();
        const auto fallback = Settings::GetNvnFallbackReason();
        const auto environment = qgetenv("EDEN_NX2_NVN_HLE");
        SCOPE_EXIT {
            path.SetGlobal(true);
            path.SetValue(original);
            Settings::SetCurrentProgramIsSwitch2(switch2);
            Settings::SetNvnFallbackReason(fallback);
            if (environment.isNull()) {
                qunsetenv("EDEN_NX2_NVN_HLE");
            } else {
                qputenv("EDEN_NX2_NVN_HLE", environment);
            }
        };
        qunsetenv("EDEN_NX2_NVN_HLE");
        Settings::SetNvnFallbackReason({});
        Settings::SetCurrentProgramIsSwitch2(true);
        path.SetGlobal(true);
        path.SetValue(GraphicsPath::Emulated);
        QCOMPARE(GetGraphicsPathStatus(std::nullopt).name, QStringLiteral("Emulated GPU"));
        QCOMPARE(GetGraphicsPathStatus(false).name, QStringLiteral("Emulated GPU"));
        qputenv("EDEN_NX2_NVN_HLE", "1");
        const auto forced = GetGraphicsPathStatus(true);
        QCOMPARE(forced.name, QStringLiteral("NVN"));
        QVERIFY(forced.tooltip.contains(QStringLiteral("EDEN_NX2_NVN_HLE=1")));
        qunsetenv("EDEN_NX2_NVN_HLE");
        path.SetGlobal(false);
        path.SetValue(GraphicsPath::Hle);
        QCOMPARE(GetGraphicsPathStatus(std::nullopt).name, QStringLiteral("Emulated GPU"));
        QCOMPARE(GetGraphicsPathStatus(true).name, QStringLiteral("NVN"));
        Settings::SetCurrentProgramIsSwitch2(false);
        const auto unsupported = GetGraphicsPathStatus(false);
        QCOMPARE(unsupported.name, QStringLiteral("Emulated GPU"));
        QVERIFY(unsupported.tooltip.contains(QStringLiteral("Switch 2")));
        Settings::SetCurrentProgramIsSwitch2(true);
        Settings::SetNvnFallbackReason("This game has no supported NVN graphics entry point.");
        QVERIFY(GetGraphicsPathStatus(false).tooltip.contains(QStringLiteral("entry point")));
        qputenv("EDEN_NX2_NVN_HLE", "0");
        QVERIFY(GetGraphicsPathStatus(false).tooltip.contains(QStringLiteral("EDEN_NX2_NVN_HLE=0")));
        path.SetGlobal(true);
        path.SetValue(GraphicsPath::Hle);
        QCOMPARE(GetGraphicsPathStatus(std::nullopt).name, QStringLiteral("NVN"));
    }
#endif

    void ConfiguringGlobalScopesRestorePrevious() {
        const bool original = Settings::IsConfiguringGlobal();
        SCOPE_EXIT {
            Settings::SetConfiguringGlobal(original);
        };
        Settings::SetConfiguringGlobal(true);
        {
            Settings::ConfiguringGlobalScope global_scope{true};
            QVERIFY(Settings::IsConfiguringGlobal());
            {
                Settings::ConfiguringGlobalScope per_game_scope{false};
                QVERIFY(!Settings::IsConfiguringGlobal());
                {
                    Settings::ConfiguringGlobalScope nested_global_scope{true};
                    QVERIFY(Settings::IsConfiguringGlobal());
                }
                QVERIFY(!Settings::IsConfiguringGlobal());
            }
            QVERIFY(Settings::IsConfiguringGlobal());
        }
        QVERIFY(Settings::IsConfiguringGlobal());
        {
            Settings::ConfiguringGlobalScope per_game_scope{false};
            QVERIFY(!Settings::IsConfiguringGlobal());
            {
                Settings::ConfiguringGlobalScope nested_per_game_scope{false};
                QVERIFY(!Settings::IsConfiguringGlobal());
            }
            QVERIFY(!Settings::IsConfiguringGlobal());
        }
        QVERIFY(Settings::IsConfiguringGlobal());
    }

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

    void RestoreGlobalAudioEngine() {
        auto& values = Settings::values;
        const auto original = values.sink_id.GetValue(true);
        const auto original_device = values.audio_output_device_id.GetValue(true);
        SCOPE_EXIT {
            values.sink_id.SetGlobal(true);
            values.audio_output_device_id.SetGlobal(true);
            values.audio_input_device_id.SetGlobal(true);
            values.sink_id.SetValue(original);
            values.audio_output_device_id.SetValue(original_device);
            Settings::SetConfiguringGlobal(true);
        };
        // Cubeb and auto open the PC's sound system, which a build machine doesn't have.
        const auto global = QStringLiteral("sdl3");
        const std::string unplugged = "Unplugged headset";
        values.sink_id.SetValue(Settings::AudioEngine::Sdl3);
        values.audio_output_device_id.SetValue(unplugged);
        Settings::SetConfiguringGlobal(false);

        Core::System system;
        QWidget parent;
        ConfigurationShared::Builder builder(&parent, true);
        auto group = std::make_shared<std::vector<ConfigurationShared::Tab*>>();
        ConfigureAudio audio(system, group, builder, &parent);
        QComboBox* engines = nullptr;
        for (auto* combo : audio.findChildren<QComboBox*>()) {
            if (combo->findText(global) >= 0) {
                engines = combo;
            }
        }
        QVERIFY(engines);
        QCOMPARE(engines->currentText(), global);
        engines->setCurrentText(QStringLiteral("null"));
        QVERIFY(!values.sink_id.UsingGlobal());

        auto* restore = engines->parentWidget()->findChild<QPushButton*>();
        QVERIFY(restore);
        restore->click();
        QCOMPARE(engines->currentText(), global);
        QVERIFY(values.sink_id.UsingGlobal());
        QVERIFY(values.audio_output_device_id.UsingGlobal());
        QVERIFY(values.audio_input_device_id.UsingGlobal());

        audio.ApplyConfiguration();
        QCOMPARE(values.sink_id.GetValue(true), Settings::AudioEngine::Sdl3);
        QCOMPARE(values.audio_output_device_id.GetValue(true), unplugged);

        engines->setCurrentText(QStringLiteral("null"));
        audio.ApplyConfiguration();
        QCOMPARE(values.sink_id.GetValue(), Settings::AudioEngine::Null);
        QCOMPARE(values.sink_id.GetValue(true), Settings::AudioEngine::Sdl3);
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

    void HostRoomUsesShownPort_data() {
        QTest::addColumn<int>("saved");
        QTest::addColumn<QString>("typed");
        QTest::addColumn<int>("hosted");
        QTest::newRow("restored custom") << 26001 << QString{} << 26001;
        QTest::newRow("restored default") << 24872 << QString{} << 24872;
        QTest::newRow("restored zero") << 0 << QString{} << 24872;
        QTest::newRow("typed custom") << 24872 << QStringLiteral("26002") << 26002;
        QTest::newRow("typed zero") << 26001 << QStringLiteral("0") << 24872;
    }

    void HostRoomUsesShownPort() {
        QFETCH(int, saved);
        QFETCH(QString, typed);
        QFETCH(int, hosted);
        if (!Network::GetSelectedNetworkInterface()) {
            QSKIP("Hosting needs a network interface");
        }

        QVERIFY(Network::Init());
        SCOPE_EXIT {
            Network::Shutdown();
        };
        auto& values = UISettings::values;
        values.multiplayer_room_port = static_cast<u16>(saved);
        values.multiplayer_room_nickname = std::string{"Player"};
        values.multiplayer_room_name = std::string{"Port test"};
        values.multiplayer_host_type = u8{1};

        QStandardItemModel library;
        auto* game = new QStandardItem;
        game->setData(QVariant::fromValue(GameListItemType::Game), GameListItem::TypeRole);
        game->setData(QStringLiteral("Game"), GameListItemPath::TitleRole);
        game->setData(QVariant::fromValue(qulonglong{1}), GameListItemPath::ProgramIdRole);
        library.appendRow(game);

        Core::System system;
        QWidget parent;
        Multiplayer::RoomJoin room_join;
        HostRoomWindow window(&parent, &library, nullptr, system, room_join);
        auto* port = window.findChild<QLineEdit*>(QStringLiteral("port"));
        auto* host = window.findChild<QPushButton*>(QStringLiteral("host"));
        QVERIFY(port && host);
        QCOMPARE(port->text(), QString::number(saved));
        if (!typed.isEmpty()) {
            port->clear();
            QTest::keyClicks(port, typed);
        }
        QString error;
        QTimer::singleShot(0, &window, [&error] {
            if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                error = box->text();
                box->close();
            }
        });
        host->click();
        QCOMPARE(error, QString{});

        const auto member = Network::GetRoomMember().lock();
        QVERIFY(member);
        QTRY_VERIFY(member->IsConnected());
        QCOMPARE(int{Network::GetRoom().lock()->GetRoomInformation().port}, hosted);
        QCOMPARE(int{values.multiplayer_room_port.GetValue()}, hosted);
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

    void BlockGameNetworkPersistence() {
        using namespace Common::FS;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const std::filesystem::path root{temp.path().toStdU16String()};
        const auto eden = GetEdenPath(EdenPath::EdenDir);
        const auto config = GetEdenPath(EdenPath::ConfigDir);
        auto& setting = Settings::values.block_game_network;
        const bool previous = setting.GetValue(true);
        SCOPE_EXIT {
            Settings::SetConfiguringGlobal(true);
            Settings::RestoreGlobalState(false);
            setting.SetValue(previous);
            SetEdenPath(EdenPath::EdenDir, eden);
            SetEdenPath(EdenPath::ConfigDir, config);
        };
        QVERIFY(std::filesystem::create_directories(root / "config"));
        SetEdenPath(EdenPath::EdenDir, root);
        SetEdenPath(EdenPath::ConfigDir, root / "config");
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());

        QVERIFY(!setting.RuntimeModifiable());
        {
            QtConfig global;
            QVERIFY(!setting.GetValue());
            setting.SetValue(true);
        }
        setting.SetValue(false);
        QtConfig global;
        QVERIFY(setting.GetValue());
        Settings::SetConfiguringGlobal(false);
        {
            QtConfig game{"game", Config::ConfigType::PerGameConfig};
            QVERIFY(setting.UsingGlobal());
            QWidget source;
            ConfigurationShared::Builder builder(&source, true);
            std::vector<std::function<void(bool)>> apply;
            auto* editor = builder.BuildWidget(&setting, apply);
            QVERIFY(editor && editor->checkbox && editor->checkbox->isChecked());
            QCOMPARE(editor->checkbox->text(), QStringLiteral("Block game network access"));
            editor->checkbox->click();
            for (const auto& save : apply) {
                save(false);
            }
            game.SaveAllValues();
        }
        Settings::RestoreGlobalState(false);
        QVERIFY(setting.GetValue());
        {
            QtConfig game{"game", Config::ConfigType::PerGameConfig};
            QVERIFY(!setting.UsingGlobal());
            QVERIFY(!setting.GetValue());
            QVERIFY(setting.GetValue(true));
            setting.SetGlobal(true);
            game.SaveAllValues();
        }
        QtConfig restored{"game", Config::ConfigType::PerGameConfig};
        QVERIFY(setting.UsingGlobal());
        QVERIFY(setting.GetValue());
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

    void SaveFoldersPersistence() {
        using namespace Common::FS;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const std::filesystem::path root{temp.path().toStdU16String()};
        const auto eden = GetEdenPath(EdenPath::EdenDir);
        const auto config_dir = GetEdenPath(EdenPath::ConfigDir);
        const auto nand = GetEdenPath(EdenPath::NANDDir);
        const auto saves = GetEdenPath(EdenPath::SaveDir);
        auto& backups = UISettings::values.save_backup_folder;
        SCOPE_EXIT {
            backups.SetValue({});
            Config::SetSaveDirectory(PathToUTF8String(saves));
            SetEdenPath(EdenPath::EdenDir, eden);
            SetEdenPath(EdenPath::ConfigDir, config_dir);
            SetEdenPath(EdenPath::NANDDir, nand);
        };
        for (const auto* const folder : {"config", "drive", "nand"}) {
            QVERIFY(std::filesystem::create_directories(root / folder));
        }
        SetEdenPath(EdenPath::EdenDir, root);
        SetEdenPath(EdenPath::ConfigDir, root / "config");
        SetEdenPath(EdenPath::NANDDir, root / "nand");
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());
        const auto drive = temp.path().toStdString() + "/drive";
        const auto file = root / "config" / "qt-config.ini";
        const auto stored = root / "stored.ini";
        {
            QtConfig config{"qt-config", Config::ConfigType::GlobalConfig};
            Config::SetSaveDirectory(drive);
            backups.SetValue(drive + "/backups");
            QVERIFY(config.SaveFolders());
            // What a crash right after this leaves.
            QVERIFY(std::filesystem::copy_file(file, stored));
            // A folder in the place of the file can't be replaced.
            std::filesystem::remove(file);
            std::filesystem::create_directories(file / "folder");
            QVERIFY(!config.SaveFolders());
            std::filesystem::remove_all(file);
        }
        const auto load_stored = [&] {
            std::filesystem::copy_file(stored, file,
                                       std::filesystem::copy_options::overwrite_existing);
            backups.SetValue({});
        };
        load_stored();
        {
            QtConfig config{"qt-config", Config::ConfigType::GlobalConfig};
            QCOMPARE(backups.GetValue(), drive + "/backups");
            QVERIFY(GetEdenPath(EdenPath::SaveDir) == root / "drive");
            QVERIFY(Config::MissingSaveDirectory().empty());
        }

        // Without the drive Lichii uses its own folder, and the choice survives storing.
        std::filesystem::rename(root / "drive", root / "unplugged");
        for (int start = 0; start < 2; ++start) {
            QtConfig config{"qt-config", Config::ConfigType::GlobalConfig};
            QCOMPARE(Config::MissingSaveDirectory(), drive);
            QVERIFY(GetEdenPath(EdenPath::SaveDir) == GetEdenPath(EdenPath::NANDDir));
            QVERIFY(!Config::FindSaveDirectoryAgain());
        }
        std::filesystem::rename(root / "unplugged", root / "drive");
        QVERIFY(Config::FindSaveDirectoryAgain());
        QVERIFY(GetEdenPath(EdenPath::SaveDir) == root / "drive");
        QVERIFY(Config::MissingSaveDirectory().empty());

        // Resetting the settings forgets the missing folder too.
        std::filesystem::rename(root / "drive", root / "unplugged");
        {
            QtConfig config{"qt-config", Config::ConfigType::GlobalConfig};
            QCOMPARE(Config::MissingSaveDirectory(), drive);
        }
        std::filesystem::remove(file);
        {
            QtConfig config{"qt-config", Config::ConfigType::GlobalConfig};
            QVERIFY(Config::MissingSaveDirectory().empty());
        }
    }

    void TypedSaveFolder() {
        using Common::FS::EdenPath;
        using Common::FS::GetEdenPath;
        using Common::FS::SetEdenPath;
        QTemporaryDir temp;
        QVERIFY(temp.isValid());
        const std::filesystem::path root{temp.path().toStdU16String()};
        const auto save_dir = GetEdenPath(EdenPath::SaveDir);
        const auto eden_dir = GetEdenPath(EdenPath::EdenDir);
        const auto config_dir = GetEdenPath(EdenPath::ConfigDir);
        const auto nand = GetEdenPath(EdenPath::NANDDir);
        SCOPE_EXIT {
            Config::SetSaveDirectory(Common::FS::PathToUTF8String(save_dir));
            SetEdenPath(EdenPath::EdenDir, eden_dir);
            SetEdenPath(EdenPath::ConfigDir, config_dir);
            SetEdenPath(EdenPath::NANDDir, nand);
        };
        for (const auto* const folder : {"config", "drive", "nand", "typed"}) {
            QVERIFY(std::filesystem::create_directories(root / folder));
        }
        SetEdenPath(EdenPath::EdenDir, root);
        SetEdenPath(EdenPath::ConfigDir, root / "config");
        SetEdenPath(EdenPath::NANDDir, root / "nand");
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());
        const auto drive = temp.path().toStdString() + "/drive";
        {
            QtConfig config{"qt-config", Config::ConfigType::GlobalConfig};
            Config::SetSaveDirectory(drive);
            QVERIFY(config.SaveFolders());
        }
        std::filesystem::remove(root / "drive");
        QtConfig config{"qt-config", Config::ConfigType::GlobalConfig};
        QCOMPARE(Config::MissingSaveDirectory(), drive);

        ConfigureFilesystem page;
        QSignalSpy changed(&page, &ConfigureFilesystem::SaveDirectoryChanged);
        auto* const edit = page.findChild<QLineEdit*>(QStringLiteral("save_directory_edit"));
        QVERIFY(edit);
        // Other changes, or a folder that isn't there, don't forget the player's choice.
        page.ApplyConfiguration();
        edit->setText(temp.path() + QStringLiteral("/nowhere"));
        page.ApplyConfiguration();
        QCOMPARE(Config::MissingSaveDirectory(), drive);
        QCOMPARE(changed.size(), 0);

        edit->setText(temp.path() + QStringLiteral("/typed"));
        page.ApplyConfiguration();
        page.ApplyConfiguration();
        QVERIFY(Config::MissingSaveDirectory().empty());
        QVERIFY(GetEdenPath(EdenPath::SaveDir) == root / "typed");
        QCOMPARE(changed.size(), 1);
    }

    void ShowConsoleBadgesPersistence() {
        QTemporaryDir temp_dir;
        QVERIFY(temp_dir.isValid());
        const std::filesystem::path root{temp_dir.path().toStdU16String()};
        const auto orig_eden = Common::FS::GetEdenPath(Common::FS::EdenPath::EdenDir);
        const auto orig_config = Common::FS::GetEdenPath(Common::FS::EdenPath::ConfigDir);
        auto& setting = UISettings::values.show_console_badges;
        const bool orig_badges = setting.GetValue();
        SCOPE_EXIT {
            Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, orig_eden);
            Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, orig_config);
            setting.SetValue(orig_badges);
        };
        QVERIFY(std::filesystem::create_directories(root / "eden"));
        QVERIFY(std::filesystem::create_directories(root / "config"));
        Common::FS::SetEdenPath(Common::FS::EdenPath::EdenDir, root / "eden");
        Common::FS::SetEdenPath(Common::FS::EdenPath::ConfigDir, root / "config");
        Common::FS::ProfileMigration::MarkFresh(FrontendCommon::ProfileImportStateDirectory());

        QVERIFY(setting.GetDefault());
        setting.SetValue(false);
        {
            QtConfig config{"qt-config", Config::ConfigType::GlobalConfig};
            QVERIFY(setting.GetValue());
            setting.SetValue(false);
            config.SaveAllValues();
        }
        setting.SetValue(true);
        QtConfig reloaded{"qt-config", Config::ConfigType::GlobalConfig};
        QVERIFY(!setting.GetValue());
    }

    void UpdateDialogReadable_data() {
        QTest::addColumn<bool>("light");
        QTest::addColumn<bool>("big_picture");
        QTest::newRow("dark") << false << false;
        QTest::newRow("light") << true << false;
        QTest::newRow("dark, Big Picture") << false << true;
        QTest::newRow("light, Big Picture") << true << true;
    }

    void UpdateDialogReadable() {
        QFETCH(bool, light);
        QFETCH(bool, big_picture);
        const bool old_light = Spotlight::IsLight();
        const bool old_big_picture = Spotlight::IsBigPictureActive();
        SCOPE_EXIT {
            Spotlight::SetLight(old_light);
            Spotlight::SetBigPictureActive(old_big_picture);
        };
        Spotlight::SetLight(light);
        Spotlight::SetBigPictureActive(big_picture);

        Common::Net::Release release{};
        release.title = "Build 900";
        release.tag = "nx2-build-900";
        release.html_url = "https://example.invalid/release";
        release.body = "Plain text of the release notes.\n\n- One fix\n";
        UpdateDialog dialog(release, false, QStringLiteral("Build 899"));
        dialog.show();
        QVERIFY(QTest::qWaitForWindowExposed(&dialog));
        for (const char* name : {"body", "url", "notesTitle"}) {
            const auto* const widget = dialog.findChild<QWidget*>(QLatin1String(name));
            QVERIFY(widget && widget->isVisible());
            const double contrast = TextContrast(dialog, *widget);
            QVERIFY2(contrast >= 4.5,
                     qPrintable(QStringLiteral("%1: %2").arg(QLatin1String(name)).arg(contrast)));
        }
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

    void GraphicsStartGuidance() {
        const auto check = [](std::string_view error, const QString& advice) {
            const QString text = GraphicsStartMessage({.vulkan_error = error}, 2);
            QVERIFY(text.contains(advice));
            QVERIFY(text.contains(QString::fromUtf8(error)));
            QVERIFY(text.contains(QStringLiteral("Log Folder")));
            QVERIFY(!text.contains(QStringLiteral("outdated")));
        };
        check("VK_ERROR_OUT_OF_DEVICE_MEMORY", QStringLiteral("graphics memory"));
        check("VK_ERROR_OUT_OF_HOST_MEMORY", QStringLiteral("system memory"));
        check("VK_ERROR_FEATURE_NOT_PRESENT", QStringLiteral("Vulkan feature"));
        check("VK_ERROR_EXTENSION_NOT_PRESENT", QStringLiteral("Vulkan extension"));
        check("VK_ERROR_INCOMPATIBLE_DRIVER", QStringLiteral("compatible Vulkan driver"));
        for (const auto error : {"VK_ERROR_INITIALIZATION_FAILED", "VK_ERROR_OUT_OF_DATE_KHR", ""}) {
            check(error, QStringLiteral("Log Folder"));
            QVERIFY(!GraphicsStartMessage({.vulkan_error = error}, 2)
                         .contains(QStringLiteral("driver")));
        }
    }

    void GraphicsStartGpuSelection() {
        const auto feature = [](std::optional<u32> found, std::size_t listed) {
            return GraphicsStartMessage(
                {.vulkan_error = "VK_ERROR_FEATURE_NOT_PRESENT", .graphics_cards = found}, listed);
        };
        const auto another = QStringLiteral("another GPU");
        const auto refresh = QStringLiteral("Restart Lichii");
        QVERIFY(feature(2, 2).contains(another));
        QVERIFY(!feature(1, 1).contains(another));
        QVERIFY(!feature(std::nullopt, 2).contains(another));
        QVERIFY(!feature(std::nullopt, 2).contains(refresh));
        QVERIFY(!feature(2, 2).contains(refresh));
        for (const auto& message : {feature(1, 2), feature(2, 1)}) {
            QVERIFY(!message.contains(another));
            QVERIFY(message.contains(refresh));
            QVERIFY(message.contains(QStringLiteral("VK_ERROR_FEATURE_NOT_PRESENT")));
            QVERIFY(message.contains(QStringLiteral("Log Folder")));
        }
        const auto changed = GraphicsStartMessage(
            {.vulkan_error = "VK_ERROR_INITIALIZATION_FAILED", .graphics_cards = 1}, 2);
        QVERIFY(changed.contains(refresh));
        QVERIFY(!changed.contains(QStringLiteral("driver")));
    }

    void BugReportOverGameError() {
        QWidget window;
        window.resize(900, 700);
        QWidget game(&window);
        game.resize(window.size());
        window.show();
        QDialog error(&game);
        error.setWindowModality(Qt::WindowModal);
        error.show();
        QTRY_COMPARE(QApplication::activeModalWidget(), &error);

        QPointer<BugReportDialog> panel = new BugReportDialog({.game = true}, &game, &window);
        panel->Present();
        auto* const description = panel->findChild<QLineEdit*>();
        QVERIFY(description);
        description->setFocus();
        QTRY_VERIFY(panel->isActiveWindow());
        QTest::keyClick(panel->windowHandle(), Qt::Key_A);
        QCOMPARE(description->text(), QStringLiteral("a"));
        panel->reject();
        QTRY_VERIFY(!panel);
        QCOMPARE(QApplication::activeModalWidget(), &error);
        error.accept();

        panel = new BugReportDialog({.game = true}, &game, &window);
        panel->Present();
        QCOMPARE(panel->windowModality(), Qt::NonModal);
        error.show();
        QTRY_COMPARE(QApplication::activeModalWidget(), &error);
        panel->Present();
        QTRY_COMPARE(QApplication::activeModalWidget(), panel.data());
        panel->reject();
    }

    void BugReportPrivacyFromPanelAndSettings() {
        const auto shown = [](QWidget& parent) {
            const auto open = parent.findChildren<BugReportPrivacyDialog*>();
            return open.size() == 1 && open.first()->isVisible() ? open.first() : nullptr;
        };
        const auto text = [](QWidget& dialog) {
            QString all;
            for (const auto* const label : dialog.findChildren<QLabel*>()) {
                all += label->text() + QLatin1Char('\n');
            }
            return all;
        };
        QWidget window;
        window.resize(900, 700);
        window.show();
        for (const bool can_send : {true, false}) {
            QPointer<BugReportDialog> panel =
                new BugReportDialog({.can_send = can_send}, &window, &window);
            panel->show();
            auto* const description = panel->findChild<QLineEdit*>();
            QVERIFY(description);
            description->setText(QStringLiteral("The water is pink"));
            QSignalSpy submitted(panel, &BugReportDialog::Submitted);
            auto* const link = panel->findChild<QLabel*>(QStringLiteral("BugReportPrivacyLink"));
            QVERIFY(link && link->isVisible());
            QTest::mouseClick(link, Qt::LeftButton, {}, QPoint{8, link->height() / 2});
            QPointer<BugReportPrivacyDialog> privacy = shown(*panel);
            QVERIFY(privacy);
            const QString page = text(*privacy);
            for (const char* const part : {"not anonymous", "Cloudflare", "Capy", "90 days",
                                           "github.com/zortos293"}) {
                QVERIFY2(page.contains(QLatin1String(part)), part);
            }
            privacy->resize(privacy->width(), 320);
            QTRY_VERIFY(privacy->findChild<QScrollArea*>()->verticalScrollBar()->maximum() > 0);
            privacy->reject();
            QTRY_VERIFY(!privacy);
            QVERIFY(panel && panel->isVisible());
            QCOMPARE(description->text(), QStringLiteral("The water is pink"));
            QCOMPARE(submitted.count(), 0);
            description->setFocus();
            QTest::keyClick(description, Qt::Key_Return);
            QCOMPARE(submitted.count(), 1);
            QCOMPARE(submitted.first().first().toString(), QStringLiteral("The water is pink"));
            QTRY_VERIFY(!panel);
        }

        Spotlight::SettingsPage page(nullptr, true);
        const int category = page.AddCategory(QStringLiteral("Diagnostics"), {},
                                              QStringLiteral("bug"), Qt::magenta);
        page.SetAdvancedSections(
            category, {{QStringLiteral("Sent bug reports"),
                        {},
                        {QString::fromLatin1(BugReportPrivacyDialog::SettingsKey)},
                        QStringLiteral("Logging")}});
        page.SetAdvancedBuilder(
            category, [&] { BugReportPrivacyDialog::AddSettingsRow(page, category); });
        page.resize(900, 700);
        page.show();
        page.SetCategory(category);
        QAbstractButton* read{};
        QTRY_VERIFY((read = FindButton(page, QStringLiteral("Read"))));
        read->click();
        QVERIFY(shown(page));
    }

    void ReplyToAnAnswer_data() {
        QTest::addColumn<bool>("automatic");
        QTest::newRow("manual") << false;
        QTest::newRow("automatic") << true;
    }

    // Only a click sends, and only what the player typed goes along.
    void ReplyToAnAnswer() {
        QFETCH(bool, automatic);
        QTemporaryDir directory;
        WriteAnsweredReport(directory, automatic, "Does it happen in handheld mode?");
        ReplyServer server;
        ReportNews news(server.url, directory.path().toStdString(), {}, nullptr);
        const QString id = QString::fromLatin1(ReplyReport);
        QWidget window;
        window.resize(1280, 800);
        window.show();
        QPointer<SentReportDialog> dialog = new SentReportDialog(news, id, &window);
        dialog->show();
        auto* const text = dialog->findChild<QPlainTextEdit*>();
        QVERIFY(text && text->isVisible());
        auto* const send = FindButton(*dialog, QStringLiteral("Send reply"));
        QVERIFY(send);
        QVERIFY(!send->isEnabled());
        text->setFocus();
        QTest::keyClicks(text, QStringLiteral("  Yes, always"));
        QTest::keyClick(text, Qt::Key_Return);
        QTest::keyClicks(text, QStringLiteral("Not on the TV"));
        QVERIFY(send->isEnabled());
        QVERIFY(dialog->rect().contains(QRect(send->mapTo(dialog, QPoint()), send->size())));
        QTest::qWait(50);
        QVERIFY(server.Got().empty());

        send->setFocus();
        QTest::mouseClick(send, Qt::LeftButton);
        QVERIFY(!send->isEnabled());
        // The next button deletes the report.
        QCOMPARE(dialog->focusWidget(), text);
        QTRY_VERIFY(FindLabel(*dialog, QStringLiteral("Thanks, we got your reply.")));
        QVERIFY(text->toPlainText().isEmpty());
        QVERIFY(!send->isEnabled());
        QCOMPARE(server.Got().size(), 1);
        QCOMPARE(server.Got().front(),
                 R"(Bearer made-up-key {"text":"Yes, always\nNot on the TV"})");
    }

    void ReplyThatIsNotSentStays() {
        QTemporaryDir directory;
        WriteAnsweredReport(directory, false, "Does it happen in handheld mode?");
        ReplyServer server;
        ReportNews news(server.url, directory.path().toStdString(), {}, nullptr);
        const QString id = QString::fromLatin1(ReplyReport);
        QWidget window;
        window.resize(1280, 800);
        window.show();
        const auto open = [&] {
            auto* const dialog = new SentReportDialog(news, id, &window);
            dialog->show();
            return QPointer<SentReportDialog>{dialog};
        };
        auto dialog = open();
        const QString typed(static_cast<qsizetype>(BugReports::MaxReply), QLatin1Char('a'));
        auto* text = dialog->findChild<QPlainTextEdit*>();
        text->setPlainText(typed + QStringLiteral("bc"));
        QVERIFY(!FindButton(*dialog, QStringLiteral("Send reply"))->isEnabled());
        QVERIFY(FindLabel(*dialog, QStringLiteral("That’s %1 characters. A reply can have %2.")
                                       .arg(QLocale().toString(1002), QLocale().toString(1000))));
        // The spaces around it don't count.
        text->setPlainText(typed + QStringLiteral(" \n"));
        QVERIFY(FindButton(*dialog, QStringLiteral("Send reply"))->isEnabled());

        for (const auto& [reply, known, message] :
             {std::tuple{503, 200,
                         "We can’t reach the report server. Try again when you’re online."},
              std::tuple{404, 503,
                         "We can’t reach the report server. Try again when you’re online."},
              std::tuple{404, 200, "Our server can’t take replies yet. Try again later."},
              std::tuple{429, 200, "You sent a lot of replies. Try again later."},
              std::tuple{409, 200, "This report can’t take more replies."},
              std::tuple{400, 200, "Our server can’t read this text. Try other words."}}) {
            server.reply = reply;
            server.known = known;
            FindButton(*dialog, QStringLiteral("Send reply"))->click();
            QTRY_VERIFY2(FindLabel(*dialog, QString::fromUtf8(message)), message);
            QCOMPARE(text->toPlainText().trimmed(), typed);
            QVERIFY(!text->isReadOnly());
            QVERIFY(FindButton(*dialog, QStringLiteral("Send reply"))->isEnabled());
        }

        // Closing the report while the reply is on its way loses nothing.
        FindButton(*dialog, QStringLiteral("Send reply"))->click();
        dialog->accept();
        QTRY_VERIFY(!dialog);
        QTRY_VERIFY(!news.ReplyTo(id).sending);
        dialog = open();
        text = dialog->findChild<QPlainTextEdit*>();
        QCOMPARE(text->toPlainText().trimmed(), typed);
        QVERIFY(FindLabel(*dialog,
                          QStringLiteral("Our server can’t read this text. Try other words.")));

        // The maintainers take the answer back while the player types.
        text->setFocus();
        auto cursor = text->textCursor();
        cursor.setPosition(5);
        text->setTextCursor(cursor);
        WriteAnsweredReport(directory, false, "");
        news.Reload();
        QVERIFY(!FindLabel(*dialog, QStringLiteral("Answer from Lichii")));
        QVERIFY(text->isVisible());
        QCOMPARE(dialog->focusWidget(), text);
        QCOMPARE(text->textCursor().position(), 5);

        server.reply = 404;
        server.known = 404;
        FindButton(*dialog, QStringLiteral("Send reply"))->click();
        QTRY_VERIFY(FindLabel(*dialog,
                              QStringLiteral("Not sent. This report is no longer on our server.")));
        QVERIFY(FindLabel(*dialog, QStringLiteral("This is no longer on our server")));
        QCOMPARE(text->toPlainText().trimmed(), typed);
        QVERIFY(!FindButton(*dialog, QStringLiteral("Send reply"))->isEnabled());
    }

    void NoReplyWithoutAnAnswer() {
        QTemporaryDir directory;
        WriteAnsweredReport(directory, false, "");
        ReportNews news({}, directory.path().toStdString(), {}, nullptr);
        SentReportDialog dialog(news, QString::fromLatin1(ReplyReport), nullptr);
        dialog.setAttribute(Qt::WA_DeleteOnClose, false);
        dialog.show();
        QVERIFY(!dialog.findChild<QPlainTextEdit*>()->isVisible());
        QVERIFY(!FindButton(dialog, QStringLiteral("Send reply")));
    }

    void GraphicsQueryTimeout() {
        const auto check = [](const char* where, const char* code, const QString& summary,
                              const QString& problem) {
            BugReports::SentReport report;
            report.automatic = {{"kind", "device_lost"},
                                {"failure", {{"where", where}, {"code", code}}}};
            QCOMPARE(ReportText::What(report), summary);
            AutomaticReportView view(report.automatic, {}, {}, nullptr);
            QVERIFY(std::ranges::any_of(view.findChildren<QLabel*>(), [&](const auto* label) {
                return label->text() == problem;
            }));
        };
        for (const char* where : {"vk_present_manager.cpp", "vk_query_cache.cpp"}) {
            check(where, "", QStringLiteral("Graphics driver stopped"),
                  QStringLiteral("The graphics driver stopped working"));
        }
        check("vk_query_cache.cpp", "queries_missing", QStringLiteral("Graphics query timed out"),
              QStringLiteral("Lichii timed out waiting for graphics query results"));
    }

    void RefusedSubmit() {
        const nlohmann::json report{{"kind", "crash"}, {"failure", {{"code", "vk_error_unknown"}}}};
        AutomaticReportView view(report, {}, {}, nullptr);
        QVERIFY(std::ranges::any_of(view.findChildren<QLabel*>(), [](const auto* label) {
            return label->text() ==
                   QStringLiteral("The graphics driver refused work (VK_ERROR_UNKNOWN)");
        }));
    }

    void MemoryRequestFailed() {
        const auto check = [](const nlohmann::json& memory, const QString& problem) {
            BugReports::SentReport report;
            report.automatic = {{"kind", "out_of_memory"}};
            if (!memory.empty()) {
                report.automatic["memory"] = memory;
            }
            QCOMPARE(ReportText::What(report), problem);
            AutomaticReportView view(report.automatic, {}, {}, nullptr);
            QVERIFY(std::ranges::any_of(view.findChildren<QLabel*>(), [&](const auto* label) {
                return label->text() == problem;
            }));
        };
        check({{"refused_pc_kib", 1024},
               {"graphics_used_mib", 4100},
               {"graphics_available_mib", 4096}},
              QStringLiteral("PC memory request failed"));
        check({{"refused_graphics_kib", 1024}, {"pc_left_mib", 0}},
              QStringLiteral("Graphics memory request failed"));
        check({{"refused_pc_kib", 64}, {"refused_graphics_kib", 1024}},
              QStringLiteral("Memory request failed"));
        check({{"graphics_used_mib", 4096}, {"graphics_available_mib", 4096}},
              QStringLiteral("Memory request failed"));
        check({}, QStringLiteral("Memory request failed"));
    }

    // Someone looked at a report that has an answer, whatever the status of its problem.
    void AnsweredReportWasLookedAt() {
        const auto status = [](const char* name, const char* answer) {
            BugReports::SentReport report;
            report.sent = std::chrono::system_clock::now();
            report.outcome = BugReports::ReadOutcome({{"status", name}, {"answer", answer}});
            return ReportText::StatusOf(report, {}, false);
        };
        const auto waiting = status("received", "");
        QCOMPARE(waiting.title, QStringLiteral("Received"));
        QCOMPARE(waiting.detail, QStringLiteral("Nobody has looked at it yet"));
        const auto answered = status("received", "Which mod do you use?");
        QCOMPARE(answered.title, QStringLiteral("Answered"));
        QCOMPARE(answered.detail, QStringLiteral("Which mod do you use?"));
        QCOMPARE(status("in_progress", "Which mod do you use?").title,
                 QStringLiteral("In progress"));
    }

    // A player who said yes earlier is told what reports have now, on the card or in Big Picture.
    void AutomaticReportsNotice() {
        QWidget window;
        window.resize(1280, 720);
        window.show();
        BugReportCard card(&window, &window);
        QSignalSpy read(&card, &BugReportCard::NoticeRead);
        QSignalSpy settings(&card, &BugReportCard::SettingsRequested);
        for (const auto& [label, opened] : {std::pair{"OK", 0}, std::pair{"Change in Settings", 1},
                                            std::pair{"Close", 1}}) {
            read.clear();
            card.ShowNotice();
            QVERIFY(card.isVisible() && card.IsNotice());
            QVERIFY(!FindButton(card, QStringLiteral("See report")));
            auto* const button = FindButton(card, QString::fromLatin1(label));
            QVERIFY2(button, label);
            button->click();
            QVERIFY(!card.isVisible());
            QCOMPARE(read.count(), 1);
            QCOMPARE(settings.count(), opened);
        }

        for (const char* const label : {"OK", "Change in Settings", ""}) {
            QPointer<::AutomaticReportsNotice> dialog = new ::AutomaticReportsNotice(&window);
            QSignalSpy told(dialog, &::AutomaticReportsNotice::Read);
            QSignalSpy change(dialog, &::AutomaticReportsNotice::SettingsRequested);
            dialog->show();
            if (*label) {
                auto* const button = FindButton(*dialog, QString::fromLatin1(label));
                QVERIFY2(button, label);
                button->click();
            } else {
                dialog->reject();
            }
            QCOMPARE(told.count(), 1);
            QCOMPARE(change.count(), QLatin1String(label) == QLatin1String("Change in Settings"));
            QTRY_VERIFY(!dialog);
        }
    }

    // The first search builds the pages, and a list that it builds has to hear the search too.
    void SearchReachesListsItBuilds() {
        Spotlight::SettingsPage page(nullptr, false);
        page.AddCategory(QStringLiteral("General"), {}, QStringLiteral("gear"), Qt::magenta);
        const int category =
            page.AddCategory(QStringLiteral("Diagnostics"), {}, QStringLiteral("bug"), Qt::magenta);
        page.SetAdvancedSections(
            category,
            {{{}, {}, {QStringLiteral("automatic_reports")}, QStringLiteral("Bug reports")}});
        QString heard;
        page.SetAdvancedBuilder(category, [&] {
            auto* const list = new QWidget;
            list->setProperty("searchText", QStringLiteral("LR-7K2M-4QHX"));
            connect(&page, &Spotlight::SettingsPage::Searched, list,
                    [&heard](const QString& text) { heard = text; });
            page.AddToTab(category, QStringLiteral("Bug reports"), list);
        });
        page.resize(900, 700);
        page.show();
        page.SetCategory(0);
        page.findChild<QLineEdit*>()->setText(QStringLiteral("7K2M"));
        QTRY_COMPARE(heard, QStringLiteral("7K2M"));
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
