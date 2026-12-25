// SPDX-License-Identifier: MIT
// A link connection over TLS 1.3, and the listener that accepts them.
//
//   client:  Connection::connect(executor, tls, options, handler)
//            → TCP, TLS (the server's key must be the pinned one), Hello (with the token on a first contact) /
//              Welcome → handler(connection)
//   server:  Listener::listen(executor, tls, endpoint, authority, options, handler)
//            → per client: TLS, then Hello: another protocol version → refused (both versions named); too many
//              Hellos at once → `unavailable` with a delay (progressive admission, ServerOptions::admission); key
//              known → Welcome; key unknown → a valid token in Hello enrols it, then Welcome; no token →
//              `unavailable` with a delay (ServerOptions::unknown_key_retry: the key may not be registered yet);
//              anything else → refused → handler(connection)
//   both:    Reconnector (Reconnector.h) keeps a client connected for ever, with jitter.
//
// Both handlers run on the connection's strand, before any other frame is delivered: register the message handlers
// there (on<T>, on_close, on_writable, on_drain). After that, notify / request / goodbye / close / stats may be
// called from any thread; they never run inline. Every user callback runs on the connection's strand.
//
// Once open, both sides send a Heartbeat every interval (the server's, given in Welcome), with the echo of the
// peer's: each side measures the round trip and the clock offset (stats()). A peer silent for `missed_heartbeats`
// intervals is dropped (Errc::timeout). Requests time out on their own (default 5 s). Errors never throw: they come
// back as cm::expected or through on_close.
//
// Sending. Every message travels at the priority of its class (Message.h): four send
// queues, P0 first, FIFO within a priority. A message above 64 KiB goes in chunks; a P0 message waits behind at most
// one chunk. Queued frames are concatenated into TLS writes of up to 64 KiB.
//
// Backpressure without loss. What an application may have waiting is bounded per priority (SendLimits). When the
// queue of a message's priority is full:
//   - notify() and request() refuse it with Errc::would_block: nothing was queued. The sender keeps it, and sends it
//     again once on_writable(priority) has been called (a durable write is never dropped silently);
//   - except a message of class `stream`: it is dropped, counted (stats().priorities[p].dropped), and notify()
//     returns would_block all the same (the sender may ignore it: streams are never replayed).
// Replies (Responder) and the library's own frames are never refused: they are bounded by the peer's requests. If
// everything waiting exceeds `max_backlog` all the same, the peer does not read: the link is dropped (Errc::backlog).
// A receiver always reads its socket: it slows a sender with its replies and `unavailable`, never by not reading.
//
// A frame of the wrong kind never reaches a handler: a request for an opcode handled as a notification gets an error
// reply (Errc::protocol); a notification for an opcode handled as a request is dropped, like an unknown
// notification. Neither closes the link.
//
// Priorities are checked on receipt: a handled message, a reply and the library's own
// frames must travel at the priority their type fixes (a reply: its request's). A request at the wrong priority gets
// an error reply (Errc::protocol), the link stays; a notification at the wrong priority closes the link with
// Error{protocol} (dropping it could hide a lost durable write); a reply at the wrong priority completes its request
// with Errc::protocol.
//
//     auto tls = make_tls_context(key);
//     Connection::connect(io.get_executor(), *tls, {.host = "pc1", .server_key = fp, .name = "pc2"},
//         [](cm::expected<std::shared_ptr<Connection>, Error> result) {
//             if (!result) return log(result.error().message);
//             auto link = *result;
//             link->on<msg::ProcessStop>([](msg::ProcessStop stop) { ... });
//             link->request(msg::NodeHello{...}, [](cm::expected<msg::NodeWelcome, Error> welcome) { ... });
//         });
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/link/Authority.h>
#include <cm/link/Codec.h>
#include <cm/link/Error.h>
#include <cm/link/Frame.h>
#include <cm/link/Keys.h>
#include <cm/link/Message.h>
#include <cm/link/Messages.h>
#include <cm/link/Tls.h>
#include <cm/link/Version.h>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/asio/steady_timer.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cm::link
{

struct Timing
{
    std::chrono::milliseconds handshake_timeout{10'000}; // connection, TLS and Hello / Welcome
    std::chrono::milliseconds heartbeat_interval{1'000}; // server side: announced in Welcome, used by both
    std::uint32_t missed_heartbeats = 5;                 // silence of this many intervals drops the link
    std::chrono::milliseconds request_timeout{5'000};    // default of request()
    std::chrono::milliseconds linger{1'000};             // after a final message, wait this long for the peer to close
};

// What an application may have waiting to be sent, per priority (bytes, frame headers included). A message larger
// than its queue's bound is accepted when that queue is empty.
struct SendLimits
{
    std::array<std::size_t, priority_count> queue_bytes{
        1u << 20,  // P0: control and commands are small
        16u << 20, // P1: 256 durable writes in flight of up to 64 KiB each
        8u << 20,  // P2
        32u << 20, // P3: volume
    };
};

// Progressive admission, server side: Hellos admitted at once (`burst`), then `per_second`. Beyond, a Hello gets
// `unavailable` with a delay that gives each refused client its own later slot (at most `max_delay`), so that a crowd
// coming back together is spread out. `per_second` 0: no limit.
struct Admission
{
    std::uint32_t burst = 64;
    std::uint32_t per_second = 64;
    std::chrono::milliseconds max_delay{10'000};
};

struct ClientOptions
{
    std::string host;
    std::uint16_t port = default_port;
    Fingerprint server_key;  // pinned: the TLS handshake fails on any other key
    std::string name;        // our name, recorded by the server on enrolment
    std::string enrol_token; // first connection only (from the invitation); empty once our key is pinned
    std::string software;    // sent in Hello, e.g. "cm_node 0.1.0 (a1b2c3d)": named in a version mismatch
    // When set, Welcome must say so: the server's role, and the role it knows us as (an invitation of the wrong
    // kind enrols the key under another role).
    std::optional<PeerRole> server_role;
    std::optional<PeerRole> role;
    VersionRange versions;
    Timing timing;
    SendLimits send;
    std::size_t max_backlog = 128u << 20;          // everything waiting to be sent, before the link is dropped
    std::size_t max_message = max_message_size;    // the largest message accepted from the peer, reassembled
};

struct ServerOptions
{
    std::string name; // sent in Welcome
    PeerRole role = PeerRole::auth;
    std::string software; // sent in Welcome
    VersionRange versions;
    Timing timing;
    std::size_t max_unauthenticated_payload = 4096; // frame limit before Welcome (and no chunks)
    std::size_t max_backlog = 128u << 20;           // everything waiting to be sent, before the link is dropped
    SendLimits send;
    std::size_t max_message = max_message_size; // the largest message accepted from a client, reassembled
    Admission admission;
    // An unknown key without a token gets `unavailable` with this delay (it may come before the peer registry).
    std::chrono::milliseconds unknown_key_retry{1'000};
};

// The counters of one priority of a link.
struct PriorityStats
{
    std::uint64_t messages_out = 0; // whole messages written
    std::uint64_t frames_out = 0;
    std::uint64_t bytes_out = 0; // frame bytes, headers included
    std::uint64_t messages_in = 0;
    std::uint64_t frames_in = 0;
    std::uint64_t bytes_in = 0;
    std::uint64_t queued_messages = 0; // waiting to be sent, now
    std::uint64_t queued_bytes = 0;
    std::uint64_t refused = 0; // sends refused because the queue was full (would_block)
    std::uint64_t dropped = 0; // streams dropped because the queue was full
};

// The counters of a link, a snapshot: Connection::stats(), Reconnector::stats().
struct LinkStats
{
    std::array<PriorityStats, priority_count> priorities{};
    std::uint64_t reconnections = 0; // successful connections after the first (Reconnector only)
    // From the heartbeats' echoes: nothing before the first echo.
    std::optional<std::chrono::microseconds> rtt;          // the last round trip
    std::optional<std::chrono::microseconds> smoothed_rtt; // its moving average (1/8, as TCP)
    std::optional<std::chrono::microseconds> clock_offset; // the peer's clock minus ours, averaged likewise

    // An offset above `limit` (1 s by default) is an alarm.
    [[nodiscard]] bool clock_alarm(std::chrono::microseconds limit = std::chrono::seconds{1}) const noexcept
    {
        return clock_offset && (*clock_offset > limit || *clock_offset < -limit);
    }
};

class Connection;

// Answers one request; may be kept and used later, from any thread. If the connection is gone, nothing is sent.
template <Request T>
class Responder
{
public:
    Responder(std::weak_ptr<Connection> connection, std::uint32_t request_id) noexcept
        : m_connection(std::move(connection)), m_request_id(request_id)
    {
    }

    // Fails only if the reply cannot be encoded (a field above its limit, a text that is not UTF-8): the requester
    // then gets an error reply (Errc::internal) at once instead of waiting for its timeout. A reply travels at its
    // request's priority and is never refused for a full queue.
    cm::expected<void, Error> reply(const typename T::Reply& message) const;
    // An error reply. `retry_after`: with Errc::unavailable, when the requester should try again.
    void fail(Errc code, std::string message = {}, std::chrono::milliseconds retry_after = {}) const;
    [[nodiscard]] std::uint32_t request_id() const noexcept { return m_request_id; }

private:
    std::weak_ptr<Connection> m_connection;
    std::uint32_t m_request_id = 0;
};

// Progressive admission, shared by the connections of one Listener. Thread safe; the clock is injectable.
class AdmissionGate
{
public:
    using Clock = std::chrono::steady_clock;

    explicit AdmissionGate(Admission settings, std::function<Clock::time_point()> now = &Clock::now);

    // Nothing: admitted. Otherwise refused: come back after this delay.
    [[nodiscard]] std::optional<std::chrono::milliseconds> admit();

private:
    std::mutex m_mutex;
    Admission m_settings;
    std::function<Clock::time_point()> m_now;
    double m_tokens = 0;
    Clock::time_point m_last;
    Clock::time_point m_next_slot;
};

class Connection : public std::enable_shared_from_this<Connection>
{
public:
    template <Request T>
    using ReplyHandler = std::function<void(cm::expected<typename T::Reply, Error>)>;
    using ConnectHandler = std::function<void(cm::expected<std::shared_ptr<Connection>, Error>)>;
    using AcceptHandler = std::function<void(std::shared_ptr<Connection>)>;
    using CloseHandler = std::function<void(const Error&)>;
    using WritableHandler = std::function<void(Priority)>;
    using DrainHandler = std::function<void(const std::string& message)>;

    // Connects, authenticates and checks the protocol version. The handler is called once, on the connection's
    // strand.
    static void connect(const boost::asio::any_io_executor& executor, const TlsContext& tls, ClientOptions options,
                        ConnectHandler handler);

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    ~Connection();

    // ---- Handlers: from the connect / accept handler only. ----

    template <Notification T>
    void on(std::function<void(T)> handler);
    template <Request T>
    void on(std::function<void(T, Responder<T>)> handler);
    // Called once when an open connection closes, whatever the reason (Errc::closed after close()).
    void on_close(CloseHandler handler) { m_on_close = std::move(handler); }
    // Called when a queue that refused a message (would_block) has room again: at most half full.
    void on_writable(WritableHandler handler) { m_on_writable = std::move(handler); }
    // Called when the peer announces a drain (Goodbye{drain}): send nothing new, empty the outbox, wait for the acks;
    // the link stays open.
    void on_drain(DrainHandler handler) { m_on_drain = std::move(handler); }

    // ---- Sending: from any thread. ----

    // Errc::invalid_argument: the message cannot be encoded. Errc::would_block: its queue is full (see above).
    // Errc::closed: the connection is not open.
    template <Notification T>
    cm::expected<void, Error> notify(const T& message);
    // The handler gets the reply, the peer's error, Errc::timeout, Errc::closed, or Errc::would_block (nothing sent).
    // Kept by the connection until then: it holds the connection by a weak_ptr only (else, a cycle). 0: the default.
    template <Request T>
    void request(const T& message, ReplyHandler<T> handler, std::chrono::milliseconds timeout = {});
    // Sends Goodbye after everything already queued, flushes, then closes. GoodbyeReason::drain is the exception: it
    // goes out at once and the link stays open. The flush goes on as long as the peer takes it: each batch written
    // (64 KiB at most) gives it another heartbeat_interval × missed_heartbeats (5 s by default); once everything is
    // out, the peer has `linger` to close. Nothing here bounds the whole: a process that has a grace of its own calls
    // abort() when it passes.
    void goodbye(GoodbyeReason reason, std::string message = {});
    // Flushes what is queued, then closes (as goodbye()).
    void close();
    // Closes at once: what is queued is dropped, the handlers get Errc::closed. Also on a connection that is closing
    // (a goodbye() or a close() still flushing towards a peer that does not read).
    void abort();
    // abort() in `delay`, unless the connection ended before: a stop's grace, given with its goodbye(). Holds nothing
    // once the connection ends (an io_context that runs until its links end is not kept waiting).
    void abort_after(std::chrono::milliseconds delay);

    // ---- What the handshake settled (fixed once open). ----

    // Server side: the client as the Authority knows it. Client side: the server (role and name from Welcome).
    [[nodiscard]] const Peer& peer() const noexcept { return m_peer; }
    [[nodiscard]] const std::string& peer_software() const noexcept { return m_peer_software; }
    // The protocol version of this link: the highest both sides speak.
    [[nodiscard]] std::uint16_t version() const noexcept { return m_version; }
    // Client side: the id and the role the server knows us by (Welcome).
    [[nodiscard]] std::uint64_t own_id() const noexcept { return m_own_id; }
    [[nodiscard]] PeerRole own_role() const noexcept { return m_own_role; }
    [[nodiscard]] const boost::asio::ip::tcp::endpoint& remote_endpoint() const noexcept { return m_remote; }
    [[nodiscard]] boost::asio::any_io_executor get_executor() noexcept { return m_stream.get_executor(); }
    // Why the peer left, when it said Goodbye (read it in on_close: `revoked` means do not reconnect).
    [[nodiscard]] std::optional<GoodbyeReason> peer_goodbye() const noexcept { return m_goodbye; }

    // ---- Liveness and counters: from any thread. ----

    // When bytes last came from the peer (any frame, heartbeats included). Lets a watcher act on a silent peer (send
    // it a stop order, say) before the link itself drops it after `missed_heartbeats` intervals.
    [[nodiscard]] std::chrono::steady_clock::time_point last_received() const noexcept
    {
        return m_last_received.load();
    }
    // True once the peer announced a drain.
    [[nodiscard]] bool peer_draining() const noexcept { return m_peer_draining.load(); }
    // True once we announced a drain (goodbye(GoodbyeReason::drain)): handlers may refuse new work with `unavailable`.
    [[nodiscard]] bool draining() const noexcept { return m_draining.load(); }
    [[nodiscard]] bool is_open() const noexcept { return m_open.load(); }
    [[nodiscard]] LinkStats stats() const;

private:
    friend class Listener;
    template <Request T>
    friend class Responder;
    friend struct ConnectionTesting;

    enum class Side : std::uint8_t
    {
        client,
        server,
    };

    enum class State : std::uint8_t
    {
        starting,  // resolving, connecting, TLS
        handshake, // Hello / Welcome
        open,
        closing, // flushing the last frames, then waiting for the peer to close
        closed,
    };

    using Stream = boost::asio::ssl::stream<boost::asio::ip::tcp::socket>;
    using Clock = std::chrono::steady_clock;
    using PendingHandler = std::function<void(cm::expected<Frame, Error>)>;
    using FrameHandler = std::function<Errc(Frame&)>;

    struct Handler
    {
        bool request = false; // registered for a request (true) or a notification
        Priority priority = Priority::p0; // the priority its type fixes: a frame at another one is refused
        FrameHandler run;
    };

    struct Pending
    {
        std::uint16_t opcode = 0;
        Clock::time_point deadline;
        PendingHandler handler;
        Priority priority = Priority::p0; // the request's: its reply must travel at it
    };

    // A message waiting in its priority's queue.
    struct Outgoing
    {
        std::vector<std::uint8_t> payload;
        std::uint16_t opcode = 0;
        std::uint16_t flags = 0; // reply, error and the priority; `more` is added per chunk
        std::uint32_t request_id = 0;
        std::size_t offset = 0;   // payload bytes already framed
        std::size_t reserved = 0; // bytes still counted in its queue
        bool started = false;     // its first frame was taken
        bool heartbeat = false;   // the payload is made when it is sent (send time, echo)
    };

    // The counters of one priority; written on the strand (or, for the queue, by the senders), read from anywhere.
    struct Lane
    {
        std::atomic<std::size_t> queued_bytes{0};
        std::atomic<std::uint64_t> queued_messages{0};
        std::atomic<std::uint64_t> messages_out{0};
        std::atomic<std::uint64_t> frames_out{0};
        std::atomic<std::uint64_t> bytes_out{0};
        std::atomic<std::uint64_t> messages_in{0};
        std::atomic<std::uint64_t> frames_in{0};
        std::atomic<std::uint64_t> bytes_in{0};
        std::atomic<std::uint64_t> refused{0};
        std::atomic<std::uint64_t> dropped{0};
        std::atomic<bool> blocked{false}; // a send was refused: on_writable is owed
    };

    // One heartbeat sent: its send time as announced, and when, on our monotonic clock.
    struct SentHeartbeat
    {
        std::uint64_t send_time = 0;
        Clock::time_point at;
    };

    struct Limits
    {
        SendLimits send;
        std::size_t max_backlog = 0;
        std::size_t max_message = max_message_size;
    };

    Connection(Side side, boost::asio::ip::tcp::socket socket, TlsContext tls, std::string software, Timing timing,
               Limits limits);

    // Client.
    void start_client(ClientOptions options, ConnectHandler handler);
    void on_resolved(const boost::system::error_code& error, const boost::asio::ip::tcp::resolver::results_type& results);
    void on_connected(const boost::system::error_code& error, const boost::asio::ip::tcp::endpoint& endpoint);
    void on_client_tls(const boost::system::error_code& error);
    void send_hello();
    void on_welcome(cm::expected<Frame, Error> result);

    // Server.
    void start_server(std::shared_ptr<Authority> authority, std::shared_ptr<AdmissionGate> admission,
                      ServerOptions options, AcceptHandler handler);
    void on_server_tls(const boost::system::error_code& error);
    void on_key(const Fingerprint& key, std::optional<Peer> known);
    void server_handshake(Frame& frame);
    void on_enrolled(const Frame& hello, cm::expected<Peer, Refusal> peer);
    void accept(const Frame& hello);
    void report(Refusal reason, std::string_view detail = {});
    void refuse(Refusal reason, const Frame& frame, Errc code, std::string message,
                std::chrono::milliseconds retry_after = {});

    // Both: receiving.
    void arm_handshake_deadline();
    void start_reading();
    void on_read(const boost::system::error_code& error, std::size_t size);
    void handle(Frame& frame);
    void dispatch(Frame& frame);
    void on_heartbeat(const Frame& frame);
    void complete(Frame& frame);
    void open();
    void tick();
    void on_tick();
    void post(std::function<void()> work);
    [[nodiscard]] Error not_supported(std::string_view message) const;

    // Both: sending. From any thread: an application's message, reserved in its queue (or refused) before it is
    // posted to the strand. On the strand: the library's own frames and replies, never refused.
    cm::expected<void, Error> send_notification(std::uint16_t opcode, Priority priority, bool stream,
                                                std::vector<std::uint8_t> payload);
    void send_request_any(std::uint16_t opcode, Priority priority, std::vector<std::uint8_t> payload,
                          std::chrono::milliseconds timeout, PendingHandler handler);
    void send_reply_any(std::uint16_t opcode, Priority priority, std::uint32_t request_id,
                        std::vector<std::uint8_t> payload);
    [[nodiscard]] bool reserve(Priority priority, std::size_t bytes, bool limited);
    void release(Priority priority, Outgoing& message, std::size_t bytes);
    void send_request(std::uint16_t opcode, Priority priority, std::vector<std::uint8_t> payload,
                      std::chrono::milliseconds timeout, PendingHandler handler, std::size_t reserved);
    template <Payload T>
    void send_reply(const Frame& request, const T& payload);
    void send_error_reply(std::uint32_t request_id, std::uint16_t opcode, Priority priority, Errc code,
                          std::string message, std::chrono::milliseconds retry_after = {});
    void send_error(Errc code, std::string message);
    void queue_own(Priority priority, std::uint16_t opcode, std::uint16_t flags, std::uint32_t request_id,
                   std::vector<std::uint8_t> payload);
    void queue(Priority priority, Outgoing message);
    void queue_heartbeat();
    void make_heartbeat(Outgoing& message);
    void pump();
    void check_writable();
    void on_written(const boost::system::error_code& error);
    void close_gracefully(Error reason);
    void arm_closing_deadline(std::chrono::milliseconds after);
    void abort_now();
    void half_close();
    void finish(Error reason);

    Side m_side;
    TlsContext m_tls;
    Stream m_stream;
    boost::asio::ip::tcp::resolver m_resolver;
    boost::asio::steady_timer m_deadline; // handshake; while closing, the flush's progress, then linger
    boost::asio::steady_timer m_ticker;   // heartbeats and request timeouts
    boost::asio::steady_timer m_abort_at; // abort_after()
    std::string m_software;
    Timing m_timing;
    Limits const m_limits; // fixed at construction: read by the senders from any thread
    State m_state = State::starting;
    bool m_opened = false;
    std::atomic<bool> m_open{false}; // m_state == open, for the senders

    FrameDecoder m_decoder;
    MessageAssembler m_assembler;
    std::array<std::uint8_t, 16 * 1024> m_read_buffer{};

    std::array<std::deque<Outgoing>, priority_count> m_queues;
    std::array<Lane, priority_count> m_lanes;
    std::vector<std::uint8_t> m_batch; // being written
    std::optional<std::vector<std::uint8_t>> m_final; // a Goodbye that closes: after everything queued
    bool m_writing = false;
    bool m_half_closed = false;
    bool m_heartbeat_queued = false;

    std::unordered_map<std::uint32_t, Pending> m_pending;
    std::uint32_t m_next_request_id = 1;
    std::unordered_map<std::uint16_t, Handler> m_handlers;
    CloseHandler m_on_close;
    WritableHandler m_on_writable;
    DrainHandler m_on_drain;
    Error m_close_reason;
    std::atomic<Clock::time_point> m_last_received{}; // written on the strand, read from anywhere
    Clock::time_point m_last_heartbeat;

    // Heartbeats: what to echo, what we sent, what we measured.
    std::uint64_t m_peer_send_time = 0; // the last send_time the peer announced
    Clock::time_point m_peer_heartbeat_at;
    std::array<SentHeartbeat, 8> m_sent_heartbeats{};
    std::size_t m_next_sent_heartbeat = 0;
    std::atomic<std::int64_t> m_rtt_us{-1};
    std::atomic<std::int64_t> m_smoothed_rtt_us{-1};
    std::atomic<std::int64_t> m_clock_offset_us{0};
    std::atomic<bool> m_has_clock_offset{false};
    std::atomic<bool> m_peer_draining{false};
    std::atomic<bool> m_draining{false};

    // Test hooks (Testing.h).
    std::function<bool(std::uint16_t opcode)> m_send_filter;
    std::function<bool(std::uint16_t opcode)> m_duplicate_filter;
    std::chrono::microseconds m_clock_skew{0};

    Peer m_peer;
    std::string m_peer_software;
    std::uint16_t m_version = protocol_version;
    std::uint64_t m_own_id = 0;
    PeerRole m_own_role = PeerRole::game;
    boost::asio::ip::tcp::endpoint m_remote;
    std::optional<GoodbyeReason> m_goodbye;

    // Client.
    ClientOptions m_client;
    ConnectHandler m_connect_handler;
    bool m_key_mismatch = false;

    // Server.
    std::shared_ptr<Authority> m_authority;
    std::shared_ptr<AdmissionGate> m_admission;
    ServerOptions m_server;
    AcceptHandler m_accept_handler;
    bool m_authenticated = false;
    bool m_enrolling = false; // Hello received, the Authority looks at its token
    bool m_refused = false;
};

// Accepts link connections on one endpoint.
class Listener : public std::enable_shared_from_this<Listener>
{
public:
    using AcceptHandler = Connection::AcceptHandler;

    // The handler gets each connection once it is authenticated and open; refused ones never reach it.
    [[nodiscard]] static cm::expected<std::shared_ptr<Listener>, Error> listen(
        const boost::asio::any_io_executor& executor, const TlsContext& tls,
        const boost::asio::ip::tcp::endpoint& endpoint, std::shared_ptr<Authority> authority, ServerOptions options,
        AcceptHandler handler);

    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;

    [[nodiscard]] const boost::asio::ip::tcp::endpoint& local_endpoint() const noexcept { return m_endpoint; }
    // Stops accepting. Connections already accepted are left alone.
    void stop();

private:
    Listener(const boost::asio::any_io_executor& executor, TlsContext tls, std::shared_ptr<Authority> authority,
             ServerOptions options, AcceptHandler handler);

    void accept_next();
    void on_accepted(boost::asio::ip::tcp::socket socket);
    void on_admitted(boost::asio::ip::tcp::socket socket, bool admitted);

    boost::asio::any_io_executor m_executor;
    boost::asio::ip::tcp::acceptor m_acceptor;
    boost::asio::steady_timer m_retry; // after an accept error (e.g. out of file descriptors)
    boost::asio::ip::tcp::endpoint m_endpoint;
    TlsContext m_tls;
    std::shared_ptr<Authority> m_authority;
    std::shared_ptr<AdmissionGate> m_admission;
    ServerOptions m_options;
    AcceptHandler m_handler;
};

// ---- Templates ----

template <Notification T>
void Connection::on(std::function<void(T)> handler)
{
    if (since_of<T>() > m_version)
        return; // the peer does not know it
    auto run = [version = m_version, handler = std::move(handler)](Frame& frame) -> Errc {
        auto message = decode<T>(frame.payload, version);
        if (!message)
            return Errc::malformed;
        handler(std::move(*message));
        return Errc::none;
    };
    m_handlers[raw(T::opcode)] = Handler{false, priority_of<T>(), std::move(run)};
}

template <Request T>
void Connection::on(std::function<void(T, Responder<T>)> handler)
{
    if (since_of<T>() > m_version)
        return;
    auto run = [this, handler = std::move(handler)](Frame& frame) -> Errc {
        auto message = decode<T>(frame.payload, m_version);
        if (!message)
            return Errc::malformed;
        handler(std::move(*message), Responder<T>{weak_from_this(), frame.request_id});
        return Errc::none;
    };
    m_handlers[raw(T::opcode)] = Handler{true, priority_of<T>(), std::move(run)};
}

template <Notification T>
cm::expected<void, Error> Connection::notify(const T& message)
{
    if (since_of<T>() > m_version)
        return cm::unexpected(not_supported(message_name<T>()));
    auto payload = encode(message, m_version);
    if (!payload)
        return cm::unexpected(Error{Errc::invalid_argument, std::string{to_string(payload.error())}});
    return send_notification(raw(T::opcode), priority_of<T>(), T::message_class == MessageClass::stream,
                             std::move(*payload));
}

template <Request T>
void Connection::request(const T& message, ReplyHandler<T> handler, std::chrono::milliseconds timeout)
{
    auto typed = [version = m_version, handler = std::move(handler)](cm::expected<Frame, Error> result) {
        if (!result)
            return handler(cm::unexpected(std::move(result).error()));
        if (result->is_error())
        {
            auto error = decode<msg::Error>(result->payload);
            if (!error)
                return handler(cm::unexpected(Error{Errc::malformed, "undecodable error reply"}));
            return handler(cm::unexpected(Error{error->code, std::move(error->message),
                                                std::chrono::milliseconds{error->retry_after_ms}}));
        }
        auto reply = decode<typename T::Reply>(result->payload, version);
        if (!reply)
            return handler(cm::unexpected(Error{Errc::malformed, std::string{to_string(reply.error())}}));
        handler(std::move(*reply));
    };
    if (since_of<T>() > m_version)
        return post([typed = std::move(typed), error = not_supported(message_name<T>())]() mutable {
            typed(cm::unexpected(std::move(error)));
        });
    auto payload = encode(message, m_version);
    if (!payload)
    {
        auto error = Error{Errc::invalid_argument, std::string{to_string(payload.error())}};
        return post([typed = std::move(typed), error = std::move(error)]() mutable {
            typed(cm::unexpected(std::move(error)));
        });
    }
    send_request_any(raw(T::opcode), priority_of<T>(), std::move(*payload), timeout, std::move(typed));
}

template <Request T>
cm::expected<void, Error> Responder<T>::reply(const typename T::Reply& message) const
{
    auto const connection = m_connection.lock();
    if (!connection)
        return {};
    auto payload = encode(message, connection->version());
    if (!payload)
    {
        auto why = std::string{to_string(payload.error())};
        fail(Errc::internal, "the reply cannot be encoded: " + why);
        return cm::unexpected(Error{Errc::invalid_argument, std::move(why)});
    }
    connection->send_reply_any(raw(T::opcode), priority_of<T>(), m_request_id, std::move(*payload));
    return {};
}

template <Request T>
void Responder<T>::fail(Errc code, std::string message, std::chrono::milliseconds retry_after) const
{
    if (auto connection = m_connection.lock())
    {
        auto const id = m_request_id;
        connection->post([connection, id, code, message = std::move(message), retry_after]() mutable {
            connection->send_error_reply(id, raw(T::opcode), priority_of<T>(), code, std::move(message),
                                         retry_after);
        });
    }
}

} // namespace cm::link
