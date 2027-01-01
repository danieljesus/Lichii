// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <filesystem>
#include <random>
#include <thread>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/fs/path_util.h"
#include "common/scope_exit.h"
#include "frontend_common/play_time_manager.h"
#include "tests/common/restore_eden_path.h"
#include "tests/common/temp_dir.h"

namespace {

TEST_CASE("A play time manager that changed nothing does not save over newer play times",
          "[frontend_common]") {
    // pdm:qry's manager reads the file when the services start and never changes it; the
    // frontend's records the session and saves it at the stop. Closing the services then saved
    // pdm:qry's copy over it, so the session's play time was gone from the file.
    const auto original = Common::FS::GetEdenPath(Common::FS::EdenPath::PlayTimeDir);
    // SetEdenPath keeps only an existing folder, and a fresh profile has not made the play time
    // folder yet: make it before the mapping changes, so it can always be restored.
    std::error_code make_error;
    std::filesystem::create_directories(original, make_error);
    REQUIRE(std::filesystem::is_directory(original));
    const auto directory = std::filesystem::temp_directory_path() /
                           fmt::format("lichii-play-time-{}", std::random_device{}());
    REQUIRE(std::filesystem::create_directories(directory));
    Common::FS::SetEdenPath(Common::FS::EdenPath::PlayTimeDir, directory);
    SCOPE_EXIT {
        Common::FS::SetEdenPath(Common::FS::EdenPath::PlayTimeDir, original);
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    };

    constexpr u64 program_id = 0x0400486024DEC000;
    {
        PlayTime::PlayTimeManager frontend;
        frontend.SetPlayTime(program_id, 600);
    }
    {
        PlayTime::PlayTimeManager query_service; // made when the services start
        PlayTime::PlayTimeManager frontend;
        frontend.SetPlayTime(program_id, 1200); // the session, saved at the stop
        // frontend is destroyed first, then query_service, as when the services close later.
    }
    const PlayTime::PlayTimeManager reader;
    CHECK(reader.GetPlayTime(program_id) == 1200);
}

TEST_CASE("A running play timer credits each program across an application change",
          "[frontend_common]") {
    using namespace std::chrono_literals;
    constexpr auto path = Common::FS::EdenPath::PlayTimeDir;
    const auto original = Common::FS::GetEdenPath(path);
    Tests::TempDir directory{"lichii-play-time-switch"};
    Common::FS::SetEdenPath(path, directory.Path());
    SCOPE_EXIT { Tests::RestoreEdenPath(path, original); };

    constexpr u64 first = 0x0100000000210000;
    constexpr u64 second = 0x0100000000220000;
    PlayTime::PlayTimeManager timer;
    timer.SetProgramId(first);
    timer.Start();
    std::this_thread::sleep_for(1500ms);
    timer.SetProgramId(second);
    std::this_thread::sleep_for(1500ms);
    timer.Stop();

    const PlayTime::PlayTimeManager reader;
    CHECK(reader.GetPlayTime(first) >= 1);
    CHECK(reader.GetPlayTime(second) >= 1);
}

} // namespace
