// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <thread>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "common/settings_enums.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/framebuffer_layout.h"
#include "core/frontend/graphics_context.h"

namespace {

class LayoutWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return {};
    }

    bool IsShown() const override {
        return true;
    }

    using EmuWindow::MapToTouchScreen;
};

struct AspectRatioGuard {
    Settings::AspectRatio previous;
    explicit AspectRatioGuard(Settings::AspectRatio ratio)
        : previous{Settings::values.aspect_ratio.GetValue()} {
        Settings::values.aspect_ratio.SetValue(ratio);
    }
    ~AspectRatioGuard() {
        Settings::values.aspect_ratio.SetValue(previous);
    }
};

} // namespace

TEST_CASE("A framebuffer layout snapshot survives a resize", "[core][framebuffer_layout]") {
    const AspectRatioGuard guard{Settings::AspectRatio::R16_9};
    LayoutWindow window;
    window.UpdateCurrentFramebufferLayout(1920, 1080);
    const auto& before = window.GetFramebufferLayout();

    std::jthread resize{[&] { window.UpdateCurrentFramebufferLayout(800, 800); }};
    resize.join();
    const auto after = window.GetFramebufferLayout();
    CHECK(before.width == 1920);
    CHECK(before.height == 1080);
    CHECK(before.screen.bottom == 1080);
    CHECK(after.width == 800);
    CHECK(after.height == 800);
    CHECK(after.screen.top == 175);
    CHECK(after.screen.bottom == 625);
    const auto [x, y] = window.MapToTouchScreen(400, 10);
    CHECK(x == 0.5f);
    CHECK(y == 0.0f);

    Settings::values.aspect_ratio.SetValue(Settings::AspectRatio::Stretch);
    window.RefreshFramebufferLayout();
    const auto refreshed = window.GetFramebufferLayout();
    CHECK(refreshed.width == 800);
    CHECK(refreshed.height == 800);
    CHECK(refreshed.screen.top == 0);
    CHECK(refreshed.screen.bottom == 800);
}

TEST_CASE("Concurrent framebuffer reads keep the screen and extent together",
          "[core][framebuffer_layout]") {
    const AspectRatioGuard guard{Settings::AspectRatio::R16_9};
    LayoutWindow window;
    window.UpdateCurrentFramebufferLayout(1920, 1080);
    const auto wide = Layout::DefaultFrameLayout(1920, 1080);
    const auto square = Layout::DefaultFrameLayout(800, 800);
    std::jthread resize{[&] {
        for (int i = 0; i < 2048; ++i) {
            window.UpdateCurrentFramebufferLayout(800, 800);
            window.UpdateCurrentFramebufferLayout(1920, 1080);
        }
    }};
    for (int i = 0; i < 4096; ++i) {
        const auto layout = window.GetFramebufferLayout();
        const auto& expected = layout.width == wide.width ? wide : square;
        REQUIRE(layout.width == expected.width);
        REQUIRE(layout.height == expected.height);
        REQUIRE(layout.screen == expected.screen);
    }
}

TEST_CASE("AspectRatio enum preserves legacy ordinals and appends 32:9",
          "[core][framebuffer_layout]") {
    CHECK(static_cast<u32>(Settings::AspectRatio::R16_9) == 0);
    CHECK(static_cast<u32>(Settings::AspectRatio::R4_3) == 1);
    CHECK(static_cast<u32>(Settings::AspectRatio::R21_9) == 2);
    CHECK(static_cast<u32>(Settings::AspectRatio::R16_10) == 3);
    CHECK(static_cast<u32>(Settings::AspectRatio::Stretch) == 4);
    CHECK(static_cast<u32>(Settings::AspectRatio::R32_9) == 5);
    CHECK(Settings::EnumMetadata<Settings::AspectRatio>::GetFirst() == Settings::AspectRatio::R16_9);
    CHECK(Settings::EnumMetadata<Settings::AspectRatio>::GetLast() == Settings::AspectRatio::R32_9);
}

TEST_CASE("EmulationAspectRatio returns height/width ratios including 32:9",
          "[core][framebuffer_layout]") {
    constexpr float window_ratio = 1440.0f / 5120.0f;
    CHECK(Layout::EmulationAspectRatio(Settings::AspectRatio::R16_9, window_ratio) ==
          Catch::Approx(9.0f / 16.0f));
    CHECK(Layout::EmulationAspectRatio(Settings::AspectRatio::R4_3, window_ratio) ==
          Catch::Approx(3.0f / 4.0f));
    CHECK(Layout::EmulationAspectRatio(Settings::AspectRatio::R21_9, window_ratio) ==
          Catch::Approx(9.0f / 21.0f));
    CHECK(Layout::EmulationAspectRatio(Settings::AspectRatio::R16_10, window_ratio) ==
          Catch::Approx(10.0f / 16.0f));
    CHECK(Layout::EmulationAspectRatio(Settings::AspectRatio::R32_9, window_ratio) ==
          Catch::Approx(9.0f / 32.0f));
    CHECK(Layout::EmulationAspectRatio(Settings::AspectRatio::Stretch, window_ratio) ==
          Catch::Approx(window_ratio));
}

TEST_CASE("DefaultFrameLayout fits 32:9 cleanly across ultrawide and standard displays",
          "[core][framebuffer_layout]") {
    const AspectRatioGuard guard{Settings::AspectRatio::R32_9};

    SECTION("Native 5120x1440 super-ultrawide fills full display with zero bars") {
        const auto layout = Layout::DefaultFrameLayout(5120, 1440);
        CHECK(layout.width == 5120);
        CHECK(layout.height == 1440);
        CHECK(layout.screen.left == 0);
        CHECK(layout.screen.top == 0);
        CHECK(layout.screen.GetWidth() == 5120);
        CHECK(layout.screen.GetHeight() == 1440);
    }

    SECTION("21:9 3440x1440 letterboxes vertically to 32:9") {
        const auto layout = Layout::DefaultFrameLayout(3440, 1440);
        CHECK(layout.screen.left == 0);
        CHECK(layout.screen.GetWidth() == 3440);
        CHECK(layout.screen.GetHeight() == 968);
        CHECK(layout.screen.top == (1440 - 968) / 2);
    }

    SECTION("21:9 2560x1080 letterboxes vertically to 32:9") {
        const auto layout = Layout::DefaultFrameLayout(2560, 1080);
        CHECK(layout.screen.left == 0);
        CHECK(layout.screen.GetWidth() == 2560);
        CHECK(layout.screen.GetHeight() == 720);
        CHECK(layout.screen.top == 180);
    }

    SECTION("5120x2160 letterboxes vertically to 32:9") {
        const auto layout = Layout::DefaultFrameLayout(5120, 2160);
        CHECK(layout.screen.left == 0);
        CHECK(layout.screen.GetWidth() == 5120);
        CHECK(layout.screen.GetHeight() == 1440);
        CHECK(layout.screen.top == 360);
    }

    SECTION("16:9 1920x1080 letterboxes vertically to 32:9") {
        const auto layout = Layout::DefaultFrameLayout(1920, 1080);
        CHECK(layout.screen.left == 0);
        CHECK(layout.screen.GetWidth() == 1920);
        CHECK(layout.screen.GetHeight() == 540);
        CHECK(layout.screen.top == 270);
    }
}
