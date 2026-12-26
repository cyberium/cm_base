// SPDX-License-Identifier: MIT
// End to end on localhost, in one process and one thread: TLS 1.3 with pinned keys, enrolment, handshake, messages.
#include <boost/test/unit_test.hpp>

#include <cm/link/Connection.h>
#include <cm/link/msg/Realm.h>
#include <cm/link/msg/Session.h>

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/write.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <functional>
#include <vector>

using namespace cm::link;
using namespace std::chrono_literals;
namespace asio = boost::asio;
using tcp = asio::ip::tcp;

namespace
{

// An empty payload: a frame header with nothing after it.
struct Empty
{
    static void fields(auto&, auto&) {}
    bool operator==(const Empty&) const = default;
};

Timing fast_timing()
{
    Timing timing;
    timing.handshake_timeout = 2s;
    timing.heartbeat_interval = 20ms;
    timing.missed_heartbeats = 100; // 2 s: a loaded machine holds the program for more than 100 ms
    timing.request_timeout = 2s;
    timing.linger = 50ms;
    return timing;
}

// The error message of a failed connection, for test logs.
std::string why(const cm::expected<std::shared_ptr<Connection>, Error>& result)
{
    return result.has_value() ? std::string{} : result.error().message;
}

KeyPair new_key()
{
    auto key = KeyPair::generate();
    BOOST_REQUIRE(key.has_value());
    return *key;
}

TlsContext tls_for(const KeyPair& key)
{
    auto context = make_tls_context(key);
    BOOST_REQUIRE(context.has_value());
    return *context;
}

// A TLS client driven by hand: sends `bytes` once, then reads forever and never writes again (no heartbeats).
struct RawClient
{
    explicit RawClient(asio::io_context& io, const TlsContext& tls) : stream(io, *tls) {}

    void start(const tcp::endpoint& endpoint, std::vector<std::uint8_t> bytes)
    {
        out = std::move(bytes);
        stream.lowest_layer().async_connect(endpoint, [this](const boost::system::error_code& error) {
            if (error)
                return void(closed = true);
            stream.async_handshake(asio::ssl::stream_base::client, [this](const boost::system::error_code& e) {
                if (e)
                    return void(closed = true);
                asio::async_write(stream, asio::buffer(out),
                                  [this](const boost::system::error_code&, std::size_t) { read(); });
            });
        });
    }

    void read()
    {
        stream.async_read_some(asio::buffer(buffer), [this](const boost::system::error_code& error, std::size_t n) {
            if (error)
                return void(closed = true);
            received.insert(received.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(n));
            read();
        });
    }

    // The frames received so far.
    std::vector<Frame> frames() const
    {
        FrameDecoder decoder;
        decoder.feed(received);
        std::vector<Frame> all;
        for (;;)
        {
            auto next = decoder.next();
            if (!next || !next->has_value())
                return all;
            all.push_back(std::move(**next));
        }
    }

    asio::ssl::stream<tcp::socket> stream;
    std::vector<std::uint8_t> out;
    std::array<std::uint8_t, 4096> buffer{};
    std::vector<std::uint8_t> received;
    bool closed = false;
};

// A TLS server driven by hand: accepts one client, reads its first frame (Hello), answers `reply` (built for
// request id 1, the first request of a client), then reads until the client closes.
struct RawServer
{
    RawServer(asio::io_context& io, const TlsContext& tls)
        : acceptor(io, tcp::endpoint{asio::ip::make_address("127.0.0.1"), 0}), stream(io, *tls)
    {
    }

    void start(std::vector<std::uint8_t> bytes)
    {
        reply = std::move(bytes);
        acceptor.async_accept(stream.lowest_layer(), [this](const boost::system::error_code& error) {
            if (error)
                return void(closed = true);
            stream.async_handshake(asio::ssl::stream_base::server, [this](const boost::system::error_code& e) {
                if (e)
                    return void(closed = true);
                read();
            });
        });
    }

