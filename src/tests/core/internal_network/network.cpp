// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "core/internal_network/network.h"
#include "core/internal_network/sockets.h"
#include "tests/common/restore_eden_path.h"
#include "tests/common/test_log.h"

TEST_CASE("Network::Errors", "[core]") {
    Network::NetworkInstance network_instance; // initialize network

    Network::Socket socks[2];
    for (Network::Socket& sock : socks) {
        REQUIRE(sock.Initialize(Network::Domain::INET, Network::Type::STREAM,
                                Network::Protocol::TCP) == Network::Errno::SUCCESS);
    }

    Network::SockAddrIn addr{
        Network::Domain::INET,
        {127, 0, 0, 1},
        1, // hopefully nobody running this test has something listening on port 1
    };
    REQUIRE(socks[0].Connect(addr) == Network::Errno::CONNREFUSED);

    std::vector<u8> message{1, 2, 3, 4};
    REQUIRE(socks[1].Recv(0, message).second == Network::Errno::NOTCONN);
}

TEST_CASE("Network::PerCallNonblockingReceive", "[core][sockets]") {
    using namespace std::chrono_literals;
    Network::NetworkInstance network_instance;
    Network::Socket receiver;
    Network::Socket sender;
    REQUIRE(receiver.Initialize(Network::Domain::INET, Network::Type::DGRAM,
                                Network::Protocol::UDP) == Network::Errno::SUCCESS);
    REQUIRE(sender.Initialize(Network::Domain::INET, Network::Type::DGRAM,
                              Network::Protocol::UDP) == Network::Errno::SUCCESS);
    REQUIRE(receiver.Bind({Network::Domain::INET, {127, 0, 0, 1}, 0}) ==
            Network::Errno::SUCCESS);
    REQUIRE(receiver.SetRcvTimeo(2000) == Network::Errno::SUCCESS);
    const auto [address, address_error] = receiver.GetSockName();
    REQUIRE(address_error == Network::Errno::SUCCESS);

    auto blocking = std::async(std::launch::async, [&] {
        std::array<u8, 1> buffer{};
        const auto [size, error] = receiver.RecvFrom(0, buffer, nullptr);
        return std::pair{std::pair{size, error}, buffer[0]};
    });
    const bool remained_blocked = blocking.wait_for(100ms) == std::future_status::timeout;
    auto no_wait = std::async(std::launch::async, [&] {
        std::array<u8, 1> buffer{};
        return receiver.RecvFrom(Network::FLAG_MSG_DONTWAIT, buffer, nullptr);
    });
    const bool returned_promptly = no_wait.wait_for(1s) == std::future_status::ready;
    const std::array<u8, 1> data{'x'};
    const auto first_send = sender.SendTo(0, data, &address);
    const auto second_send = sender.SendTo(0, data, &address);
    const auto no_wait_result = no_wait.get();
    const auto [blocking_result, received] = blocking.get();

    CHECK(remained_blocked);
    CHECK(returned_promptly);
    CHECK(no_wait_result.first == -1);
    CHECK(no_wait_result.second == Network::Errno::AGAIN);
    CHECK(first_send.second == Network::Errno::SUCCESS);
    CHECK(second_send.second == Network::Errno::SUCCESS);
    CHECK(blocking_result.first == 1);
    CHECK(blocking_result.second == Network::Errno::SUCCESS);
    CHECK(received == 'x');
}

namespace {

/// Two ends of a TCP connection on this machine
struct Connection {
    explicit Connection(bool non_blocking_listener = false) {
        Network::Socket listener;
        REQUIRE(listener.Initialize(Network::Domain::INET, Network::Type::STREAM,
                                    Network::Protocol::TCP) == Network::Errno::SUCCESS);
        REQUIRE(listener.Bind({Network::Domain::INET, {127, 0, 0, 1}, 0}) ==
                Network::Errno::SUCCESS);
        REQUIRE(listener.Listen(1) == Network::Errno::SUCCESS);
        REQUIRE(local.Initialize(Network::Domain::INET, Network::Type::STREAM,
                                 Network::Protocol::TCP) == Network::Errno::SUCCESS);
        REQUIRE(local.Connect(listener.GetSockName().first) == Network::Errno::SUCCESS);
        REQUIRE(listener.SetNonBlock(non_blocking_listener) == Network::Errno::SUCCESS);
        auto [accepted, error] = listener.Accept();
        for (int i = 0; i < 100 && error == Network::Errno::AGAIN; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
            std::tie(accepted, error) = listener.Accept();
        }
        REQUIRE(error == Network::Errno::SUCCESS);
        peer = std::move(accepted.socket);
    }

