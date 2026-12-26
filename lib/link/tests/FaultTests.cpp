// SPDX-License-Identifier: MIT
// The link through FaultProxy, with cuts, freezes, delays and slow readers, with fixed seeds.
#define BOOST_TEST_MODULE cm_link_fault
#include <boost/test/included/unit_test.hpp>

#include <cm/link/test/FaultProxy.h>
#include <cm/test/Lazy.h>
#include "Support.h"

#include <algorithm>
#include <cstring>
#include <random>
#include <set>

using namespace cm::link;
using namespace cm::link::test;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace
{

boost::asio::ip::tcp::endpoint local(std::uint16_t port)
{
    return {boost::asio::ip::make_address("127.0.0.1"), port};
}

// The crowd tests measure how 50 clients come back after a cut, not liveness: their 100 ends and the proxy share one
// thread, which a loaded machine (50 TLS handshakes under ASan, beside other tests) can hold for longer than
// fast_timing()'s 100 ms of silence. A link that dies of a late heartbeat would reconnect once more and spoil the
// count; the cut itself is seen at once (the proxy closes both ends), whatever the heartbeat.
Timing crowd_timing()
{
    auto timing = fast_timing();
    timing.handshake_timeout = std::chrono::seconds{20};
    timing.heartbeat_interval = std::chrono::milliseconds{100};
    timing.missed_heartbeats = 20;
    return timing;
}

// `count` clients that keep themselves connected to `port` (the proxy), each with its own key and seed.
std::vector<std::shared_ptr<Reconnector>> make_clients(boost::asio::io_context& io, TestServer& server,
                                                       std::uint16_t port, std::size_t count, std::uint64_t seed,
                                                       std::optional<Timing> timing = std::nullopt)
{
    std::vector<std::shared_ptr<Reconnector>> clients;
    for (std::size_t i = 0; i < count; ++i)
    {
        auto const key = new_key();
        Reconnector::Options options;
        options.client = server.client_options(key, port);
        if (timing)
            options.client.timing = *timing;
        options.seed = seed + i;
        clients.push_back(Reconnector::create(io.get_executor(), tls_for(key), options));
    }
    return clients;
}

void stop_all(boost::asio::io_context& io, const std::vector<std::shared_ptr<Reconnector>>& clients)
{
    for (auto const& client : clients)
        client->stop();
    run_for(io, 100ms);
}

bool all_connected(const std::vector<std::shared_ptr<Reconnector>>& clients)
{
    return std::ranges::all_of(clients, [](const auto& client) { return client->connection() != nullptr; });
}

std::vector<std::uint64_t> reconnections(const std::vector<std::shared_ptr<Reconnector>>& clients)
{
    std::vector<std::uint64_t> out;
    for (auto const& client : clients)
        out.push_back(client->stats().reconnections);
    return out;
}

// What the clients went through, for a failure's message.
std::string describe(const std::vector<std::shared_ptr<Reconnector>>& clients)
{
    std::size_t connected = 0;
    std::uint64_t total = 0;
    for (auto const& client : clients)
    {
        connected += client->connection() != nullptr ? 1 : 0;
        total += client->stats().reconnections;
    }
    return std::to_string(connected) + " of " + std::to_string(clients.size()) + " clients connected, " +
           std::to_string(total) + " reconnections in all";
}

} // namespace

BOOST_AUTO_TEST_SUITE(faults)

