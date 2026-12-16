// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <memory>

#include <catch2/catch_test_macros.hpp>
#include "common/literals.h"
#include "common/precompiled_memory.h"
#include "common/scope_exit.h"
#include "common/settings.h"

using namespace Common::Literals;
using Common::EffectivePrecompiledPrepare;
using Common::HostRam;
using Common::IsLowMemoryForPrecompiled;
using Memory = Settings::PrecompiledMemory;
using Prepare = Settings::PrecompiledPrepare;

namespace {

struct Machine {
    const char* name;
    HostRam ram;
    bool low; ///< With precompiled_memory Auto
};

// The measured machines, either side of both lines, and a host whose RAM is unknown.
constexpr std::array machines{
    Machine{"Steam Deck, udev's installed 16 GiB", {16_GiB, true}, true},
    Machine{"Steam Deck without udev, 11.5 GiB managed", {11_GiB + 512_MiB, false}, true},
    Machine{"Mac mini, hw.memsize 16 GiB (macOS counts it installed)", {16_GiB, true}, true},
    Machine{"just under the installed line", {24_GiB - 1_MiB, true}, true},
    Machine{"24 GiB installed", {24_GiB, true}, false},
    Machine{"just under the managed line", {20_GiB - 1_MiB, false}, true},
    Machine{"20 GiB managed", {20_GiB, false}, false},
    Machine{"32 GiB installed", {32_GiB, true}, false},
    Machine{"the measured PC, 64 GiB installed", {64_GiB, true}, false},
    Machine{"unknown RAM", {0, false}, false},
};

constexpr std::array memories{Memory::Auto, Memory::Low, Memory::Ample};
constexpr std::array prepares{Prepare::WhilePlaying, Prepare::BeforeStart, Prepare::Never};

} // namespace

TEST_CASE("Precompiled memory: the lines are 24 GiB installed and 20 GiB managed",
          "[precompiled_memory]") {
    STATIC_REQUIRE(Common::PrecompiledLowMemoryInstalled == 24_GiB);
    STATIC_REQUIRE(Common::PrecompiledLowMemoryManaged == 20_GiB);
}

TEST_CASE("Precompiled memory: RAM x stored setting x override", "[precompiled_memory]") {
    for (const Machine& machine : machines) {
        for (const Memory memory : memories) {
            const bool low = IsLowMemoryForPrecompiled(machine.ram, memory);
            INFO(machine.name << ", precompiled_memory " << static_cast<int>(memory));
            const bool expected_low = memory == Memory::Low     ? true
                                      : memory == Memory::Ample ? false
                                                                : machine.low;
            CHECK(low == expected_low);
            for (const Prepare stored : prepares) {
                INFO("stored precompiled_prepare " << static_cast<int>(stored));
                const Prepare effective = EffectivePrecompiledPrepare(stored, low);
                if (!expected_low) {
                    // Every other machine keeps exactly the stored value.
                    CHECK(effective == stored);
                } else if (stored == Prepare::BeforeStart) {
                    CHECK(effective == Prepare::BeforeStart);
                } else {
                    // While playing, the default, is never chosen there.
                    CHECK(effective == Prepare::Never);
                }
                CHECK((low && effective == Prepare::WhilePlaying) == false);
            }
        }
    }
}

TEST_CASE("Precompiled memory: the host reads the setting and keeps the stored value",
          "[precompiled_memory]") {
    auto& values = Settings::values;
    const Memory memory = values.precompiled_memory.GetValue();
    const Prepare prepare = values.precompiled_prepare.GetValue();
    SCOPE_EXIT {
        values.precompiled_memory.SetValue(memory);
        values.precompiled_prepare.SetValue(prepare);
    };
    const auto in_effect = [&] {
        return EffectivePrecompiledPrepare(values.precompiled_prepare.GetValue(),
                                           Common::IsHostLowMemoryForPrecompiled());
    };
    values.precompiled_memory.SetValue(Memory::Low);
    CHECK(Common::IsHostLowMemoryForPrecompiled());
    values.precompiled_prepare.SetValue(Prepare::WhilePlaying);
    CHECK(in_effect() == Prepare::Never);
    // Read, never rewritten: the profile keeps While playing for a machine with more memory.
    CHECK(values.precompiled_prepare.GetValue() == Prepare::WhilePlaying);
    values.precompiled_prepare.SetValue(Prepare::BeforeStart);
    CHECK(in_effect() == Prepare::BeforeStart);

    values.precompiled_memory.SetValue(Memory::Ample);
    CHECK_FALSE(Common::IsHostLowMemoryForPrecompiled());
    values.precompiled_prepare.SetValue(Prepare::WhilePlaying);
    CHECK(in_effect() == Prepare::WhilePlaying);
}

TEST_CASE("Precompiled memory: Auto by default, and global only", "[precompiled_memory]") {
    const auto settings = std::make_unique<Settings::Values>();
    CHECK(settings->precompiled_memory.GetValue() == Memory::Auto);
    CHECK(settings->precompiled_prepare.GetValue() == Prepare::WhilePlaying);
    // Not switchable, so neither a game's config nor Use recommended settings
    // (ForEachRecommendedSetting takes switchable settings only) can change it.
    CHECK_FALSE(settings->precompiled_memory.Switchable());
}