    Network::NetworkInstance network_instance;
    Network::Socket local;
    std::unique_ptr<Network::SocketBase> peer;
};

} // namespace

TEST_CASE("Network::PerCallNonblockingSend", "[core][sockets]") {
    using namespace std::chrono_literals;
    const bool send_to = GENERATE(false, true);
    CAPTURE(send_to);
    Connection connection;
    Network::Socket& socket = connection.local;
    const auto send = [&](std::span<const u8> data, int flags) {
        return send_to ? socket.SendTo(static_cast<u32>(flags), data, nullptr)
                       : socket.Send(data, flags);
    };

    // The peer doesn't read, so at some point there is no space left.
    const std::vector<u8> piece(0x1000);
    auto fill = std::async(std::launch::async, [&] {
        for (int i = 0; i < 10'000; ++i) {
            if (const auto result = send(piece, Network::FLAG_MSG_DONTWAIT); result.first < 0) {
                return result;
            }
        }
        return std::pair{0, Network::Errno::SUCCESS};
    });
    const bool returned = fill.wait_for(10s) == std::future_status::ready;
    std::vector<u8> buffer(0x10000);
    while (fill.wait_for(0ms) != std::future_status::ready) {
        // It waits: let it end.
        connection.peer->Recv(Network::FLAG_MSG_DONTWAIT, buffer);
    }
    const auto full = fill.get();
    REQUIRE(returned);
    CHECK(full == std::pair{-1, Network::Errno::AGAIN});

    // The socket's own mode is still to wait.
    REQUIRE(socket.SetRcvTimeo(200) == Network::Errno::SUCCESS);
    const auto start = std::chrono::steady_clock::now();
    CHECK(socket.Recv(0, buffer).first == -1);
    CHECK(std::chrono::steady_clock::now() - start >= 150ms);
    const std::vector<u8> data(16'000'000);
    auto blocking = std::async(std::launch::async, [&] { return send(data, 0); });
    while (blocking.wait_for(0ms) != std::future_status::ready) {
        connection.peer->Recv(Network::FLAG_MSG_DONTWAIT, buffer);
    }
    CHECK(blocking.get() == std::pair{static_cast<s32>(data.size()), Network::Errno::SUCCESS});
}

// Not on Windows, where Accept doesn't clear the mode a socket may take from its listener.
#ifndef _WIN32
TEST_CASE("Network::AcceptedSocketsWait", "[core][sockets]") {
    // Whatever the mode of the listener
    using namespace std::chrono_literals;
    const bool non_blocking_listener = GENERATE(false, true);
    CAPTURE(non_blocking_listener);
    Connection connection{non_blocking_listener};
    REQUIRE(connection.peer->SetRcvTimeo(200) == Network::Errno::SUCCESS);
    const std::array<u8, 1> data{'x'};
    std::array<u8, 1> buffer{};
    for (int i = 0; i < 2; ++i) {
        const auto start = std::chrono::steady_clock::now();
        CHECK(connection.peer->Recv(0, buffer).second == Network::Errno::AGAIN);
        CHECK(std::chrono::steady_clock::now() - start >= 150ms);
        // A send that doesn't wait changes nothing.
        CHECK(connection.peer->Send(data, Network::FLAG_MSG_DONTWAIT).first == 1);
    }
}
#endif

