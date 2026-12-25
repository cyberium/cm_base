// SPDX-License-Identifier: MIT
#define BOOST_TEST_MODULE cm_net
#include <boost/test/included/unit_test.hpp>

#include <cm/net/Address.h>
#include <cm/net/LocalUser.h>
#include <cm/net/Server.h>
#include <cm/test/TempDir.h>

#include <boost/asio/connect.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/write.hpp>

#include <array>
#include <atomic>
#include <cstring>
#include <future>
#include <string>
#include <thread>
#include <vector>

using namespace cm::net;
using namespace std::chrono_literals;
namespace asio = boost::asio;
using asio::ip::tcp;
using Client = std::shared_ptr<Connection>;
using boost::system::error_code;

namespace
{

Bytes bytes(std::string_view text)
{
    return {reinterpret_cast<std::uint8_t const*>(text.data()), text.size()};
}

// The checks of Boost.Test are for one thread: those of a session are kept, and said at the end.
std::mutex g_mutex;
std::string g_wrong;
void check(bool right, char const* what, int line)
{
    std::lock_guard const lock{g_mutex};
    if (!right)
        g_wrong += std::to_string(line) + ": " + what + "\n";
}
#define CHECK(...) check((__VA_ARGS__), #__VA_ARGS__, __LINE__)

// A server on threads of its own; the tests are clients that block.
struct Place
{
    explicit Place(Server::Session session, ServerOptions options = {}, int threads = 2)
        : server(io.get_executor(), std::move(session), with_problem(std::move(options)))
    {
        auto const place = server.listen("127.0.0.1", 0);
        BOOST_REQUIRE(place.has_value());
        port = place->port();
        for (int i = 0; i < threads; ++i)
            pool.emplace_back([this] { io.run(); });
    }
    ~Place() { end(); }
    void end()
    {
        server.stop();
        for (auto& thread : pool)
            thread.join(); // all the sessions came to their end
        pool.clear();
        std::lock_guard const lock{g_mutex};
        BOOST_TEST(g_wrong == "");
        g_wrong.clear();
    }
    ServerOptions with_problem(ServerOptions options)
    {
        options.problem = [this](std::string_view what) {
            std::lock_guard const lock{mutex};
            problems += std::string{what} + "\n";
        };
        return options;
    }
    std::string said()
    {
        std::lock_guard const lock{mutex};
        return problems;
    }
    tcp::socket connect()
    {
        tcp::socket socket{outside};
        socket.connect({asio::ip::make_address("127.0.0.1"), port});
        return socket;
    }

    std::mutex mutex;
    std::string problems;
    asio::io_context io;
    asio::io_context outside;
    Server server;
    std::uint16_t port = 0;
    std::vector<std::thread> pool;
};

template <class F>
bool wait(F const& until, std::chrono::milliseconds limit = 10s)
{
    auto const end = std::chrono::steady_clock::now() + limit;
    while (!until())
    {
        if (std::chrono::steady_clock::now() > end)
            return false;
        std::this_thread::sleep_for(2ms);
    }
    return true;
}

std::string read(tcp::socket& socket, std::size_t size)
{
    std::string out(size, '\0');
    error_code error;
    out.resize(asio::read(socket, asio::buffer(out), error));
    return out;
}
std::string read_all(tcp::socket& socket)
{
    std::string out;
    error_code error;
    asio::read(socket, asio::dynamic_buffer(out), error);
    return out;
}

} // namespace

BOOST_AUTO_TEST_SUITE(net)