// 50 clients cut at once come back spread over the jitter window (250 ms ± 25 %), not in the same millisecond.
BOOST_AUTO_TEST_CASE(fifty_clients_cut_at_once_come_back_spread_out)
{
    boost::asio::io_context io;
    TestServer server{io};
    server.options.admission.per_second = 0; // the jitter alone
    server.options.timing = crowd_timing();
    std::vector<Clock::time_point> accepted_at;
    server.on_accept = [&](std::shared_ptr<Connection>) { accepted_at.push_back(Clock::now()); };
    server.listen();
    FaultProxy proxy{io, local(server.port())};
    auto const clients = make_clients(io, server, proxy.port(), 50, 1000, crowd_timing());
    for (auto const& client : clients)
        client->start();
    // Connected on both sides (the server accepts before the client reads Welcome).
    BOOST_REQUIRE_MESSAGE(run_until(io, [&] { return accepted_at.size() >= 50 && all_connected(clients); }, 30s),
                          cm::test::lazy([&] { return describe(clients); }));
    auto const before = reconnections(clients);

    accepted_at.clear();
    auto const cut = Clock::now();
    proxy.cut_all();
    BOOST_REQUIRE_MESSAGE(run_until(io, [&] { return accepted_at.size() >= 50; }, 10s),
                          cm::test::lazy([&] { return describe(clients); }));
    accepted_at.resize(50); // the first 50 back (one more would be a second reconnection: refused below)
    std::vector<std::int64_t> after;
    std::set<std::int64_t> buckets;
    for (auto const at : accepted_at)
    {
        after.push_back(std::chrono::duration_cast<std::chrono::milliseconds>(at - cut).count());
        buckets.insert(after.back() / 10);
    }
    auto const [first, last] = std::ranges::minmax(after);
    BOOST_TEST_MESSAGE("back after " << first << " to " << last << " ms, " << buckets.size() << " buckets of 10 ms");
    BOOST_TEST(first >= 150);
    BOOST_TEST(last < 2000);
    BOOST_TEST(last - first >= 60);
    BOOST_TEST(buckets.size() >= 6u);
    // Each came back once, from this cut.
    BOOST_REQUIRE_MESSAGE(run_until(io, [&] { return all_connected(clients); }),
                          cm::test::lazy([&] { return describe(clients); }));
    auto expected = before;
    for (auto& count : expected)
        ++count;
    BOOST_TEST(reconnections(clients) == expected, boost::test_tools::per_element());
    stop_all(io, clients);
}

// With progressive admission, the same crowd is let in by slots: some are told `unavailable` with a delay, and all
// come back.
BOOST_AUTO_TEST_CASE(a_crowd_is_admitted_by_slots)
{
    boost::asio::io_context io;
    TestServer server{io};
    // Slow enough that a loaded machine, whose handshakes alone spread the crowd over a second, still refuses some.
    server.options.admission = Admission{10, 20, 5s};
    server.options.timing = crowd_timing();
    std::size_t accepted = 0;
    server.on_accept = [&](std::shared_ptr<Connection>) { ++accepted; };
    server.listen();
    FaultProxy proxy{io, local(server.port())};
    auto const clients = make_clients(io, server, proxy.port(), 50, 2000, crowd_timing());
    std::size_t told_to_wait = 0;
    for (auto const& client : clients)
    {
        client->on_failed([&](const Error& error, std::chrono::milliseconds) {
            if (error.code == Errc::unavailable)
                ++told_to_wait;
        });
        client->start();
    }
    BOOST_REQUIRE(run_until(io, [&] { return accepted == 50; }, 10s));
    accepted = 0;
    told_to_wait = 0;
    proxy.cut_all();
    BOOST_REQUIRE(run_until(io, [&] { return accepted == 50; }, 10s));
    BOOST_TEST(told_to_wait > 0u);
    BOOST_TEST(server.authority->refusals().empty()); // never counted towards a ban
    stop_all(io, clients);
}