TEST_CASE("Network::BlockingReceivesBesideNonblockingSends", "[core][sockets]") {
    using namespace std::chrono_literals;
    Connection connection;
    Network::Socket& socket = connection.local;
    std::atomic_bool stop = false;
    std::atomic<size_t> sent = 0;
    std::jthread sender{[&] {
        const std::array<u8, 1> data{'x'};
        while (!stop) {
            if (const auto [size, error] = socket.Send(data, Network::FLAG_MSG_DONTWAIT);
                size > 0) {
                ++sent;
            } else if (error != Network::Errno::AGAIN) {
                break;
            }
        }
    }};
    std::jthread reader{[&] {
        std::vector<u8> buffer(0x1000);
        while (connection.peer->Recv(0, buffer).first > 0) {
        }
    }};
    SCOPE_EXIT {
        stop = true;
        sender.join();
        socket.Shutdown(Network::ShutdownHow::RDWR);
        reader.join();
    };

    SECTION("A receive waits as long as its timeout") {
        REQUIRE(socket.SetRcvTimeo(200) == Network::Errno::SUCCESS);
        for (int i = 0; i < 5; ++i) {
            std::array<u8, 1> buffer{};
            const auto start = std::chrono::steady_clock::now();
            const auto [size, error] = socket.Recv(0, buffer);
            const auto waited = std::chrono::steady_clock::now() - start;
            CHECK(size == -1);
            CHECK((error == Network::Errno::AGAIN || error == Network::Errno::TIMEDOUT));
            CHECK(waited >= 190ms);
            CHECK(waited < 10s);
        }
    }
    SECTION("A receive waits for data") {
        for (int i = 0; i < 20; ++i) {
            std::array<u8, 1> buffer{};
            auto receive = std::async(std::launch::async, [&] { return socket.Recv(0, buffer); });
            CHECK(receive.wait_for(10ms) == std::future_status::timeout);
            const std::array<u8, 1> data{'y'};
            CHECK(connection.peer->Send(data, 0).first == 1);
            CHECK(receive.get() == std::pair{1, Network::Errno::SUCCESS});
        }
    }
    CHECK(sent > 0);
}

TEST_CASE("Network::ReusePortSharesUdpPort", "[core][sockets]") {
    Network::NetworkInstance network_instance;
    Network::Socket first;
    Network::Socket second;
    Network::Socket without_option;
    for (Network::Socket* socket : {&first, &second, &without_option}) {
        REQUIRE(socket->Initialize(Network::Domain::INET, Network::Type::DGRAM,
                                   Network::Protocol::UDP) == Network::Errno::SUCCESS);
    }
    REQUIRE(first.SetReusePort(true) == Network::Errno::SUCCESS);
    REQUIRE(second.SetReusePort(true) == Network::Errno::SUCCESS);
    REQUIRE(first.Bind({Network::Domain::INET, {127, 0, 0, 1}, 0}) == Network::Errno::SUCCESS);
    const auto [address, address_error] = first.GetSockName();
    REQUIRE(address_error == Network::Errno::SUCCESS);

    CHECK(first.GetReusePort() == std::pair{true, Network::Errno::SUCCESS});
    CHECK(without_option.GetReusePort() == std::pair{false, Network::Errno::SUCCESS});
    CHECK(second.Bind(address) == Network::Errno::SUCCESS);
    CHECK(without_option.Bind(address) == Network::Errno::ADDRINUSE);
}

TEST_CASE("Network::ReuseOptionsStayIndependent", "[core][sockets]") {
    Network::NetworkInstance network_instance;
    Network::Socket socket;
    REQUIRE(socket.Initialize(Network::Domain::INET, Network::Type::DGRAM,
                              Network::Protocol::UDP) == Network::Errno::SUCCESS);
    constexpr std::pair set{true, Network::Errno::SUCCESS};
    constexpr std::pair unset{false, Network::Errno::SUCCESS};

    REQUIRE(socket.SetReuseAddr(true) == Network::Errno::SUCCESS);
    CHECK(socket.GetReusePort() == unset);
    REQUIRE(socket.SetReusePort(false) == Network::Errno::SUCCESS);
    CHECK(socket.GetReuseAddr() == set);

    REQUIRE(socket.SetReusePort(true) == Network::Errno::SUCCESS);
    REQUIRE(socket.SetReuseAddr(false) == Network::Errno::SUCCESS);
    CHECK(socket.GetReusePort() == set);
    CHECK(socket.GetReuseAddr() == unset);
}