BOOST_AUTO_TEST_CASE(messages_in_any_pieces)
{
    // One byte of size, then the body, sent back whole.
    Place place{[](Client client) -> asio::awaitable<void> {
        while (auto const size = co_await client->read(1))
        {
            auto const body = co_await client->read((*size)[0]);
            if (!body)
                break;
            client->send(*body);
        }
    }};
    auto socket = place.connect();
    std::string sent;
    std::string wanted;
    for (int i = 0; i < 2'000; ++i)
    {
        std::string const body(static_cast<std::size_t>(i * 7 % 256), static_cast<char>('a' + i % 26));
        sent += static_cast<char>(static_cast<unsigned char>(body.size()));
        sent += body;
        wanted += body;
    }
    std::thread writer{[&] {
        for (std::size_t at = 0, step = 1; at < sent.size(); at += step, step = step * 5 % 4'999 + 1)
            asio::write(socket, asio::buffer(sent.data() + at, std::min(step, sent.size() - at)));
    }};
    BOOST_TEST((read(socket, wanted.size()) == wanted));
    writer.join();
}

BOOST_AUTO_TEST_CASE(lines_and_what_is_there)
{
    Place place{[](Client client) -> asio::awaitable<void> {
        auto const first = co_await client->read_line();
        client->send(bytes("[" + std::string{*first} + "]"));
        auto const second = co_await client->read_line();
        client->send(bytes("[" + std::string{*second} + "]"));
        CHECK(!client->take(100).has_value());
        while (auto const some = co_await client->read_some())
            client->send(*some);
    }};
    auto socket = place.connect();
    asio::write(socket, asio::buffer(std::string{"\nhel"}));
    BOOST_TEST(read(socket, 2) == "[]");
    asio::write(socket, asio::buffer(std::string{"lo\nrest"}));
    BOOST_TEST(read(socket, 11) == "[hello]rest");
}

BOOST_AUTO_TEST_CASE(a_message_too_long_ends_it)
{
    std::promise<End> why;
    Place place{[&](Client client) -> asio::awaitable<void> {
                    auto const line = co_await client->read_line();
                    why.set_value(line ? End::ours : line.error());
                },
        {.connection = {.max_message = 1'000}, .linger = 0ms}};
    auto socket = place.connect();
    asio::write(socket, asio::buffer(std::string(2'000, 'x')));
    BOOST_TEST((why.get_future().get() == End::too_long));
    BOOST_TEST(read_all(socket).empty());
}

// The order in which `fill` runs is that in which the bytes leave, whatever the threads: a cipher depends on it.
BOOST_AUTO_TEST_CASE(many_threads_send_in_order)
{
    constexpr int senders = 8;
    constexpr int each = 20'000;
    std::uint32_t counter = 0; // under the lock of the connection: TSan would say otherwise
    Place place{[&](Client client) -> asio::awaitable<void> {
        std::vector<std::thread> threads;
        for (int i = 0; i < senders; ++i)
            threads.emplace_back([&] {
                for (int n = 0; n < each; ++n)
                    client->send(4, [&](std::span<std::uint8_t> out) { std::memcpy(out.data(), &counter, 4), ++counter; });
            });
        for (auto& thread : threads)
            thread.join();
        co_return;
    }};
    auto socket = place.connect();
    std::vector<std::uint32_t> got(senders * each);
    asio::read(socket, asio::buffer(got));
    bool ordered = true;
    for (std::uint32_t i = 0; i < got.size(); ++i)
        ordered = ordered && got[i] == i;
    BOOST_TEST(ordered);
}

BOOST_AUTO_TEST_CASE(a_peer_that_takes_nothing)
{
    // Too much waits for it.
    {
        std::atomic<bool> closed{false};
        Place place{[&](Client client) -> asio::awaitable<void> {
                        std::string const part(10'000, 'x');
                        std::size_t most = 0;
                        while (client->send(bytes(part)))
                            most = std::max(most, client->waiting());
                        CHECK(most <= 1'000'000u);
                        CHECK(most > 900'000u);
                        closed = true;
                        auto const end = co_await client->read(1);
                        CHECK(end.error() == End::too_slow);
                    },
            {.connection = {.max_waiting = 1'000'000}}, 1};
        auto socket = place.connect();
        BOOST_TEST(wait([&] { return closed.load(); }));
        BOOST_TEST(wait([&] { return place.server.connections() == 0; }));
    }
    // Or for too long, even a little.
    {
        std::promise<End> why;
        Place place{[&](Client client) -> asio::awaitable<void> {
                        client->send(bytes(std::string(20'000'000, 'x'))); // more than the system keeps
                        why.set_value((co_await client->read(1)).error());
                    },
            {.connection = {.stuck = 200ms}}};
        auto socket = place.connect();
        BOOST_TEST((why.get_future().get() == End::too_slow));
    }
    // Slow, but it takes something: it stays.
    {
        Place place{[&](Client client) -> asio::awaitable<void> {
                        client->send(bytes(std::string(8'000'000, 'x')));
                        co_return;
                    },
            {.connection = {.stuck = 300ms}}};
        auto socket = place.connect();
        std::size_t got = 0;
        for (int i = 0; i < 16; ++i, std::this_thread::sleep_for(60ms))
            got += read(socket, 500'000).size();
        BOOST_TEST(got == 8'000'000u);
    }
}

BOOST_AUTO_TEST_CASE(a_silent_peer)
{
    Place place{[](Client client) -> asio::awaitable<void> {
        client->expires_after(100ms);
        auto const nothing = co_await client->read(1);
        CHECK(nothing.error() == End::timeout);
        CHECK(client->is_open());
        auto const still = co_await client->read(1);
        CHECK(still.error() == End::timeout);
        client->send(bytes("too late"));
        client->expires_after(5s);
        auto const word = co_await client->read(4);
        CHECK(word.has_value());
        if (word)
            client->send(*word);
        // Moved while a read waits, sooner then later.
        client->expires_never();
        asio::steady_timer timer{client->executor(), 50ms};
        timer.async_wait([client](error_code const& error) { if (!error) client->expires_after(50ms); });
        auto const begun = std::chrono::steady_clock::now();
        auto const moved = co_await client->read(1);
        CHECK(moved.error() == End::timeout);
        CHECK(std::chrono::steady_clock::now() - begun < 2s);
    }, {.linger = 0ms}};
    auto socket = place.connect();
    BOOST_TEST(read(socket, 8) == "too late");
    asio::write(socket, asio::buffer(std::string{"here"}));
    BOOST_TEST(read(socket, 4) == "here");
    BOOST_TEST(read_all(socket).empty());
}

// The last words arrive, though the peer still talks and nobody reads it any more.
BOOST_AUTO_TEST_CASE(the_last_words)
{
    std::string const words(3'000'000, 'w');
    Place place{[&](Client client) -> asio::awaitable<void> {
                    client->send(bytes(words));
                    co_return;
                },
        {.linger = 300ms}};
    auto socket = place.connect();
    asio::write(socket, asio::buffer(std::string(100'000, '?')));
    BOOST_TEST((read(socket, words.size()) == words));
    auto const begun = std::chrono::steady_clock::now();
    BOOST_TEST(read_all(socket).empty()); // then it closes
    BOOST_TEST((std::chrono::steady_clock::now() - begun < 3s));
}

BOOST_AUTO_TEST_CASE(who_comes_in)
{
    Place place{[](Client client) -> asio::awaitable<void> {
                    client->send(bytes(client->address()));
                    static_cast<void>(co_await client->read(1));
                },
        {.max_connections = 3, .max_per_address = 2}};
    auto one = place.connect();
    auto two = place.connect();
    BOOST_TEST(read(one, 9) == "127.0.0.1");
    BOOST_TEST(read(two, 9) == "127.0.0.1");
    auto three = place.connect();
    BOOST_TEST(read_all(three).empty());
    BOOST_TEST(place.said().find("127.0.0.1 is refused: too many connections from one address (2)") != std::string::npos);
    one.close();
    BOOST_TEST(wait([&] { return place.server.connections() == 1; }));
    auto four = place.connect();
    BOOST_TEST(read(four, 9) == "127.0.0.1");
}

BOOST_AUTO_TEST_CASE(a_session_that_throws)
{
    Place place{[](Client client) -> asio::awaitable<void> {
        static_cast<void>(co_await client->read(1));
        throw std::runtime_error{"no luck"};
    }};
    auto socket = place.connect();
    asio::write(socket, asio::buffer(std::string{"x"}));
    BOOST_TEST(read_all(socket).empty());
    BOOST_TEST(wait([&] { return place.said() == "the session of 127.0.0.1 failed: no luck\n"; }));
    auto other = place.connect(); // the server goes on
    BOOST_TEST(wait([&] { return place.server.connections() == 1; }));
}

BOOST_AUTO_TEST_CASE(addresses)
{
    for (auto const* good : {"127.0.0.1", "0.0.0.0", "::", "2001:db8::1", "::ffff:10.1.2.3"})
        BOOST_TEST(parse_address(good).has_value(), good);
    for (auto const* bad : {"", "10.1.2", "10.1.2.3.4", "10.1.2.300", "1", "host.example", " 10.1.2.3"})
        BOOST_TEST(!parse_address(bad).has_value(), bad);
}

// Whatever a session, a journal or `fill` throws, the server goes on, and nobody keeps a place.
BOOST_AUTO_TEST_CASE(anything_thrown)
{
    Place place{[](Client client) -> asio::awaitable<void> {
                    static_cast<void>(co_await client->read(1));
                    try
                    {
                        client->send(4, [](std::span<std::uint8_t>) { throw std::runtime_error{"in fill"}; });
                    }
                    catch (std::runtime_error const&)
                    {
                        client->send(bytes("ok")); // no trace of the other one
                    }
                    client->expires_after(5s);
                    static_cast<void>(co_await client->read(1));
                    throw 42;
                },
        {.max_per_address = 1}};
    for (int i = 0; i < 3; ++i)
    {
        auto socket = place.connect();
        asio::write(socket, asio::buffer(std::string{"x"}));
        BOOST_TEST(read(socket, 2) == "ok");
        asio::write(socket, asio::buffer(std::string{"x"}));
        BOOST_TEST(read_all(socket).empty());
        BOOST_TEST(wait([&] { return place.server.connections() == 0; }));
    }
    asio::io_context io;
    std::thread thread;
    {
        Server server{io.get_executor(), [](Client client) -> asio::awaitable<void> { client->send(bytes("in")); co_return; },
            {.max_connections = 1, .linger = 0ms, .problem = [](std::string_view) { throw std::runtime_error{"the journal"}; }}};
        auto const port = server.listen("127.0.0.1", 0)->port();
        thread = std::thread{[&] { io.run(); }};
        asio::io_context outside;
        for (int i = 0; i < 50; ++i) // many are refused, and said
        {
            tcp::socket socket{outside};
            socket.connect({asio::ip::make_address("127.0.0.1"), port});
        }
        BOOST_TEST(wait([&] {
            tcp::socket socket{outside};
            socket.connect({asio::ip::make_address("127.0.0.1"), port});
            return read(socket, 2) == "in";
        }));
    }
    thread.join();
}

BOOST_AUTO_TEST_CASE(refusals_do_not_fill_the_journal)
{
    Place place{[](Client client) -> asio::awaitable<void> { static_cast<void>(co_await client->read(1)); }, {.max_connections = 1}};
    auto one = place.connect();
    BOOST_TEST(wait([&] { return place.server.connections() == 1; }));
    for (int i = 0; i < 200; ++i)
    {
        auto other = place.connect();
        BOOST_TEST(read_all(other).empty());
    }
    auto const said = place.said();
    BOOST_TEST(std::count(said.begin(), said.end(), '\n') == 1);
}

// "You are banned": said from another thread, then the end.
BOOST_AUTO_TEST_CASE(a_last_word)
{
    std::promise<Client> in;
    std::string const words(2'000'000, 'b');
    Place place{[&](Client client) -> asio::awaitable<void> {
        in.set_value(client);
        auto const nothing = co_await client->read(1);
        CHECK(nothing.error() == End::ours);
        CHECK(!client->send(bytes("no more")));
    }};
    auto socket = place.connect();
    {
        auto const client = in.get_future().get();
        BOOST_TEST(client->send(bytes(words)));
        client->close_after_sending();
        BOOST_TEST(!client->send(bytes("too late")));
    }
    BOOST_TEST((read(socket, words.size()) == words));
}

// A client that says it has nothing more to send still gets its answer.
BOOST_AUTO_TEST_CASE(a_client_that_only_listens)
{
    std::string const answer(3'000'000, 'a');
    Place place{[&](Client client) -> asio::awaitable<void> {
        while (co_await client->read_line())
            client->send(bytes(answer));
    }};
    auto socket = place.connect();
    asio::write(socket, asio::buffer(std::string{"question\n"}));
    socket.shutdown(tcp::socket::shutdown_send);
    BOOST_TEST((read_all(socket) == answer));
}

BOOST_AUTO_TEST_CASE(limits_as_they_are_said)
{
    std::atomic<bool> sent{false};
    Place place{[&](Client client) -> asio::awaitable<void> {
                    // Late, but the bytes were there in time.
                    client->expires_after(300ms);
                    static_cast<void>(co_await client->read(1));
                    while (!sent)
                        std::this_thread::sleep_for(1ms);
                    std::this_thread::sleep_for(400ms);
                    auto const late = co_await client->read(3);
                    CHECK(late.has_value());
                    client->expires_after(Connection::Clock::duration::max());
                    auto const line = co_await client->read_line();
                    CHECK(!line && line.error() == End::too_long);
                    // Nothing after a close, though it is all there.
                    client->close();
                    CHECK(!client->take(1));
                    auto const closed = co_await client->read(1);
                    CHECK(closed.error() == End::ours);
                },
        {.connection = {.max_message = 1'000}}};
    auto socket = place.connect();
    asio::write(socket, asio::buffer(std::string{"xabc"}));
    sent = true;
    asio::write(socket, asio::buffer(std::string(3'000, 'l') + "\n"));
    BOOST_TEST(read_all(socket).empty());
    BOOST_TEST(allow_many_connections() >= 256u);
}

// The operators && and || of Asio.
BOOST_AUTO_TEST_CASE(a_read_or_something_else)
{
    using namespace asio::experimental::awaitable_operators;
    Place place{[](Client client) -> asio::awaitable<void> {
        for (int i = 0; i < 3; ++i)
        {
            asio::steady_timer timer{client->executor(), 20ms};
            auto const first = co_await (client->read(1) || timer.async_wait(asio::use_awaitable));
            CHECK(first.index() == 1);
        }
        auto const word = co_await client->read(1); // nothing was lost, and it reads again
        CHECK(word.has_value());
        client->send(bytes("done"));
    }};
    auto socket = place.connect();
    std::this_thread::sleep_for(200ms);
    asio::write(socket, asio::buffer(std::string{"x"}));
    BOOST_TEST(read(socket, 4) == "done");
}

BOOST_AUTO_TEST_CASE(where_it_listens)
{
    asio::io_context io;
    Server server{io.get_executor(), [](Client) -> asio::awaitable<void> { co_return; }};
    auto const place = server.listen("127.0.0.1", 0);
    BOOST_REQUIRE(place.has_value());
    auto const again = server.listen("127.0.0.1", place->port());
    BOOST_REQUIRE(!again.has_value());
    BOOST_TEST(again.error().starts_with("cannot listen on 127.0.0.1:" + std::to_string(place->port()) + ": "));
    BOOST_TEST(server.listen("nowhere", 1).error() == "'nowhere' is not an IP address");
    server.stop();
    BOOST_TEST(!server.listen("127.0.0.1", 0).has_value());
    io.run();
}

BOOST_AUTO_TEST_CASE(ipv4_on_ipv6)
{
    Place place{[](Client client) -> asio::awaitable<void> { client->send(bytes(client->address())); co_return; }};
    auto const both = place.server.listen("::", 0);
    if (!both)
    {
        BOOST_TEST_MESSAGE("no IPv6 here: " << both.error());
        return;
    }
    tcp::socket socket{place.outside};
    socket.connect({asio::ip::make_address("127.0.0.1"), both->port()});
    BOOST_TEST(read(socket, 9) == "127.0.0.1");
}

BOOST_AUTO_TEST_CASE(a_local_socket)
{
    cm::test::TempDir const dir{"cm_net"};
    auto const path = (dir / "s").string();
    Place place{[](Client client) -> asio::awaitable<void> {
        CHECK(client->address().empty());
        CHECK(is_same_user(*client));
        CHECK(!user_name().empty());
        if (auto const line = co_await client->read_line())
            client->send(bytes(*line));
    }};
    auto const open = place.server.listen(Server::Endpoint{asio::local::stream_protocol::endpoint{path}});
    BOOST_REQUIRE_MESSAGE(open.has_value(), (open ? "" : open.error()));
    asio::local::stream_protocol::socket socket{place.outside};
    socket.connect(path);
    asio::write(socket, asio::buffer(std::string{"over there\n"}));
    std::string got(10, '\0');
    asio::read(socket, asio::buffer(got));
    BOOST_TEST(got == "over there");
}

// Clients that come, talk, leave at any moment, while the server stops: nothing is left behind.
BOOST_AUTO_TEST_CASE(a_stop_under_fire)
{
    for (int round = 0; round < 8; ++round)
    {
        Place place{[](Client client) -> asio::awaitable<void> {
                        client->expires_after(20ms);
                        while (auto const some = co_await client->read_some())
                        {
                            client->send(*some);
                            client->expires_after(20ms);
                        }
                    },
            {.linger = 10ms}, 4};
        std::atomic<bool> over{false};
        std::vector<std::thread> clients;
        for (int i = 0; i < 8; ++i)
            clients.emplace_back([&, i] {
                asio::io_context io;
                for (int n = 0; !over; ++n)
                {
                    tcp::socket socket{io};
                    error_code error;
                    std::this_thread::sleep_for(1ms); // the ports of the machine are for the other tests too
                    socket.connect({asio::ip::make_address("127.0.0.1"), place.port}, error);
                    std::string part(static_cast<std::size_t>(1 + (n * 37 + i) % 3'000), 'z');
                    if (!error)
                        asio::write(socket, asio::buffer(part), error);
                    if (!error && n % 3 != 0)
                        asio::read(socket, asio::buffer(part), error);
                    if (n % 5 == 0)
                        socket.set_option(asio::socket_base::linger(true, 0), error); // leaves with a reset
                }
            });
        std::this_thread::sleep_for(60ms);
        place.end(); // joins: a session that did not end would hold it
        over = true;
        for (auto& client : clients)
            client.join();
        BOOST_TEST(place.server.connections() == 0u);
    }
}

BOOST_AUTO_TEST_SUITE_END()
