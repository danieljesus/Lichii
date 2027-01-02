// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include "common/common_types.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/frontend/emu_window.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "hid_core/frontend/emulated_console.h"
#include "hid_core/frontend/emulated_devices.h"
#include "hid_core/hid_core.h"
#include "hid_core/resources/six_axis/seven_six_axis.h"

namespace Service::HID {
SevenSixAxis::SevenSixAxis(Core::System& system_)
    : ControllerBase{system_.HIDCore()}, system{system_} {
    console = hid_core.GetEmulatedConsole();
}

SevenSixAxis::~SevenSixAxis() = default;

void SevenSixAxis::OnInit() {}
void SevenSixAxis::OnRelease() {}

void SevenSixAxis::OnUpdate(const Core::Timing::CoreTiming& core_timing) {
    std::scoped_lock lock{mutex};
    if (!IsControllerActivated() || transfer_memory == 0) {
        seven_sixaxis_lifo.buffer_count = 0;
        seven_sixaxis_lifo.buffer_tail = 0;
        return;
    }
    // Look the owner up each time, it may have closed without finalizing the sensor.
    auto owner = system.Kernel().GetProcessByProcessId(transfer_memory_owner_id);
    if (owner.IsNull()) {
        transfer_memory = 0;
        seven_sixaxis_lifo.buffer_count = 0;
        seven_sixaxis_lifo.buffer_tail = 0;
        return;
    }

    const auto& last_entry = seven_sixaxis_lifo.ReadCurrentEntry().state;
    next_seven_sixaxis_state.sampling_number = last_entry.sampling_number + 1;

    const auto motion_status = console->GetMotion();
    last_global_timestamp = core_timing.GetGlobalTimeNs().count();

    // This value increments every time the switch goes to sleep
    next_seven_sixaxis_state.unknown = 1;
    next_seven_sixaxis_state.timestamp = last_global_timestamp - last_saved_timestamp;
    next_seven_sixaxis_state.accel = motion_status.accel;
    next_seven_sixaxis_state.gyro = motion_status.gyro;
    next_seven_sixaxis_state.quaternion = {
        motion_status.quaternion[1],
        motion_status.quaternion[0],
        -motion_status.quaternion[3],
        -motion_status.quaternion[2],
    };
    seven_sixaxis_lifo.WriteNextEntry(next_seven_sixaxis_state);
    owner->GetMemory().WriteBlock(transfer_memory, &seven_sixaxis_lifo, sizeof(seven_sixaxis_lifo));
}

void SevenSixAxis::SetTransferMemoryAddress(Common::ProcessAddress t_mem, Kernel::KProcess* owner) {
    std::scoped_lock lock{mutex};
    transfer_memory = owner != nullptr ? t_mem : Common::ProcessAddress{};
    transfer_memory_owner_id = owner != nullptr ? owner->GetProcessId() : 0;
}

void SevenSixAxis::ClearTransferMemoryAddress(u64 aruid) {
    std::scoped_lock lock{mutex};
    if (transfer_memory_owner_id == aruid) {
        transfer_memory = 0;
    }
}

void SevenSixAxis::ResetTimestamp() {
    std::scoped_lock lock{mutex};
    last_saved_timestamp = last_global_timestamp;
}

} // namespace Service::HID