    void read()
    {
        stream.async_read_some(asio::buffer(buffer), [this](const boost::system::error_code& error, std::size_t n) {
            if (error)
                return void(closed = true);
            received.insert(received.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(n));
            if (!answered && received.size() >= frame_header_size)
            {
                answered = true;
                asio::async_write(stream, asio::buffer(reply), [](const boost::system::error_code&, std::size_t) {});
            }
            read();
        });
    }

    tcp::acceptor acceptor;
    asio::ssl::stream<tcp::socket> stream;
    std::vector<std::uint8_t> reply;
    std::array<std::uint8_t, 4096> buffer{};
    std::vector<std::uint8_t> received;
    bool answered = false;
    bool closed = false;
};

struct Link
{
    Link()
    {
        authority = std::make_shared<MemoryAuthority>([this] { return now; });
        server_options.name = "auth-test";
        server_options.role = PeerRole::auth;
        server_options.software = "cm_auth test";
        server_options.timing = fast_timing();
    }

    ~Link()
    {
        if (listener)
            listener->stop();
        for (auto const& raw : raws)
        {
            boost::system::error_code ignored;
            raw->stream.lowest_layer().close(ignored);
        }
        for (auto const& connection : accepted)
            connection->close();
        for (auto const& connection : clients)
            connection->close();
        accepted.clear();
        clients.clear();
        io.run_for(200ms);
    }

    template <class Predicate>
    bool run_until(Predicate predicate, std::chrono::milliseconds limit = 5s)
    {
        auto const end = std::chrono::steady_clock::now() + limit;
        while (!predicate())
        {
            if (std::chrono::steady_clock::now() > end)
                return false;
            if (io.stopped())
                io.restart();
            io.run_one_for(10ms);
        }
        return true;
    }

    void run_for(std::chrono::milliseconds duration)
    {
        auto const end = std::chrono::steady_clock::now() + duration;
        run_until([&] { return std::chrono::steady_clock::now() >= end; }, duration + 1s);
    }

    void listen()
    {
        auto result = Listener::listen(io.get_executor(), server_tls, {asio::ip::make_address("127.0.0.1"), 0},
                                       authority, server_options, [this](std::shared_ptr<Connection> connection) {
                                           on_accept(*connection);
                                           connection->on_close([this](const Error& error) {
                                               server_closed = error;
                                           });
                                           accepted.push_back(std::move(connection));
                                       });
        BOOST_REQUIRE(result.has_value());
        listener = *result;
    }

    ClientOptions client_options(std::string token = {})
    {
        ClientOptions options;
        options.host = "127.0.0.1";
        options.port = listener->local_endpoint().port();
        options.server_key = server_key.fingerprint();
        options.name = "pc2";
        options.enrol_token = std::move(token);
        options.software = "cm_node test";
        options.timing = fast_timing();
        return options;
    }

    // Connects and waits for the outcome.
    cm::expected<std::shared_ptr<Connection>, Error> connect(ClientOptions options, const TlsContext& tls)
    {
        std::optional<cm::expected<std::shared_ptr<Connection>, Error>> outcome;
        Connection::connect(io.get_executor(), tls, std::move(options),
                            [&](cm::expected<std::shared_ptr<Connection>, Error> result) {
                                if (result)
                                {
                                    on_connect(**result);
                                    (*result)->on_close([this](const Error& error) { client_closed = error; });
                                    clients.push_back(*result);
                                }
                                outcome = std::move(result);
                            });
        BOOST_REQUIRE(run_until([&] { return outcome.has_value(); }));
        return std::move(*outcome);
    }

    // Owned here: its handlers must have run before it goes.
    RawClient& raw_client()
    {
        raws.push_back(std::make_unique<RawClient>(io, client_tls));
        return *raws.back();
    }

    bool refused(Refusal reason) const
    {
        auto const all = authority->refusals();
        return std::find(all.begin(), all.end(), reason) != all.end();
    }

