// SPDX-License-Identifier: MIT
// What the link's connection tests share: a family of test messages (0xF0xx: tests only, never in production), keys,
// a server on 127.0.0.1 with an in-memory authority, and a loop that runs the io_context until a condition holds.
// Everything runs on the test's thread, in one io_context.
#pragma once

#include <boost/test/unit_test.hpp>

#include <cm/link/Connection.h>
#include <cm/link/Reconnector.h>

#include <boost/asio/io_context.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace cm::link::test
{

namespace probe
{

// P0: a command; its time of sending (steady clock, µs) measures how long it waited.
struct Ping
{
    static constexpr Opcode opcode{0xF001};
    static constexpr MessageClass message_class = MessageClass::command;

    std::uint32_t seq = 0;
    std::int64_t sent_at_us = 0;

    static void fields(auto& self, auto& io)
    {
        io.u32(self.seq);
        io.i64(self.sent_at_us);
    }
    bool operator==(const Ping&) const = default;
};

// P3: a large load (a character, a snapshot).
struct Load
{
    static constexpr Opcode opcode{0xF002};
    static constexpr MessageClass message_class = MessageClass::read;
    static constexpr Priority message_priority = Priority::p3;

    std::uint32_t seq = 0;
    std::vector<std::uint8_t> data;

    static void fields(auto& self, auto& io)
    {
        io.u32(self.seq);
        io.blob32(self.data, max_message_size - 8);
    }
    bool operator==(const Load&) const = default;
};

// P1: a durable write.
struct Write
{
    static constexpr Opcode opcode{0xF003};
    static constexpr MessageClass message_class = MessageClass::action;

    std::uint32_t seq = 0;
    std::vector<std::uint8_t> data;

    static void fields(auto& self, auto& io)
    {
        io.u32(self.seq);
        io.blob32(self.data, 1u << 20);
    }
    bool operator==(const Write&) const = default;
};

// P2: a stream (chat): dropped when its queue is full.
struct Chat
{
    static constexpr Opcode opcode{0xF004};
    static constexpr MessageClass message_class = MessageClass::stream;

    std::uint32_t seq = 0;
    std::vector<std::uint8_t> data;

    static void fields(auto& self, auto& io)
    {
        io.u32(self.seq);
        io.blob32(self.data, 1u << 20);
    }
    bool operator==(const Chat&) const = default;
};

struct Echoed
{
    std::vector<std::uint8_t> data;

    static void fields(auto& self, auto& io) { io.blob32(self.data, max_message_size - 4); }
    bool operator==(const Echoed&) const = default;
};

// P2: a request; the server answers with the same bytes.
struct Echo
{
    static constexpr Opcode opcode{0xF005};
    static constexpr MessageClass message_class = MessageClass::read;
    using Reply = Echoed;

    std::vector<std::uint8_t> data;

    static void fields(auto& self, auto& io) { io.blob32(self.data, max_message_size - 4); }
    bool operator==(const Echo&) const = default;
};

} // namespace probe

inline std::int64_t now_us()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Bytes that tell their position and their message apart.
inline std::vector<std::uint8_t> pattern(std::size_t size, std::uint32_t seed = 0)
{
    std::vector<std::uint8_t> out(size);
    for (std::size_t i = 0; i < size; ++i)
        out[i] = static_cast<std::uint8_t>((i * 31 + seed * 17 + i / 509) & 0xFF);
    return out;
}

// Silence is long, 2 s: a loaded machine holds the program for more than 100 ms, and a link that ends then is not what
// most tests look at. Those that do say missed_heartbeats themselves.
inline Timing fast_timing()
{
    Timing timing;
    timing.handshake_timeout = std::chrono::seconds{3};
    timing.heartbeat_interval = std::chrono::milliseconds{20};
    timing.missed_heartbeats = 100;
    timing.request_timeout = std::chrono::seconds{3};
    timing.linger = std::chrono::milliseconds{50};
    return timing;
}

inline KeyPair new_key()
{
    auto key = KeyPair::generate();
    BOOST_REQUIRE(key.has_value());
    return *key;
}

inline TlsContext tls_for(const KeyPair& key)
{
    auto context = make_tls_context(key);
    BOOST_REQUIRE(context.has_value());
    return *context;
}

// Runs `io` until `predicate` holds, or `limit` passes (false).
template <class Predicate>
bool run_until(boost::asio::io_context& io, Predicate predicate,
               std::chrono::milliseconds limit = std::chrono::seconds{10})
{
    auto const end = std::chrono::steady_clock::now() + limit;
    while (!predicate())
    {
        if (std::chrono::steady_clock::now() > end)
            return false;
        if (io.stopped())
            io.restart();
        io.run_one_for(std::chrono::milliseconds{5});
    }
    return true;
}

inline void run_for(boost::asio::io_context& io, std::chrono::milliseconds duration)
{
    auto const end = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < end)
    {
        if (io.stopped())
            io.restart();
        io.run_one_for(std::chrono::milliseconds{5});
    }
}

