// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/input.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "input_common/drivers/joycon.h"
#include "input_common/helpers/joycon_driver.h"

using namespace InputCommon::Joycon;
using Common::Input::DriverResult;

// The SDL calls the driver makes, answered by a controller that never stops sending reports.
struct SDL_hid_device {
    std::mutex mutex;
    std::optional<SubCommandResponse> reply;
    std::atomic<bool> plugged_in{true};
    bool answer_subcommands{true};
    u8 color{};
    std::atomic<int> opened{};
    std::atomic<int> closed{};
    std::atomic<int> used_while_closed{};
    bool can_be_opened{true};

    int Open() const {
        return opened - closed;
    }
};

namespace {
// By the path that hidapi gives.
std::map<std::string, SDL_hid_device> devices;

// A text that ends where the memory that can be read does, or with other data after it.
class ListedText {
public:
    ListedText(const std::wstring& text, wchar_t after) {
#ifdef _WIN32
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        page_size = info.dwPageSize;
        memory = static_cast<u8*>(
            VirtualAlloc(nullptr, 2 * page_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        REQUIRE(memory != nullptr);
        DWORD previous{};
        REQUIRE(VirtualProtect(memory + page_size, page_size, PAGE_NOACCESS, &previous));
#else
        page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
        void* const mapped = mmap(nullptr, 2 * page_size, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        REQUIRE(mapped != MAP_FAILED);
        memory = static_cast<u8*>(mapped);
        REQUIRE(mprotect(memory + page_size, page_size, PROT_NONE) == 0);
#endif
        const size_t extra = after == L'\0' ? 0 : 16;
        auto* const end = reinterpret_cast<wchar_t*>(memory + page_size);
        std::fill(end - extra, end, after);
        data = end - extra - text.size() - 1;
        std::copy_n(text.c_str(), text.size() + 1, data);
    }
    ~ListedText() {
#ifdef _WIN32
        VirtualFree(memory, 0, MEM_RELEASE);
#else
        munmap(memory, 2 * page_size);
#endif
    }
    ListedText(const ListedText&) = delete;
    ListedText& operator=(const ListedText&) = delete;

    wchar_t* data{};

private:
    u8* memory{};
    size_t page_size{};
};

// What hidapi finds each time that it looks for controllers.
struct Listed {
    std::string path;
    std::unique_ptr<ListedText> serial_number;
    SDL_hid_device_info info{};
};
std::list<Listed> listed;
std::atomic<int> finished_scans;
std::atomic<int> close_calls;
int init_result{};
std::atomic<int> init_calls;
std::atomic<int> exit_calls;
std::atomic<int> open_at_exit;
} // namespace

int SDL_hid_init() {
    ++init_calls;
    return init_result;
}

int SDL_hid_exit() {
    ++exit_calls;
    open_at_exit = 0;
    for (const auto& [path, device] : devices) {
        open_at_exit += device.Open();
    }
    return 0;
}

SDL_hid_device_info* SDL_hid_enumerate(unsigned short, unsigned short) {
    return listed.empty() ? nullptr : &listed.front().info;
}

void SDL_hid_free_enumeration(SDL_hid_device_info*) {
    ++finished_scans;
}

SDL_hid_device* SDL_hid_open_path(const char* path) {
    auto& device = devices.at(path);
    if (!device.can_be_opened) {
        return nullptr;
    }
    ++device.opened;
    return &device;
}

int SDL_hid_close(SDL_hid_device* device) {
    ++close_calls;
    if (!device) {
        return -1;
    }
    ++device->closed;
    return 0;
}

// The first one with that serial number, or the first one if it is null.
SDL_hid_device* SDL_hid_open(unsigned short, unsigned short, const wchar_t* serial_number) {
    for (const auto& entry : listed) {
        const wchar_t* const other = entry.info.serial_number;
        if (!serial_number || (other && std::wstring{other} == serial_number)) {
            return SDL_hid_open_path(entry.info.path);
        }
    }
    return nullptr;
}

int SDL_hid_set_nonblocking(SDL_hid_device*, int) {
    return 0;
}

int SDL_hid_write(SDL_hid_device* device, const unsigned char* data, size_t length) {
    if (!device) {
        return -1;
    }
    if (device->Open() != 1) {
        ++device->used_while_closed;
    }
    SubCommandPacket packet{};
    std::memcpy(&packet, data, std::min(length, sizeof(packet)));
    if (device->answer_subcommands && packet.output_report == OutputReport::RUMBLE_AND_SUBCMD) {
        SubCommandResponse reply{};
        reply.input_report.report_mode = ReportMode::SUBCMD_REPLY;
        reply.sub_command = packet.sub_command;
        if (packet.sub_command == SubCommand::SPI_FLASH_READ) {
            std::memcpy(reply.command_data.data(), packet.command_data.data(),
                        sizeof(ReadSpiPacket));
            if (reply.spi_address == SpiAddress::COLOR_DATA) {
                std::fill(reply.command_data.begin() + sizeof(ReadSpiPacket),
                          reply.command_data.end(), device->color);
            }
        }
        std::scoped_lock lock{device->mutex};
        device->reply = reply;
    }
    return static_cast<int>(length);
}

int SDL_hid_read_timeout(SDL_hid_device* device, unsigned char* data, size_t length, int) {
    if (!device) {
        return -1;
    }
    if (device->Open() != 1) {
        ++device->used_while_closed;
    }
    if (!device->plugged_in) {
        return -1;
    }
    {
        std::scoped_lock lock{device->mutex};
        if (device->reply) {
            const size_t size = std::min(length, sizeof(*device->reply));
            std::memcpy(data, &*device->reply, size);
            device->reply.reset();
            return static_cast<int>(size);
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
    InputReportActive report{};
    report.report_mode = ReportMode::STANDARD_FULL_60HZ;
    std::memcpy(data, &report, std::min(length, sizeof(report)));
    return static_cast<int>(sizeof(report));
}

namespace {
constexpr u16 LeftJoycon = 0x2006;
constexpr u16 RightJoycon = 0x2007;
constexpr u16 ProController = 0x2009;

// What one connection received. The battery comes last in a report.
struct Received {
    std::atomic<u32> color{};
    std::atomic<int> buttons{};
    std::atomic<int> sticks{};
    std::atomic<int> motions{};
    std::atomic<int> reports{};
    std::atomic<int> disconnects{};

    JoyconCallbacks Callbacks() {
        return {
            .on_battery_data = [this](Battery) { ++reports; },
            .on_color_data = [this](Color value) { color = value.body; },
            .on_button_data = [this](int, bool) { ++buttons; },
            .on_stick_data = [this](int, f32) { ++sticks; },
            .on_motion_data = [this](int, const MotionData&) { ++motions; },
            .on_ring_data = [](f32) {},
            .on_amiibo_data = [](const TagInfo&) {},
            .on_camera_data = [](const std::vector<u8>&, IrsResolution) {},
            .on_disconnect = [this] { ++disconnects; },
        };
    }
};

template <typename Condition>
bool WaitFor(Condition condition) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (!condition()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return true;
}

SDL_hid_device& PlugIn(const std::string& path, u8 color) {
    auto& device = devices[path];
    device.color = color;
    device.answer_subcommands = true;
    device.plugged_in = true;
    return device;
}

void Connect(JoyconDriver& driver, u16 product, std::string path, Received& received) {
    std::wstring serial{path.begin(), path.end()};
    SDL_hid_device_info info{};
    info.vendor_id = 0x057e;
    info.product_id = product;
    info.serial_number = serial.data();
    info.path = path.data();
    REQUIRE(driver.RequestDeviceAccess(&info) == DriverResult::Success);
    REQUIRE(driver.InitializeDevice(received.Callbacks()) == DriverResult::Success);
}

struct Pad {
    std::string path;
    std::optional<std::wstring> serial_number;
    /// What is in memory after the serial number. Nothing: it can't be read.
    wchar_t after{};
};

/// How many times each path is opened when the driver finds these controllers, one after another.
std::map<std::string, int> Scan(u16 product, const std::vector<Pad>& pads) {
    devices.clear();
    listed.clear();
    for (const auto& pad : pads) {
        PlugIn(pad.path, 0x77);
        auto& entry = listed.emplace_back();
        entry.path = pad.path;
        entry.info.path = entry.path.data();
        entry.info.vendor_id = 0x057e;
        entry.info.product_id = product;
        if (pad.serial_number) {
            entry.serial_number = std::make_unique<ListedText>(*pad.serial_number, pad.after);
            entry.info.serial_number = entry.serial_number->data;
        }
    }
    for (auto entry = listed.begin(); entry != listed.end(); ++entry) {
        const auto next = std::next(entry);
        entry->info.next = next == listed.end() ? nullptr : &next->info;
    }
    SCOPE_EXIT {
        listed.clear();
    };

    const bool joycons_enabled = Settings::values.enable_joycon_driver.GetValue();
    Settings::values.enable_joycon_driver.SetValue(true);
    SCOPE_EXIT {
        Settings::values.enable_joycon_driver.SetValue(joycons_enabled);
    };
    finished_scans = 0;
    {
        InputCommon::Joycons driver{"joycon"};
        REQUIRE(WaitFor([] { return finished_scans > 0; }));
    }
    std::map<std::string, int> opened;
    for (const auto& [path, device] : devices) {
        opened[path] = device.opened;
    }
    return opened;
}

using Opened = std::map<std::string, int>;
} // namespace

TEST_CASE("A controller that already sends reports is read from its first one", "[joycon_driver]") {
    const auto [product, buttons, sticks, motions] =
        GENERATE(Catch::Generators::table<u16, int, int, int>({
            {LeftJoycon, 11, 2, 1},
            {RightJoycon, 11, 2, 1},
            {ProController, 18, 4, 2},
        }));
    CAPTURE(product);
    PlugIn("first-report", 0x11);
    Received received;
    JoyconDriver driver{0};
    Connect(driver, product, "first-report", received);

    REQUIRE(WaitFor([&] { return received.reports >= 3; }));
    driver.Stop();
    CHECK(received.color == 0x111111);
    CHECK(received.buttons == received.reports * buttons);
    CHECK(received.sticks == received.reports * sticks);
    CHECK(received.motions == received.reports * motions);
}

TEST_CASE("A reconnected controller reports to its new callbacks only", "[joycon_driver]") {
    std::array<Received, 20> connections;
    auto& device = PlugIn("reconnected-pad", 0x22);
    JoyconDriver driver{0};
    Connect(driver, LeftJoycon, "reconnected-pad", connections[0]);
    REQUIRE(WaitFor([&] { return connections[0].reports > 0; }));

    for (size_t i = 1; i < connections.size(); ++i) {
        CAPTURE(i);
        device.plugged_in = false;
        REQUIRE(WaitFor([&] { return !driver.IsConnected(); }));
        CHECK(connections[i - 1].disconnects == 1);
        const int previous_reports = connections[i - 1].reports;

        PlugIn("reconnected-pad", 0x33);
        Connect(driver, LeftJoycon, "reconnected-pad", connections[i]);
        REQUIRE(WaitFor([&] { return connections[i].reports > 0; }));
        CHECK(connections[i].color == 0x333333);
        CHECK(connections[i - 1].reports == previous_reports);
        CHECK(connections[i].disconnects == 0);
    }
}

TEST_CASE("A second controller joins while the first one is read", "[joycon_driver]") {
    PlugIn("left-joycon-1", 0x44);
    PlugIn("right-joycon-1", 0x55);
    Received left;
    Received right;
    JoyconDriver left_driver{0};
    JoyconDriver right_driver{0};
    Connect(left_driver, LeftJoycon, "left-joycon-1", left);
    REQUIRE(WaitFor([&] { return left.reports > 0; }));

    Connect(right_driver, RightJoycon, "right-joycon-1", right);
    const int left_reports = left.reports;
    REQUIRE(WaitFor([&] { return right.reports > 0 && left.reports > left_reports; }));
    CHECK(left.color == 0x444444);
    CHECK(right.color == 0x555555);
}

TEST_CASE("An input-only controller still reports buttons, sticks, and motion", "[joycon_driver]") {
    const auto [product, expected_type, buttons, sticks, motions] =
        GENERATE(Catch::Generators::table<u16, ControllerType, int, int, int>({
            {LeftJoycon, ControllerType::Left, 11, 2, 1},
            {RightJoycon, ControllerType::Right, 11, 2, 1},
            {ProController, ControllerType::Pro, 18, 4, 2},
        }));
    CAPTURE(product);
    auto& device = PlugIn("input-only", 0x66);
    device.answer_subcommands = false;
    Received received;
    JoyconDriver driver{0};
    Connect(driver, product, "input-only", received);

    REQUIRE(WaitFor([&] { return received.reports >= 3; }));
    driver.Stop();
    CHECK(driver.GetDeviceType() == expected_type);
    CHECK(received.buttons == received.reports * buttons);
    CHECK(received.sticks == received.reports * sticks);
    CHECK(received.motions == received.reports * motions);
}

TEST_CASE("Controllers of the same side are told apart by their whole serial number",
          "[joycon_driver]") {
    const u16 product = GENERATE(LeftJoycon, RightJoycon);
    CAPTURE(product);
    CHECK(Scan(product, {{"a", L"98:b6:e9:00:00:01"}, {"b", L"98:b6:e9:00:00:02"}}) ==
          Opened{{"a", 1}, {"b", 1}});
    CHECK(Scan(product, {{"a", L"98b6"}, {"b", L"98b6e9000002"}}) == Opened{{"a", 1}, {"b", 1}});
}

TEST_CASE("A controller that is listed again is not opened again", "[joycon_driver]") {
    // A long serial number, a short one, and none. The memory after it is not part of it.
    const auto serial_number = GENERATE(
        std::optional<std::wstring>{L"98:b6:e9:00:00:01"}, std::optional<std::wstring>{L"1"},
        std::optional<std::wstring>{L""}, std::optional<std::wstring>{});
    CAPTURE(serial_number.has_value(), serial_number.value_or(L"").size());
    CHECK(Scan(LeftJoycon, {{"a", serial_number, L'x'}, {"a", serial_number, L'y'}}) ==
          Opened{{"a", 1}});
}

TEST_CASE("A controller with one serial number and two paths is opened once", "[joycon_driver]") {
    CHECK(Scan(LeftJoycon, {{"a", L"98:b6:e9:00:00:01"}, {"b", L"98:b6:e9:00:00:01"}}) ==
          Opened{{"a", 1}, {"b", 0}});
}

TEST_CASE("Controllers with no serial number are told apart by their paths", "[joycon_driver]") {
    CHECK(Scan(LeftJoycon, {{"a", L"", L'x'}, {"b", L"", L'y'}}) == Opened{{"a", 1}, {"b", 1}});
    CHECK(Scan(LeftJoycon, {{"a", {}}, {"b", {}}}) == Opened{{"a", 1}, {"b", 1}});
    CHECK(Scan(LeftJoycon, {{"a", L"", L'x'}, {"b", {}}, {"c", L"98b6e9000001"}}) ==
          Opened{{"a", 1}, {"b", 1}, {"c", 1}});
}

TEST_CASE("Nothing is read past the end of a serial number", "[joycon_driver]") {
    const std::wstring serial_number = GENERATE(L"", L"1", L"12");
    CAPTURE(serial_number.size());
    CHECK(Scan(LeftJoycon, {{"a", serial_number}}) == Opened{{"a", 1}});
}

TEST_CASE("A controller with no serial number can be opened", "[joycon_driver]") {
    PlugIn("no-serial-number", 0x88);
    std::string path{"no-serial-number"};
    SDL_hid_device_info info{};
    info.vendor_id = 0x057e;
    info.product_id = LeftJoycon;
    info.path = path.data();
    JoyconDriver driver{0};
    CHECK(driver.RequestDeviceAccess(&info) == DriverResult::Success);
    CHECK(devices.at(path).opened == 1);
}

TEST_CASE("A controller that reconnects is open only once", "[joycon_driver]") {
    devices.clear();
    std::array<Received, 10> connections;
    auto& device = PlugIn("closed-pad", 0x11);
    JoyconDriver driver{0};
    for (int i = 0; i < static_cast<int>(connections.size()); ++i) {
        CAPTURE(i);
        PlugIn("closed-pad", 0x11);
        Connect(driver, LeftJoycon, "closed-pad", connections[i]);
        REQUIRE(WaitFor([&] { return connections[i].reports > 0; }));
        CHECK(device.Open() == 1);

        device.plugged_in = false;
        REQUIRE(WaitFor([&] { return !driver.IsConnected(); }));
        CHECK(device.Open() == 0);
        CHECK(device.closed == i + 1);
    }

    // What still asks for the last controller doesn't reach it.
    CHECK(driver.SetLedConfig(1) == DriverResult::ErrorWritingData);
    CHECK(device.used_while_closed == 0);
}

TEST_CASE("Stopping the driver closes its controller once", "[joycon_driver]") {
    devices.clear();
    const bool initialized = GENERATE(true, false);
    CAPTURE(initialized);
    auto& device = PlugIn("stopped-pad", 0x22);
    Received received;
    {
        JoyconDriver driver{0};
        if (initialized) {
            Connect(driver, LeftJoycon, "stopped-pad", received);
            REQUIRE(WaitFor([&] { return received.reports > 0; }));
        } else {
            std::string path{"stopped-pad"};
            SDL_hid_device_info info{};
            info.vendor_id = 0x057e;
            info.product_id = LeftJoycon;
            info.path = path.data();
            REQUIRE(driver.RequestDeviceAccess(&info) == DriverResult::Success);
        }
        CHECK(device.Open() == 1);
        driver.Stop();
        CHECK(device.closed == 1);
    }
    CHECK(device.closed == 1);
    CHECK(device.used_while_closed == 0);
}

TEST_CASE("Controllers are closed before hidapi is", "[joycon_driver]") {
    open_at_exit = -1;
    REQUIRE(Scan(LeftJoycon, {{"a", L"1"}, {"b", L"2"}}) == Opened{{"a", 1}, {"b", 1}});
    CHECK(open_at_exit == 0);
    CHECK(devices.at("a").closed == 1);
    CHECK(devices.at("b").closed == 1);
}

TEST_CASE("A controller that can't be opened is not closed", "[joycon_driver]") {
    devices.clear();
    close_calls = 0;
    auto& device = PlugIn("busy-pad", 0x33);
    device.can_be_opened = false;
    std::string path{"busy-pad"};
    SDL_hid_device_info info{};
    info.vendor_id = 0x057e;
    info.product_id = LeftJoycon;
    info.path = path.data();
    {
        JoyconDriver driver{0};
        CHECK(driver.RequestDeviceAccess(&info) == DriverResult::HandleInUse);
        CHECK(driver.InitializeDevice({}) == DriverResult::InvalidHandle);
    }
    CHECK(close_calls == 0);
}

TEST_CASE("The driver only gives back the hidapi that it took", "[joycon_driver]") {
    struct Case {
        bool enabled;
        int init_result;
        int init_calls;
        int exit_calls;
    };
    const auto [enabled, result, inits, exits] =
        GENERATE(Case{false, 0, 0, 0}, Case{true, -1, 1, 0}, Case{true, 0, 1, 1});
    CAPTURE(enabled, result);

    const bool joycons_enabled = Settings::values.enable_joycon_driver.GetValue();
    const bool procons_enabled = Settings::values.enable_procon_driver.GetValue();
    Settings::values.enable_joycon_driver.SetValue(enabled);
    Settings::values.enable_procon_driver.SetValue(false);
    init_result = result;
    SCOPE_EXIT {
        Settings::values.enable_joycon_driver.SetValue(joycons_enabled);
        Settings::values.enable_procon_driver.SetValue(procons_enabled);
        init_result = 0;
    };

    devices.clear();
    listed.clear();
    init_calls = 0;
    exit_calls = 0;
    {
        InputCommon::Joycons driver{"joycon"};
        // The settings can change while the driver exists.
        Settings::values.enable_joycon_driver.SetValue(!enabled);
    }
    CHECK(init_calls == inits);
    CHECK(exit_calls == exits);
}
