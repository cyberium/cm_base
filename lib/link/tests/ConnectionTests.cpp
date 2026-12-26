// SPDX-License-Identifier: MIT
// Protocol 3 on a real link (localhost, one thread): priorities, chunks, backpressure, drain, retry delays, heartbeat
// measures, counters, progressive admission, and the Reconnector.
#include "Support.h"

#include <cm/link/Testing.h>

#include <boost/asio/executor_work_guard.hpp>

#include <algorithm>
#include <atomic>
#include <map>
#include <set>
#include <thread>

using namespace cm::link;
using namespace cm::link::test;
using namespace std::chrono_literals;

namespace
{

// One server and one client, connected; the server records what it receives.
struct Pair
{
    Pair()
    {
        server.on_accept = [this](std::shared_ptr<Connection> connection) {
            connection->on<probe::Load>([this](probe::Load load) {
                loads.push_back(load.seq);
                load_ok = load_ok && load.data == pattern(load.data.size(), load.seq);
            });
            connection->on<probe::Write>([this](probe::Write write) { writes.push_back(write.seq); });
            connection->on<probe::Chat>([this](probe::Chat chat) { chats.push_back(chat.seq); });
            connection->on<probe::Ping>([this](probe::Ping ping) {
                pings.push_back(ping.seq);
                ping_latency_us.push_back(now_us() - ping.sent_at_us);
                loads_before_ping.push_back(loads.size());
            });
            connection->on<probe::Echo>([](probe::Echo echo, Responder<probe::Echo> reply) {
                (void)reply.reply(probe::Echoed{std::move(echo.data)});
            });
            connection->on_close([this](const Error& error) { server_closed = error; });
            if (setup_server)
                setup_server(connection);
        };
    }

    ~Pair()
    {
        if (client)
            client->close();
        run_for(io, 60ms);
    }

    void start(ClientOptions options)
    {
        server.listen();
        auto key = new_key();
        auto base = server.client_options(key);
        options.host = base.host;
        options.port = base.port;
        options.server_key = base.server_key;
        options.software = base.software;
        auto connected = connect_once(io, tls_for(key), options, [this](const std::shared_ptr<Connection>& c) {
            c->on_close([this](const Error& error) { client_closed = error; });
            c->on_writable([this](Priority priority) { writable.push_back(priority); });
            c->on_drain([this](const std::string& message) { drained = message; });
        });
        BOOST_REQUIRE_MESSAGE(connected.has_value(), (connected ? std::string{} : connected.error().message));
        client = *connected;
        BOOST_REQUIRE(run_until(io, [&] { return server.accepted.size() == 1; }));
    }

    void start()
    {
        ClientOptions options;
        options.timing = fast_timing();
        start(options);
    }

    std::shared_ptr<Connection> served() const { return server.accepted.at(0); }

    boost::asio::io_context io;
    TestServer server{io};
    std::function<void(std::shared_ptr<Connection>)> setup_server;
    std::shared_ptr<Connection> client;
    std::vector<std::uint32_t> loads;
    std::vector<std::uint32_t> writes;
    std::vector<std::uint32_t> chats;
    std::vector<std::uint32_t> pings;
    std::vector<std::int64_t> ping_latency_us;
    std::vector<std::size_t> loads_before_ping;
    bool load_ok = true;
    std::vector<Priority> writable;
    std::optional<std::string> drained;
    std::optional<Error> server_closed;
    std::optional<Error> client_closed;
};

// A client whose server stops reading once the link is open (its io_context stopped): what the client sends fills the
// sockets, then waits. The server's heartbeat is `heartbeat` (announced in Welcome: the client's too).
struct FrozenPeer
{
    static constexpr std::uint32_t missed = 5;

    explicit FrozenPeer(std::chrono::milliseconds heartbeat)
    {
        server.options.timing.heartbeat_interval = heartbeat;
        server.options.timing.missed_heartbeats = missed;
        server.on_accept = [this](const std::shared_ptr<Connection>&) { accepted = true; };
        server.listen();
        auto guard = boost::asio::make_work_guard(server_io);
        std::thread running{[this] { server_io.run(); }};
        auto key = new_key();
        auto options = server.client_options(key);
        options.timing.missed_heartbeats = missed;
        auto connected = connect_once(io, tls_for(key), options, [this](const std::shared_ptr<Connection>& c) {
            c->on_close([this](const Error& error) { closed = error; });
        });
        auto const end = std::chrono::steady_clock::now() + 10s;
        while (!accepted && std::chrono::steady_clock::now() < end)
            std::this_thread::sleep_for(5ms);
        server_io.stop(); // frozen from now on: nothing read, nothing written
        running.join();
        BOOST_REQUIRE_MESSAGE(connected.has_value(), (connected ? std::string{} : connected.error().message));
        BOOST_REQUIRE(accepted);
        client = *connected;
    }