    asio::io_context io;
    MemoryAuthority::Clock::time_point now = MemoryAuthority::Clock::now();
    KeyPair server_key = new_key();
    KeyPair client_key = new_key();
    TlsContext server_tls = tls_for(server_key);
    TlsContext client_tls = tls_for(client_key);
    std::shared_ptr<MemoryAuthority> authority;
    ServerOptions server_options;
    std::shared_ptr<Listener> listener;
    std::function<void(Connection&)> on_accept = [](Connection&) {};
    std::function<void(Connection&)> on_connect = [](Connection&) {};
    std::vector<std::shared_ptr<Connection>> accepted;
    std::vector<std::shared_ptr<Connection>> clients;
    std::optional<Error> server_closed;
    std::optional<Error> client_closed;
    std::vector<std::unique_ptr<RawClient>> raws;
};

} // namespace

BOOST_AUTO_TEST_SUITE(tls_link)

BOOST_FIXTURE_TEST_CASE(pinned_keys_are_accepted_and_messages_flow, Link)
{
    authority->pin(client_key.fingerprint(), PeerRole::game, "pc2");
    std::optional<msg::RealmState> status;
    std::optional<msg::SessionClose> command_ack;
    on_accept = [&](Connection& connection) {
        connection.on<msg::RealmRegister>([](msg::RealmRegister hello, Responder<msg::RealmRegister> reply) {
            BOOST_TEST(hello.host == "pc2.lan");
            (void)reply.reply(msg::RealmWelcome{"Azeroth", {7}});
        });
        connection.on<msg::RealmState>([&](msg::RealmState s) { status = s; });
        connection.on<msg::SessionClose>([&](msg::SessionClose ack) { command_ack = ack; });
    };
    on_connect = [](Connection& connection) {
        connection.on<msg::SessionKick>([&connection](msg::SessionKick kick) {
            BOOST_TEST(kick.message == "banned");
            (void)connection.notify(msg::SessionClose{kick.account});
        });
    };
    listen();
    auto const client = connect(client_options(), client_tls);
    BOOST_REQUIRE_MESSAGE(client.has_value(), why(client));
    BOOST_REQUIRE(run_until([&] { return accepted.size() == 1; }));
    auto const& server = accepted.front();
    auto const& link = *client;

    // What the handshake settled, on both sides.
    BOOST_TEST(link->peer().name == "auth-test");
    BOOST_TEST((link->own_role() == PeerRole::game));
    BOOST_TEST((link->peer().role == PeerRole::auth));
    BOOST_TEST((link->peer().key == server_key.fingerprint()));
    BOOST_TEST(link->peer_software() == "cm_auth test");
    BOOST_TEST(server->peer().name == "pc2");
    BOOST_TEST((server->peer().key == client_key.fingerprint()));
    BOOST_TEST(server->peer_software() == "cm_node test");
    BOOST_TEST(link->own_id() == server->peer().id);

    // Client → server request.
    std::optional<cm::expected<msg::RealmWelcome, Error>> welcome;
    msg::RealmRegister hello;
    hello.host = "pc2.lan";
    link->request(hello, [&](cm::expected<msg::RealmWelcome, Error> result) { welcome = std::move(result); });
    BOOST_REQUIRE(run_until([&] { return welcome.has_value(); }));
    BOOST_REQUIRE(welcome->has_value());
    BOOST_TEST((*welcome)->name == "Azeroth");

    // Client → server notification.
    BOOST_TEST(link->notify(msg::RealmState{RealmServerState::ready, "ok"}).has_value());
    BOOST_REQUIRE(run_until([&] { return status.has_value(); }));
    BOOST_TEST((status->state == RealmServerState::ready));

    // Server → client order.
    BOOST_TEST(server->notify(msg::SessionKick{99, KickReason::banned, "banned"}).has_value());
    BOOST_REQUIRE(run_until([&] { return command_ack.has_value(); }));
    BOOST_TEST(command_ack->account == 99u);

    // Goodbye: the server learns why.
    link->goodbye(GoodbyeReason::restart, "update");
    BOOST_REQUIRE(run_until([&] { return server_closed.has_value() && client_closed.has_value(); }));
    BOOST_TEST((server_closed->code == Errc::goodbye));
    BOOST_TEST(server_closed->message == "update");
    BOOST_TEST((server->peer_goodbye() == GoodbyeReason::restart));
    BOOST_TEST((client_closed->code == Errc::closed));
    BOOST_TEST(authority->refusals().empty());
}