// A P0 message sent while 500 loads of 200 KB (P3) are being sent arrives within 50 ms.
BOOST_AUTO_TEST_CASE(a_p0_message_overtakes_500_large_p3_loads)
{
    boost::asio::io_context io;
    TestServer server{io};
    auto const reference = pattern(200'000, 5);
    std::size_t loads = 0;
    bool intact = true;
    std::optional<std::int64_t> latency_us;
    std::size_t loads_before_ping = 0;
    server.on_accept = [&](std::shared_ptr<Connection> connection) {
        connection->on<probe::Load>([&](probe::Load load) {
            ++loads;
            intact = intact && load.data == reference;
        });
        connection->on<probe::Ping>([&](probe::Ping ping) {
            latency_us = now_us() - ping.sent_at_us;
            loads_before_ping = loads;
        });
    };
    server.listen();
    auto const key = new_key();
    auto options = server.client_options(key);
    options.send.queue_bytes[index(Priority::p3)] = 256u << 20;
    options.max_backlog = 512u << 20;
    auto client = connect_once(io, tls_for(key), options);
    BOOST_REQUIRE(client.has_value());
    for (std::uint32_t seq = 0; seq < 500; ++seq)
        BOOST_REQUIRE((*client)->notify(probe::Load{seq, reference}).has_value());
    BOOST_REQUIRE(run_until(io, [&] { return loads >= 20; }, 20s));
    BOOST_REQUIRE((*client)->notify(probe::Ping{1, now_us()}).has_value());
    BOOST_REQUIRE(run_until(io, [&] { return latency_us.has_value(); }, 5s));
    BOOST_TEST_MESSAGE("P0 behind " << 500 - loads_before_ping << " loads still queued: " << *latency_us << " µs");
    BOOST_TEST(*latency_us < 50'000);
    BOOST_TEST(loads_before_ping < 400u);
    BOOST_REQUIRE(run_until(io, [&] { return loads == 500; }, 60s));
    BOOST_TEST(intact);
    (*client)->close();
    run_for(io, 60ms);
}

// A slow reader (8 MB/s) slows the sender; its P1 queue stays within its bound, nothing is lost or reordered.
BOOST_AUTO_TEST_CASE(a_slow_reader_keeps_memory_bounded_and_loses_no_p1)
{
    boost::asio::io_context io;
    TestServer server{io};
    std::vector<std::uint32_t> received;
    bool intact = true;
    std::optional<Error> server_closed;
    server.on_accept = [&](std::shared_ptr<Connection> connection) {
        connection->on<probe::Write>([&](probe::Write write) {
            received.push_back(write.seq);
            intact = intact && write.data == pattern(write.data.size(), write.seq);
        });
        connection->on_close([&](const Error& error) { server_closed = error; });
    };
    server.listen();
    FaultProxy proxy{io, local(server.port())};
    proxy.set_rate(FaultProxy::Direction::to_server, 8'000'000);

    std::size_t const bound = 256 * 1024;
    std::uint32_t const total = 800;
    std::size_t const size = 16 * 1024;
    auto const key = new_key();
    auto options = server.client_options(key, proxy.port());
    options.send.queue_bytes[index(Priority::p1)] = bound;
    std::shared_ptr<Connection> client;
    std::uint32_t next = 0;
    std::size_t max_queued = 0;
    std::size_t refusals = 0;
    std::function<void()> send = [&] {
        while (next < total)
        {
            auto const sent = client->notify(probe::Write{next, pattern(size, next)});
            max_queued = std::max<std::size_t>(max_queued,
                                               client->stats().priorities[index(Priority::p1)].queued_bytes);
            if (!sent)
            {
                BOOST_REQUIRE((sent.error().code == Errc::would_block));
                ++refusals;
                return; // on_writable will call again
            }
            ++next;
        }
    };
    std::optional<Error> client_closed;
    auto connected = connect_once(io, tls_for(key), options, [&](const std::shared_ptr<Connection>& connection) {
        connection->on_writable([&](Priority priority) {
            if (priority == Priority::p1)
                send();
        });
        connection->on_close([&](const Error& error) { client_closed = error; });
    });
    BOOST_REQUIRE(connected.has_value());
    client = *connected;
    send();
    BOOST_REQUIRE(run_until(io, [&] { return received.size() == total; }, 60s));
    BOOST_TEST_MESSAGE("refused " << refusals << " times; at most " << max_queued << " bytes queued; the proxy held "
                                  << proxy.max_held() << " bytes at most");
    BOOST_TEST(refusals > 0u);
    BOOST_TEST(max_queued <= bound);
    BOOST_TEST(proxy.max_held() <= 2u * 16 * 1024);
    BOOST_TEST(intact);
    for (std::uint32_t i = 0; i < total; ++i)
        BOOST_TEST(received[i] == i);
    BOOST_TEST(!client_closed.has_value());
    BOOST_TEST(!server_closed.has_value());
    BOOST_TEST(client->stats().priorities[index(Priority::p1)].refused == refusals);
    client->close();
    run_for(io, 60ms);
}

// The round trip through a proxy that holds every piece 15 ms each way.
BOOST_AUTO_TEST_CASE(the_round_trip_shows_a_network_delay)
{
    boost::asio::io_context io;
    TestServer server{io};
    server.options.timing.heartbeat_interval = 50ms;
    server.listen();
    FaultProxy proxy{io, local(server.port())};
    proxy.set_delay(15ms);
    auto const key = new_key();
    auto options = server.client_options(key, proxy.port());
    auto client = connect_once(io, tls_for(key), options);
    BOOST_REQUIRE(client.has_value());
    run_for(io, 1500ms);
    auto const stats = (*client)->stats();
    BOOST_REQUIRE(stats.smoothed_rtt.has_value());
    BOOST_TEST_MESSAGE("round trip " << stats.smoothed_rtt->count() << " µs");
    BOOST_TEST(stats.smoothed_rtt->count() >= 25'000);
    BOOST_TEST(stats.smoothed_rtt->count() < 120'000);
    BOOST_REQUIRE(stats.clock_offset.has_value());
    BOOST_TEST(std::abs(stats.clock_offset->count()) < 40'000); // same clock; the error is half the asymmetry
    (*client)->close();
    run_for(io, 100ms);
}

// Random cuts, freezes and delays, many times, under traffic: no crash, no leak (ASan), and everyone is back at
// the end with a working link.
BOOST_AUTO_TEST_CASE(random_cuts_crash_nobody)
{
    boost::asio::io_context io;
    TestServer server{io};
    auto timing = fast_timing();
    timing.missed_heartbeats = 5; // a freeze ends links too
    server.options.timing = timing;
    std::size_t resyncs = 0;
    server.on_accept = [&](std::shared_ptr<Connection> connection) {
        connection->on<probe::Write>([&](probe::Write) { ++resyncs; });
        connection->on<probe::Load>([](probe::Load) {});
        connection->on<probe::Echo>([](probe::Echo echo, Responder<probe::Echo> reply) {
            (void)reply.reply(probe::Echoed{std::move(echo.data)});
        });
    };
    server.listen();
    FaultProxy proxy{io, local(server.port())};
    auto const clients = make_clients(io, server, proxy.port(), 10, 3000, timing);
    std::size_t replies = 0;
    std::size_t failures = 0;
    for (auto const& client : clients)
    {
        client->on_connected([](const std::shared_ptr<Connection>& connection) {
            (void)connection->notify(probe::Write{0, pattern(1000)}); // the full resynchronisation
        });
        client->start();
    }
    std::mt19937_64 random{7};
    auto const roll = [&](std::uint64_t below) { return random() % below; };
    constexpr int rounds = 40;
    for (int round = 0; round < rounds; ++round)
    {
        for (auto const& client : clients)
        {
            auto const connection = client->connection();
            if (!connection)
                continue;
            connection->request(probe::Echo{pattern(roll(4000), static_cast<std::uint32_t>(round))},
                                [&](cm::expected<probe::Echoed, Error> reply) { ++(reply ? replies : failures); });
            if (roll(4) == 0)
                (void)connection->notify(probe::Load{0, pattern(roll(300'000))});
        }
        switch (roll(20))
        {
        case 0:
        case 1:
        case 2: proxy.cut_all(); break;
        case 3:
        case 4:
            proxy.freeze(FaultProxy::Direction::to_server, true);
            proxy.freeze(FaultProxy::Direction::to_client, true);
            run_for(io, std::chrono::milliseconds{50 + roll(200)});
            proxy.freeze(FaultProxy::Direction::to_server, false);
            proxy.freeze(FaultProxy::Direction::to_client, false);
            break;
        case 5: proxy.set_delay(std::chrono::milliseconds{roll(20)}); break;
        case 6: proxy.freeze(FaultProxy::Direction::to_client, true); break;
        case 7: proxy.freeze(FaultProxy::Direction::to_client, false); break;
        default: break;
        }
        run_for(io, std::chrono::milliseconds{5 + roll(40)});
    }
    proxy.set_delay(0ms);
    proxy.freeze(FaultProxy::Direction::to_server, false);
    proxy.freeze(FaultProxy::Direction::to_client, false);

    // Everyone comes back, and works.
    BOOST_REQUIRE(run_until(io, [&] {
        return std::ranges::all_of(clients, [](const auto& client) { return client->connection() != nullptr; });
    }, 20s));
    std::size_t last_replies = 0;
    for (auto const& client : clients)
        client->connection()->request(probe::Echo{pattern(100)}, [&](cm::expected<probe::Echoed, Error> reply) {
            if (reply && reply->data == pattern(100))
                ++last_replies;
        });
    BOOST_REQUIRE(run_until(io, [&] { return last_replies == clients.size(); }, 10s));
    std::uint64_t reconnections = 0;
    for (auto const& client : clients)
        reconnections += client->stats().reconnections;
    BOOST_TEST_MESSAGE(replies << " replies, " << failures << " failed requests, " << reconnections
                               << " reconnections, " << resyncs << " resynchronisations");
    // The cuts did happen.
    BOOST_TEST(reconnections > 5u);
    // One full resynchronisation per connection (a cut right after it may lose it: it is sent again at the next).
    BOOST_TEST(resyncs >= clients.size());
    BOOST_TEST(resyncs <= reconnections + clients.size());
    BOOST_TEST(replies > 0u);
    stop_all(io, clients);
}

BOOST_AUTO_TEST_SUITE_END()