    // Queues `bytes` of P3 loads: more than the sockets hold, so that the writes stop moving.
    void queue(std::size_t bytes)
    {
        constexpr std::size_t piece = 1'000'000;
        for (std::uint32_t seq = 0; seq * piece < bytes; ++seq)
            BOOST_REQUIRE(client->notify(probe::Load{seq, pattern(piece, seq)}).has_value());
    }

    boost::asio::io_context server_io;
    TestServer server{server_io};
    std::atomic<bool> accepted{false};
    boost::asio::io_context io;
    std::shared_ptr<Connection> client;
    std::optional<Error> closed;
};

} // namespace

BOOST_AUTO_TEST_SUITE(link_v3)

// Messages of every size arrive whole, in order within their priority (FIFO), chunked above 64 KiB.
BOOST_AUTO_TEST_CASE(fifo_within_a_priority_and_chunked_messages_arrive_whole)
{
    Pair pair;
    pair.start();
    std::vector<std::size_t> const sizes{0, 1, 65'536 - 4 - 4, 65'536, 65'537, 200'000, 1'000'000, 3, 2'000'000};
    for (std::uint32_t seq = 0; seq < sizes.size(); ++seq)
    {
        BOOST_REQUIRE(pair.client->notify(probe::Load{seq, pattern(sizes[seq], seq)}).has_value());
        BOOST_REQUIRE(pair.client->notify(probe::Write{seq, pattern(100, seq)}).has_value());
    }
    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.loads.size() == sizes.size(); }));
    BOOST_TEST(pair.load_ok);
    std::vector<std::uint32_t> expected(sizes.size());
    for (std::uint32_t i = 0; i < expected.size(); ++i)
        expected[i] = i;
    BOOST_TEST(pair.loads == expected, boost::test_tools::per_element());
    BOOST_TEST(pair.writes == expected, boost::test_tools::per_element());

    // A 2 MB reply to a request.
    std::optional<cm::expected<probe::Echoed, Error>> reply;
    pair.client->request(probe::Echo{pattern(2'000'000, 9)},
                         [&](cm::expected<probe::Echoed, Error> r) { reply = std::move(r); });
    BOOST_REQUIRE(run_until(pair.io, [&] { return reply.has_value(); }));
    BOOST_REQUIRE(reply->has_value());
    BOOST_TEST(((*reply)->data == pattern(2'000'000, 9)));

    auto const stats = pair.client->stats();
    auto const& p3 = stats.priorities[index(Priority::p3)];
    BOOST_TEST(p3.messages_out == sizes.size());
    BOOST_TEST(p3.frames_out > p3.messages_out); // chunks
    BOOST_TEST(stats.priorities[index(Priority::p1)].messages_out == sizes.size());
    BOOST_TEST(stats.priorities[index(Priority::p2)].messages_in == 1u); // the echo's reply
    BOOST_TEST(p3.queued_bytes == 0u);
    BOOST_TEST(p3.queued_messages == 0u);
    auto const served = pair.served()->stats();
    BOOST_TEST(served.priorities[index(Priority::p3)].messages_in == sizes.size());
    BOOST_TEST(served.priorities[index(Priority::p3)].bytes_in == p3.bytes_out);
}