BOOST_FIXTURE_TEST_CASE(wrong_server_fingerprint_is_refused, Link)
{
    authority->pin(client_key.fingerprint(), PeerRole::game, "pc2");
    listen();
    auto options = client_options();
    options.server_key = new_key().fingerprint(); // not the server's
    auto const client = connect(options, client_tls);
    BOOST_REQUIRE(!client.has_value());
    BOOST_TEST((client.error().code == Errc::key_mismatch));
    BOOST_TEST(run_until([&] { return refused(Refusal::tls_failed); }));
    BOOST_TEST(accepted.empty());
}

// Not refused for good: the key may not be registered yet. `unavailable` with the server's delay,
// reported to the authority (for the logs, never a ban).
BOOST_FIXTURE_TEST_CASE(unknown_key_without_token_is_told_to_retry, Link)
{
    listen();
    auto const client = connect(client_options(), client_tls);
    BOOST_REQUIRE(!client.has_value());
    BOOST_TEST((client.error().code == Errc::unavailable));
    BOOST_TEST((client.error().retry_after == server_options.unknown_key_retry));
    BOOST_TEST((client.error().retry_after > std::chrono::milliseconds{0}));
    BOOST_TEST(run_until([&] { return refused(Refusal::unknown_key); }));
    BOOST_TEST(accepted.empty());
}

BOOST_FIXTURE_TEST_CASE(enrolment_then_reconnection_with_the_pinned_key, Link)
{
    listen();
    auto const token = authority->invite(PeerRole::game);
    BOOST_REQUIRE(token.has_value());

    auto const first = connect(client_options(*token), client_tls);
    BOOST_REQUIRE_MESSAGE(first.has_value(), why(first));
    auto const pinned = authority->find(client_key.fingerprint());
    BOOST_REQUIRE(pinned.has_value());
    BOOST_TEST(pinned->name == "pc2");
    BOOST_TEST((pinned->role == PeerRole::game));
    BOOST_TEST((*first)->own_id() == pinned->id);
    (*first)->close();
    BOOST_REQUIRE(run_until([&] { return client_closed.has_value(); }));

    // Second time: no token, the key is enough.
    auto const second = connect(client_options(), client_tls);
    BOOST_REQUIRE_MESSAGE(second.has_value(), why(second));
    BOOST_TEST((*second)->own_id() == pinned->id);

    // A pinned key that still presents its (spent) token is simply recognised.
    auto const third = connect(client_options(*token), client_tls);
    BOOST_REQUIRE_MESSAGE(third.has_value(), why(third));
    BOOST_TEST((*third)->own_id() == pinned->id);
    BOOST_TEST(authority->refusals().empty());
}

BOOST_FIXTURE_TEST_CASE(a_reused_token_is_refused, Link)
{
    listen();
    auto const token = authority->invite(PeerRole::game);
    BOOST_REQUIRE(token.has_value());
    auto const first = connect(client_options(*token), client_tls);
    BOOST_REQUIRE(first.has_value());

    auto const other_key = new_key();
    auto const second = connect(client_options(*token), tls_for(other_key));
    BOOST_REQUIRE(!second.has_value());
    BOOST_TEST((second.error().code == Errc::enrol_refused));
    BOOST_TEST(run_until([&] { return refused(Refusal::used_token); }));
    BOOST_TEST(!authority->find(other_key.fingerprint()).has_value());
}

BOOST_FIXTURE_TEST_CASE(an_expired_token_is_refused, Link)
{
    listen();
    auto const token = authority->invite(PeerRole::game, std::chrono::hours{1});
    BOOST_REQUIRE(token.has_value());
    now += std::chrono::minutes{61};
    auto const client = connect(client_options(*token), client_tls);
    BOOST_REQUIRE(!client.has_value());
    BOOST_TEST((client.error().code == Errc::enrol_refused));
    BOOST_TEST(run_until([&] { return refused(Refusal::expired_token); }));
    BOOST_TEST(!authority->find(client_key.fingerprint()).has_value());
}