// A server of role `login` on 127.0.0.1, port 0: set `options` and `on_accept`, pin the clients, then listen().
struct TestServer
{
    explicit TestServer(boost::asio::io_context& context) : io(context), key(new_key()), tls(tls_for(key))
    {
        authority = std::make_shared<MemoryAuthority>();
        options.name = "server";
        options.role = PeerRole::auth;
        options.software = "link test server";
        options.timing = fast_timing();
    }

    ~TestServer() { stop(); }

    void listen()
    {
        auto made = Listener::listen(io.get_executor(), tls, {boost::asio::ip::make_address("127.0.0.1"), 0},
                                     authority, options, [this](std::shared_ptr<Connection> connection) {
                                         accepted.push_back(connection);
                                         if (on_accept)
                                             on_accept(connection);
                                     });
        BOOST_REQUIRE(made.has_value());
        listener = *made;
    }

    void stop()
    {
        if (listener)
            listener->stop();
        listener.reset();
        for (auto const& connection : accepted)
            connection->close();
        accepted.clear();
        run_for(io, std::chrono::milliseconds{60});
    }

    [[nodiscard]] std::uint16_t port() const { return listener->local_endpoint().port(); }

    // Options for a client whose key is pinned here as a node.
    ClientOptions client_options(const KeyPair& client_key, std::uint16_t to_port = 0)
    {
        authority->pin(client_key.fingerprint(), PeerRole::game, "client");
        ClientOptions client;
        client.host = "127.0.0.1";
        client.port = to_port != 0 ? to_port : port();
        client.server_key = key.fingerprint();
        client.software = "link test client";
        client.timing = fast_timing();
        return client;
    }

    boost::asio::io_context& io;
    KeyPair key;
    TlsContext tls;
    std::shared_ptr<MemoryAuthority> authority;
    ServerOptions options;
    std::function<void(std::shared_ptr<Connection>)> on_accept;
    std::shared_ptr<Listener> listener;
    std::vector<std::shared_ptr<Connection>> accepted;
};

// Connects once; the result, after running `io`.
inline cm::expected<std::shared_ptr<Connection>, Error> connect_once(
    boost::asio::io_context& io, const TlsContext& tls, ClientOptions options,
    std::function<void(const std::shared_ptr<Connection>&)> setup = {})
{
    std::optional<cm::expected<std::shared_ptr<Connection>, Error>> result;
    Connection::connect(io.get_executor(), tls, std::move(options),
                        [&result, setup = std::move(setup)](cm::expected<std::shared_ptr<Connection>, Error> r) {
                            if (r && setup)
                                setup(*r);
                            result = std::move(r);
                        });
    BOOST_REQUIRE(run_until(io, [&] { return result.has_value(); }));
    return std::move(*result);
}

} // namespace cm::link::test
