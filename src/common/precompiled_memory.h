// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"
#include "common/memory_detect.h"
#include "common/settings_enums.h"

namespace Common {

/// Installed RAM under which a machine is low on memory for precompiled shaders. The Steam Deck
/// (16 GiB, shared with its GPU) is under it; the PC the feature was measured on (64 GiB) is far
/// over it.
inline constexpr u64 PrecompiledLowMemoryInstalled = u64{24} << 30;

/// The same line for the memory the OS manages, when the installed amount is unknown. The Steam
/// Deck's Linux manages 11.5 GiB of its 16.
inline constexpr u64 PrecompiledLowMemoryManaged = u64{20} << 30;

/// Free memory a build of precompiled shaders from play may need: the Steam Deck's peaked at
/// 5.6 GB resident. A low-memory machine with less free does not start one.
inline constexpr u64 PrecompiledBuildMemory = u64{6} << 30;

/// Whether precompiled shaders are kept off the time a game runs on this machine: preparing them
/// while playing took the Steam Deck's memory and CPU from the game for hours. `memory` is the
/// precompiled_memory setting; Auto decides by the RAM, and unknown RAM is not low.
[[nodiscard]] constexpr bool IsLowMemoryForPrecompiled(HostRam ram,
                                                       Settings::PrecompiledMemory memory) {
    switch (memory) {
    case Settings::PrecompiledMemory::Low:
        return true;
    case Settings::PrecompiledMemory::Ample:
        return false;
    default:
        return ram.bytes != 0 && ram.bytes < (ram.installed ? PrecompiledLowMemoryInstalled
                                                            : PrecompiledLowMemoryManaged);
    }
}

/// The preparation a stored Prepare precompiled shaders value gives. On a low-memory machine
/// nothing is prepared while a game runs: Before the game starts stays, and While playing, the
/// default, is Never. The stored value is left as it is.
[[nodiscard]] constexpr Settings::PrecompiledPrepare EffectivePrecompiledPrepare(
    Settings::PrecompiledPrepare stored, bool low_memory) {
    if (low_memory && stored != Settings::PrecompiledPrepare::BeforeStart) {
        return Settings::PrecompiledPrepare::Never;
    }
    return stored;
}

/// IsLowMemoryForPrecompiled for this host and the current precompiled_memory setting.
[[nodiscard]] bool IsHostLowMemoryForPrecompiled();

/// EffectivePrecompiledPrepare of the current Prepare precompiled shaders value on this host.
[[nodiscard]] Settings::PrecompiledPrepare PrecompiledPrepareInEffect();

} // namespace Common