BOOST_FIXTURE_TEST_CASE(an_unknown_token_is_refused, Link)
{
    listen();
    auto const client = connect(client_options("AAAAAAAAAAAAAAAAAAAAAA"), client_tls);
    BOOST_REQUIRE(!client.has_value());
    BOOST_TEST((client.error().code == Errc::enrol_refused));
    BOOST_TEST(run_until([&] { return refused(Refusal::unknown_token); }));
}

// The roles in Welcome: a client that expects a role (of the server, or its own) checks it.
BOOST_FIXTURE_TEST_CASE(expected_roles_are_checked, Link)
{
    authority->pin(client_key.fingerprint(), PeerRole::game, "pc2");
    listen();
    auto options = client_options();
    options.server_role = PeerRole::auth;
    options.role = PeerRole::game;
    auto const good = connect(options, client_tls);
    BOOST_REQUIRE_MESSAGE(good.has_value(), why(good));

    options.role = PeerRole::auth;
    auto const wrong_role = connect(options, client_tls);
    BOOST_REQUIRE(!wrong_role.has_value());
    BOOST_TEST((wrong_role.error().code == Errc::protocol));
    BOOST_TEST(wrong_role.error().message.find("knows this key as a game server, not a login server") != std::string::npos);

    options.role.reset();
    options.server_role = PeerRole::game;
    auto const wrong_server = connect(options, client_tls);
    BOOST_REQUIRE(!wrong_server.has_value());
    BOOST_TEST(wrong_server.error().message.find("is a login server, not a game server") != std::string::npos);
}

// A frame of the wrong kind never reaches a handler and never closes the link: a request for a notification is
// answered `protocol`; a notification for a request is dropped.
BOOST_FIXTURE_TEST_CASE(frames_of_the_wrong_kind, Link)
{
    authority->pin(client_key.fingerprint(), PeerRole::game, "pc2");
    server_options.timing.heartbeat_interval = 1s; // the raw client sends no heartbeat
    int hellos = 0;
    std::vector<msg::RealmState> statuses;
    on_accept = [&](Connection& connection) {
        connection.on<msg::RealmRegister>([&](msg::RealmRegister, Responder<msg::RealmRegister> reply) {
            ++hellos;
            (void)reply.reply(msg::RealmWelcome{});
        });
        connection.on<msg::RealmState>([&](msg::RealmState status) { statuses.push_back(status); });
    };
    listen();
    std::vector<std::uint8_t> bytes;
    auto append = [&](cm::expected<std::vector<std::uint8_t>, CodecError> frame) {
        BOOST_REQUIRE(frame.has_value());
        bytes.insert(bytes.end(), frame->begin(), frame->end());
    };
    append(make_frame(raw(Opcode::hello), 0, 1, msg::Hello{protocol_version, "raw", 1, "", ""}));
    // Each at its type's priority (the receiver checks it): only the kind is wrong.
    auto const status = raw(msg::RealmState::opcode);
    auto const node_hello = raw(msg::RealmRegister::opcode);
    auto const status_flags = priority_flags(priority_of<msg::RealmState>());
    auto const hello_flags = priority_flags(priority_of<msg::RealmRegister>());
    append(make_frame(status, status_flags, 7, msg::RealmState{}));    // a notification sent as a request
    append(make_frame(node_hello, hello_flags, 0, msg::RealmRegister{}));     // a request sent as a notification
    append(make_frame(raw(Opcode::heartbeat), 0, 8, msg::Heartbeat{}));   // the library's own, as a request
    append(make_frame(node_hello, hello_flags, 9, msg::RealmRegister{}));     // right: answered
    append(make_frame(status, status_flags, 0, msg::RealmState{}));
    auto& client = raw_client();
    client.start(listener->local_endpoint(), bytes);
    auto const answers = [&] { // the server's heartbeats left out
        auto all = client.frames();
        std::erase_if(all, [](const Frame& f) { return f.opcode == raw(Opcode::heartbeat) && !f.is_reply(); });
        return all;
    };
    BOOST_REQUIRE(run_until([&] { return answers().size() >= 4 && statuses.size() == 1; }));
    run_for(50ms);
    auto frames = answers(); // Welcome, then the answers to requests 7, 8 and 9 (P0 first: sorted by id)
    BOOST_REQUIRE(frames.size() == 4u);
    std::sort(frames.begin() + 1, frames.end(),
              [](const Frame& a, const Frame& b) { return a.request_id < b.request_id; });
    BOOST_TEST(frames[1].request_id == 7u);
    BOOST_TEST(frames[1].is_error());
    auto const not_a_request = decode<msg::Error>(frames[1].payload);
    BOOST_REQUIRE(not_a_request.has_value());
    BOOST_TEST((not_a_request->code == Errc::protocol));
    BOOST_TEST(not_a_request->message == "RealmState is a notification, not a request");
    BOOST_TEST(frames[2].request_id == 8u);
    BOOST_TEST(frames[2].is_error());
    BOOST_TEST(frames[2].opcode == raw(Opcode::heartbeat));
    BOOST_TEST(frames[3].request_id == 9u);
    BOOST_TEST(!frames[3].is_error());
    BOOST_TEST(hellos == 1); // only the right one
    BOOST_TEST(statuses.size() == 1u);
    BOOST_TEST(!server_closed.has_value());
    BOOST_TEST(!client.closed);
}