TEST_CASE("Network::UnconnectedUdpIgnoresPortUnreachable", "[core][sockets]") {
    using namespace std::chrono_literals;
    Network::NetworkInstance network_instance;
    Network::Socket socket;
    Network::Socket departed;
    for (Network::Socket* each : {&socket, &departed}) {
        REQUIRE(each->Initialize(Network::Domain::INET, Network::Type::DGRAM,
                                 Network::Protocol::UDP) == Network::Errno::SUCCESS);
        REQUIRE(each->Bind({Network::Domain::INET, {127, 0, 0, 1}, 0}) ==
                Network::Errno::SUCCESS);
    }
    const auto [own_address, own_error] = socket.GetSockName();
    const auto [departed_address, departed_error] = departed.GetSockName();
    REQUIRE(own_error == Network::Errno::SUCCESS);
    REQUIRE(departed_error == Network::Errno::SUCCESS);
    REQUIRE(departed.Close() == Network::Errno::SUCCESS);

    // The closed port answers with ICMP port unreachable, as a peer that left does.
    const std::array<u8, 1> data{'x'};
    REQUIRE(socket.SendTo(0, data, &departed_address).second == Network::Errno::SUCCESS);
    std::this_thread::sleep_for(50ms);
    std::array<u8, 1> buffer{};
    CHECK(socket.RecvFrom(Network::FLAG_MSG_DONTWAIT, buffer, nullptr) ==
          std::pair{-1, Network::Errno::AGAIN});

    REQUIRE(socket.SendTo(0, data, &own_address).second == Network::Errno::SUCCESS);
    REQUIRE(socket.SetRcvTimeo(2000) == Network::Errno::SUCCESS);
    CHECK(socket.RecvFrom(0, buffer, nullptr) == std::pair{1, Network::Errno::SUCCESS});
}

TEST_CASE("Network::DefaultProtocol", "[core][sockets]") {
    // Protocol 0 (IP) asks the host for its default protocol: Ocarina of Time's boot probe opens
    // an INET6 datagram socket with it. Outside FreeBSD it reached 0 only through the
    // unimplemented path, which logged a critical line at every boot.
    Network::NetworkInstance network_instance;
    Tests::InitializeTestLog();
    Common::Log::SetRingCapacity(1024);
    SCOPE_EXIT {
        Common::Log::SetRingCapacity(0);
    };
    // Markers around the sockets: the end one shows the ring caught this test's lines, so the
    // check below can't pass on an empty ring, and only lines between them are checked.
    const auto stamp = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::string begin = "protocol ip begin " + stamp;
    const std::string end = "protocol ip end " + stamp;
    LOG_INFO(Network, "{}", begin);
    u64 after = 0;
    for (const auto& line : Common::Log::ReadRing(0)) {
        if (line.text.find(begin) != std::string::npos) {
            after = line.sequence;
        }
    }
    REQUIRE(after != 0);

    Network::Socket v4;
    CHECK(v4.Initialize(Network::Domain::INET, Network::Type::DGRAM, Network::Protocol::IP) ==
          Network::Errno::SUCCESS);
    // A host without IPv6 refuses the socket itself; only the translation is checked then.
    Network::Socket v6;
    const bool has_v6 = v6.Initialize(Network::Domain::INET6, Network::Type::DGRAM,
                                      Network::Protocol::IP) == Network::Errno::SUCCESS;
    INFO("host IPv6 socket: " << has_v6);
    LOG_INFO(Network, "{}", end);

    bool ended = false;
    for (const auto& line : Common::Log::ReadRing(after)) {
        if (line.text.find(end) != std::string::npos) {
            ended = true;
            break;
        }
        INFO(line.text);
        CHECK(line.text.find("Unimplemented protocol") == std::string::npos);
    }
    REQUIRE(ended);
}