// A P0 message queued behind a backlog of P3 loads goes first: it waits for at most the chunk being written.
BOOST_AUTO_TEST_CASE(p0_goes_before_a_p3_backlog)
{
    Pair pair;
    ClientOptions options;
    options.timing = fast_timing();
    options.send.queue_bytes[index(Priority::p3)] = 64u << 20;
    pair.start(options);
    for (std::uint32_t seq = 0; seq < 100; ++seq)
        BOOST_REQUIRE(pair.client->notify(probe::Load{seq, pattern(200'000, seq)}).has_value());
    BOOST_REQUIRE(pair.client->notify(probe::Ping{1, now_us()}).has_value());
    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.loads.size() == 100; }));
    BOOST_REQUIRE(pair.pings.size() == 1u);
    BOOST_TEST(pair.loads_before_ping[0] == 0u); // posted after the loads, received before all of them
    BOOST_TEST(pair.load_ok);
}

// A full queue refuses: would_block, nothing queued, then on_writable once it has room. A stream is dropped and
// counted instead.
BOOST_AUTO_TEST_CASE(a_full_queue_refuses_then_says_when_it_has_room)
{
    Pair pair;
    ClientOptions options;
    options.timing = fast_timing();
    options.send.queue_bytes[index(Priority::p1)] = 100'000;
    options.send.queue_bytes[index(Priority::p2)] = 50'000;
    pair.start(options);

    // Without running the io_context, nothing leaves the queues: the bound is reached.
    std::uint32_t sent = 0;
    cm::expected<void, Error> result;
    while ((result = pair.client->notify(probe::Write{sent, pattern(10'000, sent)})).has_value())
        ++sent;
    BOOST_TEST((result.error().code == Errc::would_block));
    BOOST_TEST(sent == 9u); // 9 × (10 000 + 8 + 12) bytes fit in 100 000
    auto stats = pair.client->stats();
    BOOST_TEST(stats.priorities[index(Priority::p1)].refused == 1u);
    BOOST_TEST(stats.priorities[index(Priority::p1)].queued_messages == 9u);
    BOOST_TEST(stats.priorities[index(Priority::p1)].queued_bytes <= 100'000u);

    std::uint32_t chats = 0;
    while (pair.client->notify(probe::Chat{chats, pattern(10'000, chats)}).has_value())
        ++chats;
    BOOST_TEST(pair.client->stats().priorities[index(Priority::p2)].dropped == 1u);

    // A request is refused the same way.
    std::optional<cm::expected<probe::Echoed, Error>> refused;
    pair.client->request(probe::Echo{pattern(60'000)}, [&](cm::expected<probe::Echoed, Error> r) { refused = r; });

    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.writes.size() == sent && refused.has_value(); }));
    BOOST_REQUIRE(!refused->has_value());
    BOOST_TEST((refused->error().code == Errc::would_block));
    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.writable.size() >= 2; }));
    BOOST_TEST(std::ranges::count(pair.writable, Priority::p1) == 1);
    BOOST_TEST(std::ranges::count(pair.writable, Priority::p2) == 1);
    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.chats.size() == chats; }));

    // The refused write is sent again: nothing lost, in order.
    BOOST_REQUIRE(pair.client->notify(probe::Write{sent, pattern(10'000, sent)}).has_value());
    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.writes.size() == sent + 1; }));
    for (std::uint32_t i = 0; i <= sent; ++i)
        BOOST_TEST(pair.writes[i] == i);

    // A message larger than its bound goes when its queue is empty.
    BOOST_REQUIRE(pair.client->notify(probe::Write{100, pattern(200'000)}).has_value());
    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.writes.size() == sent + 2; }));
}

BOOST_AUTO_TEST_CASE(sending_on_a_closed_link_says_so)
{
    Pair pair;
    pair.start();
    pair.client->close();
    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.client_closed.has_value(); }));
    auto const result = pair.client->notify(probe::Ping{});
    BOOST_REQUIRE(!result.has_value());
    BOOST_TEST((result.error().code == Errc::closed));
    std::optional<cm::expected<probe::Echoed, Error>> reply;
    pair.client->request(probe::Echo{}, [&](cm::expected<probe::Echoed, Error> r) { reply = r; });
    BOOST_REQUIRE(run_until(pair.io, [&] { return reply.has_value(); }));
    BOOST_TEST((reply->error().code == Errc::closed));
    BOOST_TEST(pair.client->stats().priorities[index(Priority::p2)].queued_bytes == 0u);
}

// Goodbye comes after everything already queued: nothing sent before it is lost.
BOOST_AUTO_TEST_CASE(goodbye_comes_after_what_was_queued)
{
    Pair pair;
    pair.start();
    for (std::uint32_t seq = 0; seq < 20; ++seq)
        BOOST_REQUIRE(pair.client->notify(probe::Load{seq, pattern(100'000, seq)}).has_value());
    pair.client->goodbye(GoodbyeReason::shutdown, "bye");
    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.server_closed.has_value(); }));
    BOOST_TEST(pair.loads.size() == 20u);
    BOOST_TEST((pair.server_closed->code == Errc::goodbye));
    BOOST_TEST((pair.served()->peer_goodbye() == GoodbyeReason::shutdown));
}

// The linger counts from the half-close, never from the goodbye: a flush much longer than the linger still delivers
// everything (the defect of a linger started at the goodbye: it cut the flush short, under load).
BOOST_AUTO_TEST_CASE(a_flush_longer_than_the_linger_delivers_everything)
{
    Pair pair;
    pair.server.options.timing.heartbeat_interval = 200ms;
    ClientOptions options;
    options.timing = fast_timing();
    options.timing.linger = 10ms;
    pair.start(options);
    constexpr std::uint32_t count = 40; // 8 MB: far more than 10 ms of TLS on one thread
    for (std::uint32_t seq = 0; seq < count; ++seq)
        BOOST_REQUIRE(pair.client->notify(probe::Load{seq, pattern(200'000, seq)}).has_value());
    pair.client->goodbye(GoodbyeReason::shutdown, "bye");
    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.server_closed.has_value(); }, 30s));
    BOOST_TEST(pair.loads.size() == count);
    BOOST_TEST(pair.load_ok);
    BOOST_TEST((pair.server_closed->code == Errc::goodbye));
}

// A peer that takes nothing more: the closing side gives up heartbeat_interval × missed_heartbeats after the last
// write that moved, never before; abort() ends it at once.
BOOST_AUTO_TEST_CASE(a_peer_that_reads_nothing_is_given_up_after_five_heartbeats_or_at_once_by_abort)
{
    constexpr auto heartbeat = 300ms;
    constexpr auto bound = heartbeat * FrozenPeer::missed;
    {
        FrozenPeer peer{heartbeat};
        peer.queue(24'000'000);
        auto const said = std::chrono::steady_clock::now();
        peer.client->goodbye(GoodbyeReason::shutdown, "bye");
        BOOST_REQUIRE(run_until(peer.io, [&] { return peer.closed.has_value(); }, 30s));
        BOOST_TEST((std::chrono::steady_clock::now() - said >= bound));
        BOOST_TEST((peer.closed->code == Errc::closed));
    }
    {
        FrozenPeer peer{heartbeat};
        peer.queue(24'000'000);
        peer.client->goodbye(GoodbyeReason::shutdown, "bye");
        run_for(peer.io, 100ms);
        BOOST_TEST_REQUIRE(!peer.closed.has_value()); // still flushing
        auto const aborted = std::chrono::steady_clock::now();
        peer.client->abort();
        BOOST_REQUIRE(run_until(peer.io, [&] { return peer.closed.has_value(); }, 10s));
        BOOST_TEST((std::chrono::steady_clock::now() - aborted < bound));
        BOOST_TEST(peer.closed->message.find("aborted") != std::string::npos, peer.closed->message);
        BOOST_TEST(peer.client->stats().priorities[index(Priority::p3)].queued_bytes == 0u); // dropped
    }
}

// A stop's own grace (abort_after, as cm_login, cm_social, the supervision link and cm_node give it): an io_context
// that runs until its links end ends within the grace in front of a peer that reads nothing, and is not held by the
// grace when the link closes by itself.
BOOST_AUTO_TEST_CASE(a_stop_s_grace_bounds_a_closing_link_and_holds_nothing_after_it)
{
    constexpr auto heartbeat = 300ms; // the library's own bound: 5 heartbeats, 1.5 s
    constexpr auto grace = 200ms;
    {
        FrozenPeer peer{heartbeat};
        peer.queue(24'000'000);
        auto const stopping = std::chrono::steady_clock::now();
        peer.client->goodbye(GoodbyeReason::shutdown, "bye");
        peer.client->abort_after(grace);
        peer.client.reset();
        peer.io.restart();
        peer.io.run(); // nothing else holds it: until the link ends
        auto const took = std::chrono::steady_clock::now() - stopping;
        BOOST_TEST((took >= grace));
        BOOST_TEST((took < heartbeat * 5));
        BOOST_REQUIRE(peer.closed.has_value());
        BOOST_TEST(peer.closed->message.find("aborted") != std::string::npos, peer.closed->message);
    }
    {
        Pair pair;
        pair.start();
        BOOST_REQUIRE(pair.client->notify(probe::Load{1, pattern(100'000, 1)}).has_value());
        auto const stopping = std::chrono::steady_clock::now();
        pair.client->goodbye(GoodbyeReason::shutdown, "bye");
        pair.client->abort_after(30s);
        BOOST_REQUIRE(run_until(pair.io, [&] { return pair.client_closed.has_value(); }));
        BOOST_TEST(pair.loads.size() == 1u);
        BOOST_TEST(pair.client_closed->message.find("aborted") == std::string::npos, pair.client_closed->message);
        // The grace's timer went with the link: nothing of the client's is left to run.
        pair.server.stop();
        pair.client.reset();
        pair.io.restart();
        pair.io.run();
        BOOST_TEST((std::chrono::steady_clock::now() - stopping < 10s));
    }
}

// Goodbye{drain}: the link stays open, the peer is told.
BOOST_AUTO_TEST_CASE(drain_keeps_the_link_open)
{
    Pair pair;
    pair.start();
    pair.served()->goodbye(GoodbyeReason::drain, "upgrading");
    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.drained.has_value(); }));
    BOOST_TEST(*pair.drained == "upgrading");
    BOOST_TEST(pair.client->peer_draining());
    BOOST_TEST(pair.client->is_open());
    BOOST_REQUIRE(pair.client->notify(probe::Write{1, {}}).has_value()); // still carries what is in flight
    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.writes.size() == 1; }));
    pair.served()->goodbye(GoodbyeReason::restart, "now");
    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.client_closed.has_value(); }));
    BOOST_TEST((pair.client->peer_goodbye() == GoodbyeReason::restart));
}

BOOST_AUTO_TEST_CASE(an_error_reply_carries_a_retry_delay)
{
    Pair pair;
    pair.setup_server = [](const std::shared_ptr<Connection>& connection) {
        connection->on<probe::Echo>([](probe::Echo, Responder<probe::Echo> reply) {
            reply.fail(Errc::unavailable, "busy", 1500ms);
        });
    };
    pair.start();
    std::optional<cm::expected<probe::Echoed, Error>> reply;
    pair.client->request(probe::Echo{}, [&](cm::expected<probe::Echoed, Error> r) { reply = r; });
    BOOST_REQUIRE(run_until(pair.io, [&] { return reply.has_value(); }));
    BOOST_REQUIRE(!reply->has_value());
    BOOST_TEST((reply->error().code == Errc::unavailable));
    BOOST_TEST(reply->error().message == "busy");
    BOOST_TEST(reply->error().retry_after.count() == 1500);
}

// The heartbeats' echoes give the round trip and the clock offset; an offset above 1 s is an alarm.
BOOST_AUTO_TEST_CASE(heartbeats_measure_the_round_trip_and_the_clock_offset)
{
    Pair pair;
    pair.start();
    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.client->stats().clock_offset.has_value(); }));
    auto stats = pair.client->stats();
    BOOST_REQUIRE(stats.rtt.has_value());
    BOOST_REQUIRE(stats.smoothed_rtt.has_value());
    BOOST_TEST(stats.rtt->count() >= 0);
    BOOST_TEST(stats.rtt->count() < 100'000); // localhost: well under 100 ms
    BOOST_TEST(std::abs(stats.clock_offset->count()) < 100'000);
    BOOST_TEST(!stats.clock_alarm());

    testing::set_clock_skew(pair.served(), 2s); // the server's clock runs 2 s ahead
    BOOST_REQUIRE(run_until(pair.io, [&] {
        auto const offset = pair.client->stats().clock_offset;
        return offset && std::abs(offset->count() - 2'000'000) < 50'000;
    }));
    BOOST_TEST(pair.client->stats().clock_alarm());
    BOOST_REQUIRE(run_until(pair.io, [&] {
        auto const offset = pair.served()->stats().clock_offset;
        return offset && std::abs(offset->count() + 2'000'000) < 50'000; // and the server sees ours 2 s behind
    }));
}

// The test hook drops a whole message before encryption; the link stays.
BOOST_AUTO_TEST_CASE(a_dropped_message_leaves_the_link_alone)
{
    Pair pair;
    pair.start();
    testing::set_send_filter(pair.client, [](std::uint16_t opcode) { return opcode == raw(probe::Write::opcode); });
    BOOST_REQUIRE(pair.client->notify(probe::Write{1, {}}).has_value());
    BOOST_REQUIRE(pair.client->notify(probe::Load{2, pattern(100'000, 2)}).has_value());
    BOOST_REQUIRE(run_until(pair.io, [&] { return pair.loads.size() == 1; }));
    BOOST_TEST(pair.writes.empty());
    BOOST_TEST(pair.client->is_open());
    BOOST_TEST(pair.client->stats().priorities[index(Priority::p1)].queued_messages == 0u);
}

BOOST_AUTO_TEST_CASE(admission_gives_each_refused_client_its_own_slot)
{
    auto now = std::chrono::steady_clock::time_point{} + 1h;
    AdmissionGate gate{Admission{3, 10, 1s}, [&] { return now; }};
    BOOST_TEST(!gate.admit().has_value());
    BOOST_TEST(!gate.admit().has_value());
    BOOST_TEST(!gate.admit().has_value());
    std::vector<std::int64_t> waits;
    for (int i = 0; i < 12; ++i)
        waits.push_back(gate.admit().value().count());
    BOOST_TEST(waits.front() == 100);
    BOOST_TEST(waits[1] == 200);
    BOOST_TEST(waits[8] == 900);
    BOOST_TEST(waits.back() == 1000); // capped at max_delay
    now += 1s;                        // 10 tokens again, up to the burst of 3
    BOOST_TEST(!gate.admit().has_value());

    AdmissionGate unlimited{Admission{1, 0, 1s}};
    for (int i = 0; i < 100; ++i)
        BOOST_TEST(!unlimited.admit().has_value());
}

// Progressive admission end to end: the second Hello of a crowd waits its turn (`unavailable` with a delay), and the
// refusal is no reason for a ban.
BOOST_AUTO_TEST_CASE(a_crowd_is_admitted_progressively)
{
    boost::asio::io_context io;
    TestServer server{io};
    server.options.admission = Admission{1, 1, 5s}; // one at once, then one per second
    server.listen();
    auto const first_key = new_key();
    auto const second_key = new_key();
    auto first = connect_once(io, tls_for(first_key), server.client_options(first_key));
    BOOST_REQUIRE(first.has_value());
    auto second = connect_once(io, tls_for(second_key), server.client_options(second_key));
    BOOST_REQUIRE(!second.has_value());
    BOOST_TEST((second.error().code == Errc::unavailable));
    BOOST_TEST(second.error().retry_after.count() >= 900);
    BOOST_TEST(second.error().retry_after.count() <= 1000);
    BOOST_TEST(server.authority->refusals().empty());
    run_for(io, second.error().retry_after + 50ms);
    auto again = connect_once(io, tls_for(second_key), server.client_options(second_key));
    BOOST_TEST(again.has_value());
    (*first)->close();
    if (again)
        (*again)->close();
    run_for(io, 60ms);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(reconnector)

BOOST_AUTO_TEST_CASE(delays_double_with_jitter_and_respect_the_server)
{
    boost::asio::io_context io;
    auto const key = new_key();
    Reconnector::Options options;
    options.seed = 42;
    auto const reconnector = Reconnector::create(io.get_executor(), tls_for(key), options);
    for (int round = 0; round < 200; ++round)
    {
        auto const first = reconnector->delay(0).count();
        BOOST_TEST(first >= 187);
        BOOST_TEST(first <= 313);
        auto const third = reconnector->delay(2).count();
        BOOST_TEST(third >= 750);
        BOOST_TEST(third <= 1250);
        auto const late = reconnector->delay(30).count();
        BOOST_TEST(late >= 3750);
        BOOST_TEST(late <= 6250);
    }
    BOOST_TEST(reconnector->delay(0, 7s).count() == 7000);

    // The same seed draws the same delays; spread, not all equal.
    auto const a = Reconnector::create(io.get_executor(), tls_for(key), options);
    auto const b = Reconnector::create(io.get_executor(), tls_for(key), options);
    std::set<std::int64_t> seen;
    for (int i = 0; i < 20; ++i)
    {
        auto const da = a->delay(0).count();
        BOOST_TEST(da == b->delay(0).count());
        seen.insert(da);
    }
    BOOST_TEST(seen.size() > 10u);
}

// It reconnects after a cut, runs its hook each time (the full resynchronisation), and stops for good on revoked.
BOOST_AUTO_TEST_CASE(reconnects_resynchronises_and_stops_when_revoked)
{
    boost::asio::io_context io;
    TestServer server{io};
    std::vector<std::uint32_t> resyncs;
    server.on_accept = [&](std::shared_ptr<Connection> connection) {
        connection->on<probe::Write>([&](probe::Write write) { resyncs.push_back(write.seq); });
    };
    server.listen();
    auto const key = new_key();
    Reconnector::Options options;
    options.client = server.client_options(key);
    options.seed = 1;
    auto const link = Reconnector::create(io.get_executor(), tls_for(key), options);
    std::uint32_t connected = 0;
    std::uint32_t disconnected = 0;
    std::optional<Error> revoked;
    link->on_connected([&](const std::shared_ptr<Connection>& connection) {
        ++connected;
        (void)connection->notify(probe::Write{connected, {}}); // "everything we hold"
    });
    link->on_disconnected([&](const Error&) { ++disconnected; });
    link->on_revoked([&](const Error& error) { revoked = error; });
    link->start();
    BOOST_REQUIRE(run_until(io, [&] { return resyncs.size() == 1; }));
    BOOST_TEST(link->connection() != nullptr);

    auto const cut_at = std::chrono::steady_clock::now();
    server.accepted.back()->close(); // the server goes away: the client comes back after 250 ms ± 25 %
    BOOST_REQUIRE(run_until(io, [&] { return resyncs.size() == 2; }));
    auto const back_after = std::chrono::steady_clock::now() - cut_at;
    BOOST_TEST(back_after >= 180ms);
    BOOST_TEST(back_after < 2s);
    BOOST_TEST(disconnected == 1u);
    BOOST_TEST(link->stats().reconnections == 1u);

    server.accepted.back()->goodbye(GoodbyeReason::revoked, "key revoked");
    BOOST_REQUIRE(run_until(io, [&] { return revoked.has_value(); }));
    BOOST_TEST(link->stopped());
    run_for(io, 600ms);
    BOOST_TEST(connected == 2u); // never again
    BOOST_TEST(link->connection() == nullptr);
}

// The first connection enrols with the token; failures are retried, growing, and reported.
BOOST_AUTO_TEST_CASE(enrols_once_and_retries_failures)
{
    boost::asio::io_context io;
    TestServer server{io};
    server.listen();
    auto const key = new_key();
    auto const token = server.authority->invite(PeerRole::game);
    BOOST_REQUIRE(token.has_value());
    Reconnector::Options options;
    options.client.host = "127.0.0.1";
    options.client.port = server.port();
    options.client.server_key = server.key.fingerprint();
    options.client.enrol_token = *token;
    options.client.name = "pc2";
    options.client.timing = fast_timing();
    options.seed = 2;
    auto const link = Reconnector::create(io.get_executor(), tls_for(key), options);
    std::vector<std::chrono::milliseconds> waits;
    link->on_failed([&](const Error&, std::chrono::milliseconds next) { waits.push_back(next); });
    link->start();
    BOOST_REQUIRE(run_until(io, [&] { return link->connection() != nullptr; }));
    BOOST_TEST(server.authority->find(key.fingerprint()).has_value()); // enrolled

    // The server is gone: the first attempt comes 250 ms ± 25 % after the cut, then the failures wait longer and
    // longer (500, 1000 ms ± 25 %).
    // Windows takes 2 s to say that a port is closed.
    auto const port = server.port();
    server.stop();
    BOOST_REQUIRE(run_until(io, [&] { return waits.size() >= 3; }, 15s));
    BOOST_TEST(waits[0].count() >= 375);
    BOOST_TEST(waits[0].count() <= 625);
    BOOST_TEST(waits[1].count() >= 750);
    BOOST_TEST(waits[1].count() <= 1250);
    BOOST_TEST(waits[2].count() >= 1500);
    link->stop();
    run_for(io, 50ms);
    (void)port;
}

BOOST_AUTO_TEST_SUITE_END()