BOOST_FIXTURE_TEST_CASE(request_timeout_and_unknown_request, Link)
{
    authority->pin(client_key.fingerprint(), PeerRole::game, "pc2");
    std::vector<Responder<msg::RealmRegister>> never_answered;
    on_accept = [&](Connection& connection) {
        connection.on<msg::RealmRegister>(
            [&](msg::RealmRegister, Responder<msg::RealmRegister> reply) { never_answered.push_back(reply); });
    };
    listen();
    auto const client = connect(client_options(), client_tls);
    BOOST_REQUIRE(client.has_value());

    std::optional<cm::expected<msg::RealmWelcome, Error>> ack;
    (*client)->request(
        msg::RealmRegister{}, [&](cm::expected<msg::RealmWelcome, Error> result) { ack = std::move(result); }, 100ms);
    BOOST_REQUIRE(run_until([&] { return ack.has_value(); }));
    BOOST_REQUIRE(!ack->has_value());
    BOOST_TEST((ack->error().code == Errc::timeout));
    BOOST_TEST(never_answered.size() == 1u);

    std::optional<cm::expected<msg::CharacterCount, Error>> unknown;
    (*client)->request(msg::CharacterCountGet{1}, [&](cm::expected<msg::CharacterCount, Error> result) { unknown = std::move(result); });
    BOOST_REQUIRE(run_until([&] { return unknown.has_value(); }));
    BOOST_REQUIRE(!unknown->has_value());
    BOOST_TEST((unknown->error().code == Errc::unknown_opcode));

    // The late reply of the first request is ignored, and the link is still fine.
    (void)never_answered.front().reply(msg::RealmWelcome{});
    run_for(50ms);
    BOOST_TEST(!client_closed.has_value());
}

BOOST_FIXTURE_TEST_CASE(heartbeats_keep_an_idle_link_open, Link)
{
    authority->pin(client_key.fingerprint(), PeerRole::game, "pc2");
    listen();
    auto const client = connect(client_options(), client_tls);
    BOOST_REQUIRE(client.has_value());
    run_for(400ms); // 20 heartbeat intervals, 4 times the silence limit
    BOOST_TEST(!client_closed.has_value());
    BOOST_TEST(!server_closed.has_value());
}

BOOST_FIXTURE_TEST_CASE(last_received_follows_the_heartbeats, Link)
{
    authority->pin(client_key.fingerprint(), PeerRole::game, "pc2");
    listen();
    auto const client = connect(client_options(), client_tls);
    BOOST_REQUIRE(client.has_value());
    BOOST_REQUIRE(run_until([&] { return !accepted.empty(); }));
    auto const first = (*client)->last_received();
    BOOST_TEST((first.time_since_epoch().count() != 0));
    run_for(100ms); // 5 heartbeat intervals
    auto const later = (*client)->last_received();
    BOOST_TEST((later > first));
    BOOST_TEST((std::chrono::steady_clock::now() - later < 100ms));
    BOOST_TEST((std::chrono::steady_clock::now() - accepted.front()->last_received() < 100ms));
}

