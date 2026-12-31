// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/core.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/nvdec.h"
#include "video_core/host1x/vic.h"

namespace Tegra::Host1x {

Host1x::Host1x(Core::System& system_)
    : system{system_}
    , syncpoint_manager{}
    , memory_manager(system.DeviceMemory())
    , gmmu_manager{system, memory_manager, 32, 0, 12}
    , allocator{1 << 12}
{}

Host1x::~Host1x() = default;

void Host1x::StartDevice(s32 fd, ChannelType type, u32 syncpt) {
    std::shared_lock lifetime{lifetime_mutex};
    if (devices_stopped) {
        // Shutting down: a device started now would outlive what its lists use.
        return;
    }
    auto device = std::make_unique<Device>();
    switch (type) {
    case ChannelType::NvDec:
#ifdef LICHII_LEGACY
        std::call_once(nvdec_first_init, []() {std::this_thread::sleep_for(std::chrono::milliseconds{500});}); // HACK: For Astroneer
#endif
        device->emplace<Tegra::Host1x::Nvdec>(*this, fd, syncpt);
        break;
    case ChannelType::VIC:
#ifdef LICHII_LEGACY
        std::call_once(vic_first_init, []() {std::this_thread::sleep_for(std::chrono::milliseconds{500});}); // HACK: For Astroneer
#endif
        device->emplace<Tegra::Host1x::Vic>(*this, fd, syncpt);
        break;
    default:
        LOG_ERROR(HW_GPU, "Unimplemented host1x device {}", u32(type));
        return;
    }
    std::scoped_lock l{devices_mutex};
    devices.insert_or_assign(fd, std::move(device));
}

void Host1x::StopDevice(s32 fd, ChannelType type) {
    std::shared_lock lifetime{lifetime_mutex};
    // Destroyed on return, after devices_mutex: that waits for the device's thread.
    std::unique_ptr<Device> device;
    std::scoped_lock l{devices_mutex};
    if (auto const it = devices.find(fd); it != devices.end()) {
        device = std::move(it->second);
        devices.erase(it);
    }
}

void Host1x::StopDevices() {
    // Waits for the devices that StartDevice and StopDevice are busy with.
    std::unique_lock lifetime{lifetime_mutex};
    devices_stopped = true;
    // Destroyed on return, after devices_mutex and before lifetime_mutex.
    decltype(devices) stopped;
    std::scoped_lock l{devices_mutex};
    stopped.swap(devices);
}

} // namespace Tegra::Host1x
