// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/precompiled_memory.h"
#include "common/settings.h"

namespace Common {

bool IsHostLowMemoryForPrecompiled() {
    // The RAM does not change while the emulator runs; the setting can.
    static const HostRam ram = GetHostRam();
    return IsLowMemoryForPrecompiled(ram, Settings::values.precompiled_memory.GetValue());
}

Settings::PrecompiledPrepare PrecompiledPrepareInEffect() {
    return EffectivePrecompiledPrepare(Settings::values.precompiled_prepare.GetValue(),
                                       IsHostLowMemoryForPrecompiled());
}

} // namespace Common