BOOST_FIXTURE_TEST_CASE(a_silent_peer_is_dropped, Link)
{
    server_options.timing.missed_heartbeats = 5;
    authority->pin(client_key.fingerprint(), PeerRole::game, "pc2");
    listen();
    auto hello = make_frame(raw(Opcode::hello), 0, 1, msg::Hello{protocol_version, "silent", 1, "", ""});
    BOOST_REQUIRE(hello.has_value());
    auto& silent = raw_client();
    silent.start(listener->local_endpoint(), *hello); // Hello, then nothing: no heartbeat
    std::optional<std::chrono::steady_clock::time_point> heard;
    BOOST_REQUIRE(run_until([&] {
        if (!heard && !accepted.empty())
            heard = accepted.front()->last_received(); // the Hello: the last bytes it will ever send
        return server_closed.has_value();
    }, 2s));
    BOOST_REQUIRE(heard.has_value());
    BOOST_TEST((accepted.front()->last_received() == *heard));
    BOOST_TEST((server_closed->code == Errc::timeout));
    BOOST_TEST(accepted.size() == 1u);
    BOOST_TEST(!silent.received.empty()); // it got its Welcome
    BOOST_TEST(run_until([&] { return silent.closed; }));
}

BOOST_FIXTURE_TEST_CASE(garbage_before_authentication_is_refused, Link)
{
    listen();
    auto& garbage = raw_client();
    garbage.start(listener->local_endpoint(), std::vector<std::uint8_t>(64, 0xFF));
    BOOST_TEST(run_until([&] { return refused(Refusal::bad_handshake) && garbage.closed; }));
    BOOST_TEST(accepted.empty());
}

BOOST_FIXTURE_TEST_CASE(a_handshake_that_never_comes_times_out, Link)
{
    server_options.timing.handshake_timeout = 100ms;
    listen();
    tcp::socket plain{io}; // TCP only, never starts TLS
    bool connected = false;
    plain.async_connect(listener->local_endpoint(), [&](const boost::system::error_code& error) { connected = !error; });
    BOOST_REQUIRE(run_until([&] { return connected; }));
    BOOST_TEST(run_until([&] { return refused(Refusal::timeout); }));
}

BOOST_FIXTURE_TEST_CASE(a_stopped_listener_accepts_nothing, Link)
{
    authority->pin(client_key.fingerprint(), PeerRole::game, "pc2");
    // Once stopped, the port is free: on a loaded machine another process may listen on it before the client comes
    // (seen once in 20 runs beside other suites), and the client then meets a stranger instead of a closed port. Such
    // an attempt proves nothing: tried again. It passes only on a refused connection.
    for (int attempt = 0; attempt < 5; ++attempt)
    {
        listen();
        auto options = client_options();
        options.timing.handshake_timeout = 4s; // Windows takes 2 s to say that a port is closed
        listener->stop();
        run_for(20ms);
        auto const client = connect(options, client_tls);
        BOOST_REQUIRE(!client.has_value());
        BOOST_TEST(accepted.empty()); // ours let nobody in, whatever the client met
        if (client.error().code == Errc::connect_failed)
            return;
        // Not refused: the port must be someone else's now (ours, stopped, would leave it free).
        boost::system::error_code taken;
        asio::ip::tcp::acceptor probe{io};
        probe.open(asio::ip::tcp::v4(), taken);
        if (!taken)
            probe.bind({asio::ip::make_address("127.0.0.1"), options.port}, taken);
        BOOST_REQUIRE_MESSAGE(taken, "port " << options.port << " is free, yet the client was not refused: "
                                             << client.error().message);
        BOOST_TEST_MESSAGE("port " << options.port << " taken by another process meanwhile: again");
    }
    BOOST_FAIL("the port was taken by another process five times in a row");
}

