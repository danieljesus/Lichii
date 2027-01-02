// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "input_common/drivers/gc_adapter.h"

namespace InputCommon {

class GCAdapterTestAccess {
public:
    GCAdapterTestAccess() {
        for (std::size_t port = 0; port < adapter.pads.size(); ++port) {
            auto& id = adapter.pads[port].identifier;
            id.port = port;
            adapter.PreSetController(id);
        }
    }

    void Report(bool first_connected, bool held) {
        GCAdapter::AdapterPayload report{0x21};
        for (const auto port : {1, 3}) {
            if (port == 1 && !first_connected) {
                continue;
            }
            const auto offset = 1 + 9 * port;
            report[offset] = 0x14;
            report[offset + 1] = held;
            report[offset + 3] = held ? 208 : 128;
            report[offset + 4] = report[offset + 5] = report[offset + 6] = 128;
        }
        adapter.UpdateControllers(report);
    }

    GCAdapter adapter;
};

TEST_CASE("Removing a GameCube pad releases its input but not the next pad", "[gc_adapter]") {
    GCAdapterTestAccess fixture;
    auto& adapter = fixture.adapter;
    const PadIdentifier first{.port = 1};
    const PadIdentifier second{.port = 3};
    constexpr int ButtonA = 0x100;
    constexpr int StickX = 0;

    for (int i = 0; i < 5; ++i) {
        fixture.Report(true, false);
    }
    fixture.Report(true, true);
    REQUIRE(adapter.GetButton(first, ButtonA));
    REQUIRE(adapter.GetAxis(first, StickX) > 0.5f);
    REQUIRE(adapter.GetButton(second, ButtonA));
    REQUIRE(adapter.GetAxis(second, StickX) > 0.5f);

    int releases{};
    const auto callback =
        adapter.SetCallback({first, EngineInputType::Button, ButtonA, {[&] { ++releases; }}});
    fixture.Report(false, true);
    fixture.Report(false, true);
    adapter.DeleteCallback(callback);
    CHECK(releases == 1);
    CHECK_FALSE(adapter.GetButton(first, ButtonA));
    CHECK(adapter.GetAxis(first, StickX) == 0.0f);
    CHECK(adapter.GetButton(second, ButtonA));
    CHECK(adapter.GetAxis(second, StickX) > 0.5f);
    const auto devices = adapter.GetInputDevices();
    REQUIRE(devices.size() == 1);
    CHECK(devices.front().Get("port", -1) == 3);

    fixture.Report(true, false);
    CHECK_FALSE(adapter.GetButton(first, ButtonA));
    fixture.Report(true, true);
    CHECK(adapter.GetButton(first, ButtonA));
}

} // namespace InputCommon
