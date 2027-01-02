// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <fstream>
#include <memory>

#include <QSemaphore>
#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/hle/service/am/applet_manager.h"
#include "qt_common/qt_common.h"
#include "tests/core/sleeping_nro.h"
#include "tests/core/system_test_context.h"

TEST_CASE("Pausing after stop does not wait for a worker that has left", "[qt][pause]") {
    EmuThread thread;
    thread.ForceStop();
    CHECK_FALSE(thread.SetRunning(false));
}

TEST_CASE("Pause still holds when the worker never saw the intervening resume", "[qt][pause]") {
    ScopedSystemTestContext environment;
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
    Settings::values.sink_id.SetValue(Settings::AudioEngine::Null);
    Settings::values.use_multi_core.SetValue(true);
    const auto path = environment.Directory() / "sleep.nro";
    const auto nro = Tests::SleepingNro();
    std::ofstream{path, std::ios::binary}.write(reinterpret_cast<const char*>(nro.data()),
                                                static_cast<std::streamsize>(nro.size()));

    Tests::HeadlessWindow window;
    QtCommon::system = std::make_unique<Core::System>();
    SCOPE_EXIT { QtCommon::system.reset(); };
    REQUIRE(QtCommon::system->Initialize());
    Service::AM::FrontendAppletParameters params{
        .applet_id = Service::AM::AppletId::Application,
        .applet_type = Service::AM::AppletType::Application,
    };
    REQUIRE(QtCommon::system->Load(window, Common::FS::PathToUTF8String(path), params) ==
            Core::SystemResultStatus::Success);

    QSemaphore paused;
    QSemaphore resume;
    QSemaphore resumed;
    EmuThread thread;
    QObject::connect(&thread, &EmuThread::DebugModeEntered, &thread, [&] {
        paused.release();
        resume.acquire();
    }, Qt::DirectConnection);
    QObject::connect(&thread, &EmuThread::DebugModeLeft, &thread, [&] { resumed.release(); },
                     Qt::DirectConnection);
    thread.start();
    CHECK(thread.SetRunning(false));
    paused.acquire();
    CHECK(QtCommon::system->IsPaused());
    CHECK(thread.SetRunning(true));
    CHECK(thread.SetRunning(false));
    CHECK(QtCommon::system->IsPaused());
    CHECK_FALSE(thread.IsRunning());
    resume.release();
    CHECK(thread.SetRunning(true));
    resumed.acquire();
    thread.ForceStop();
    thread.wait();
}

#if !defined(QT_STATICPLUGIN) || defined(__APPLE__)
#define VMA_IMPLEMENTATION
#include "video_core/vulkan_common/vma.h"
#endif