BOOST_FIXTURE_TEST_CASE(a_port_in_use_is_refused, Link)
{
    listen();
    for (auto const* address : {"127.0.0.1", "0.0.0.0"})
    {
#ifdef __APPLE__ // all the addresses may be taken beside one of them, which keeps its own clients
        if (std::string_view{address} == "0.0.0.0")
            continue;
#endif
        auto const second = Listener::listen(io.get_executor(), server_tls,
                                             {asio::ip::make_address(address), listener->local_endpoint().port()}, authority,
                                             server_options, [](std::shared_ptr<Connection>) {});
        BOOST_TEST(!second.has_value(), address);
    }
}

BOOST_FIXTURE_TEST_CASE(bad_arguments, Link)
{
    auto const no_authority = Listener::listen(io.get_executor(), server_tls, {asio::ip::make_address("127.0.0.1"), 0},
                                               nullptr, server_options, [](std::shared_ptr<Connection>) {});
    BOOST_REQUIRE(!no_authority.has_value());
    BOOST_TEST((no_authority.error().code == Errc::invalid_argument));
    ClientOptions options;
    auto const client = connect(options, client_tls);
    BOOST_REQUIRE(!client.has_value());
    BOOST_TEST((client.error().code == Errc::invalid_argument));
}

// --- An authority that answers later, from another thread, as one that reads a database ---

namespace
{

class LateAuthority final : public MemoryAuthority
{
public:
    ~LateAuthority() override
    {
        for (auto& thread : m_threads)
            thread.join();
    }
    void ask_admit(asio::ip::address const& from, std::function<void(bool)> done) override
    {
        later([this, from, done = std::move(done)] { done(admit(from)); });
    }
    void ask_find(Fingerprint const& key, std::function<void(std::optional<Peer>)> done) override
    {
        later([this, key, done = std::move(done)] { done(find(key)); });
    }
    void ask_enrol(std::string_view token, Fingerprint const& key, std::string_view name,
                   std::function<void(cm::expected<Peer, Refusal>)> done) override
    {
        ++enrolments;
        if (!silent)
            later([this, token = std::string{token}, key, name = std::string{name}, done = std::move(done)] {
                done(enrol(token, key, name));
            });
    }
    bool silent = false; // no answer to an enrolment
    int enrolments = 0;

private:
    void later(std::function<void()> work)
    {
        m_threads.emplace_back([work = std::move(work)] {
            std::this_thread::sleep_for(20ms);
            work();
        });
    }
    std::vector<std::thread> m_threads;
};

struct LateLink : Link
{
    LateLink() { authority = late; }
    ~LateLink() { run_for(80ms); } // the answers on their way
    std::shared_ptr<LateAuthority> late = std::make_shared<LateAuthority>();
};

} // namespace

BOOST_FIXTURE_TEST_CASE(a_late_authority_lets_the_right_ones_in, LateLink)
{
    authority->pin(client_key.fingerprint(), PeerRole::game, "pc2");
    listen();
    BOOST_TEST(connect(client_options(), client_tls).has_value());
    auto const token = authority->invite(PeerRole::game);
    auto const newcomer = new_key();
    BOOST_TEST(connect(client_options(*token), tls_for(newcomer)).has_value());
    BOOST_TEST(late->enrolments == 1);
    BOOST_TEST(authority->find(newcomer.fingerprint()).has_value());
    // Burnt: refused, as said later.
    auto const second = connect(client_options(*token), tls_for(new_key()));
    BOOST_REQUIRE(!second.has_value());
    BOOST_TEST((second.error().code == Errc::enrol_refused));
}

// No answer: the handshake's time runs out, nobody is let in.
BOOST_FIXTURE_TEST_CASE(an_authority_that_does_not_answer, LateLink)
{
    late->silent = true;
    server_options.timing.handshake_timeout = 200ms;
    listen();
    BOOST_TEST(!connect(client_options("AAAAAAAAAAAAAAAAAAAAAA"), client_tls).has_value());
    BOOST_TEST(run_until([&] { return refused(Refusal::timeout); }));
    BOOST_TEST(accepted.empty());
}

BOOST_AUTO_TEST_SUITE_END()
