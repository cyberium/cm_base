// SPDX-License-Identifier: MIT
// A TCP proxy for fault injection: clients connect to it, it connects each one to the real server and copies
// the bytes both ways, unless told otherwise:
//   - cut_all(): closes every pair at once (both ends see the connection close);
//   - freeze(direction, on): stops reading one direction (the sender's TCP buffers fill: a frozen reader, or with
//     both directions a silent network);
//   - set_delay(d): each piece is held `d` before it is forwarded (latency);
//   - set_rate(direction, bytes per second): a slow reader.
// It reads 16 KiB at most per direction and writes it before reading again: what it holds is bounded. The bytes are
// TLS records, opaque to it. Same thread as its io_context; deterministic choices come from the test's seeded
// generator, not from the proxy.
//
// A test tool, never part of a program: the library cm::link_testing (lib/link/testing), linked by the tests of
// lib/link and by the fake peers' bench (fakes/).
#pragma once

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace cm::link::test
{

class FaultProxy
{
public:
    enum class Direction : std::uint8_t
    {
        to_server,
        to_client,
    };

    FaultProxy(boost::asio::io_context& io, boost::asio::ip::tcp::endpoint server);
    ~FaultProxy();

    FaultProxy(const FaultProxy&) = delete;
    FaultProxy& operator=(const FaultProxy&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept { return m_port; }

    void cut_all();
    void freeze(Direction direction, bool frozen);
    void set_delay(std::chrono::milliseconds delay) { m_delay = delay; }
    // 0: no limit.
    void set_rate(Direction direction, std::size_t bytes_per_second);

    [[nodiscard]] std::size_t accepted() const noexcept { return m_accepted; }
    [[nodiscard]] std::size_t open_pairs() const noexcept;
    // Bytes read and not yet written, over every pair: bounded by 16 KiB per direction and pair.
    [[nodiscard]] std::size_t held() const noexcept;
    [[nodiscard]] std::size_t max_held() const noexcept { return m_max_held; }

private:
    struct Pair;
    struct Pipe
    {
        boost::asio::ip::tcp::socket* from = nullptr;
        boost::asio::ip::tcp::socket* to = nullptr;
        std::array<std::uint8_t, 16 * 1024> buffer{};
        std::size_t held = 0;
        bool reading = false; // a read or a forward is in progress
        std::unique_ptr<boost::asio::steady_timer> timer;
    };
    struct Pair
    {
        explicit Pair(boost::asio::io_context& io) : client(io), server(io) {}
        boost::asio::ip::tcp::socket client;
        boost::asio::ip::tcp::socket server;
        std::array<Pipe, 2> pipes; // to_server, to_client
        bool open = true;
    };

    void accept();
    void read(const std::shared_ptr<Pair>& pair, std::size_t direction);
    void forward(const std::shared_ptr<Pair>& pair, std::size_t direction);
    void close(Pair& pair);
    void note_held();

    boost::asio::io_context& m_io;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    boost::asio::ip::tcp::acceptor m_acceptor;
    boost::asio::ip::tcp::endpoint m_server;
    std::uint16_t m_port = 0;
    std::vector<std::shared_ptr<Pair>> m_pairs;
    std::array<bool, 2> m_frozen{};
    std::array<std::size_t, 2> m_rate{};
    std::chrono::milliseconds m_delay{0};
    std::size_t m_accepted = 0;
    std::size_t m_max_held = 0;
};

} // namespace cm::link::test
