// SPDX-License-Identifier: MIT
// Keeps a client of the link connected, for ever.
//
// The first attempt goes at once. After a failed attempt or a lost link, the next one waits 250 ms, doubling up to
// 5 s, each delay drawn within ±25 % (jitter: 50 processes cut together do not come back in the same millisecond),
// and never less than the delay a server asked for (Error::retry_after, with `unavailable`: progressive admission).
// After each successful connection, on_connected runs on the new connection's strand, before any frame of the peer
// is delivered: register the message handlers there, then resynchronise in full (send the client's whole state: the
// peer assumes nothing survived the cut). Goodbye{revoked} stops the reconnector for good (on_revoked). The enrolment
// token of the first connection is used until a connection succeeds, never after. A server that may move (a
// supervisor whose port was taken) is followed by Options::refresh, asked before every attempt where to go.
//
//     auto link = Reconnector::create(io.get_executor(), tls, {.client = {.host = "pc1", .server_key = fp}});
//     link->on_connected([](const std::shared_ptr<Connection>& connection) {
//         connection->on<msg::Kick>(...);
//         connection->request(msg::RelayHello{...everything...}, ...);
//     });
//     link->start();
//
// Do not set on_close on the connections it makes: use on_disconnected. Thread safe: every function may be called
// from any thread; set the handlers before start().
#pragma once

#include <cm/link/Connection.h>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>

namespace cm::link
{

class Reconnector : public std::enable_shared_from_this<Reconnector>
{
public:
    struct Options
    {
        ClientOptions client;
        std::chrono::milliseconds first_delay{250};
        std::chrono::milliseconds max_delay{5'000};
        double jitter = 0.25;              // each delay is drawn in [1 - jitter, 1 + jitter] times its base
        std::optional<std::uint64_t> seed; // a fixed seed for the jitter (tests); random otherwise
        // Before every attempt, on the reconnector's strand: may change where it goes (host, port), e.g. read the
        // port a supervisor moved to. Must not block long: it holds the strand.
        std::function<void(ClientOptions&)> refresh{}; // NOLINT(readability-redundant-member-init): GCC wants it
    };

    using ConnectedHandler = std::function<void(const std::shared_ptr<Connection>&)>;
    using DisconnectedHandler = std::function<void(const Error&)>;
    using FailedHandler = std::function<void(const Error&, std::chrono::milliseconds next_attempt)>;
    using RevokedHandler = std::function<void(const Error&)>;

    [[nodiscard]] static std::shared_ptr<Reconnector> create(const boost::asio::any_io_executor& executor,
                                                             TlsContext tls, Options options);

    Reconnector(const Reconnector&) = delete;
    Reconnector& operator=(const Reconnector&) = delete;

    // ---- Handlers: before start(). ----

    // After each successful connection, on its strand: register handlers, then resynchronise in full.
    void on_connected(ConnectedHandler handler) { m_on_connected = std::move(handler); }
    // An open link closed; a new attempt follows (unless stopped or revoked).
    void on_disconnected(DisconnectedHandler handler) { m_on_disconnected = std::move(handler); }
    // An attempt failed; the next one comes after `next_attempt`.
    void on_failed(FailedHandler handler) { m_on_failed = std::move(handler); }
    // The server revoked our key (Goodbye{revoked}): stopped for good.
    void on_revoked(RevokedHandler handler) { m_on_revoked = std::move(handler); }

    // ---- From any thread. ----

    void start();
    // Ends for good: Goodbye(reason) on the open link, no more attempts. `grace` (0: none): the link still closing
    // then is cut (Connection::abort_after), a stop's own bound.
    void stop(GoodbyeReason reason = GoodbyeReason::shutdown, std::string message = {},
              std::chrono::milliseconds grace = {});

    // The open link, or null.
    [[nodiscard]] std::shared_ptr<Connection> connection() const;
    // The open link's counters (zero without one), plus the reconnections.
    [[nodiscard]] LinkStats stats() const;
    [[nodiscard]] std::uint64_t connections() const noexcept { return m_connections.load(); }
    [[nodiscard]] bool stopped() const noexcept { return m_stopped.load(); }

    // The delay before attempt number `attempt` (0 = the first after a success or a cut), jitter included, and at
    // least `retry_after`. Draws from the reconnector's generator.
    [[nodiscard]] std::chrono::milliseconds delay(std::uint32_t attempt, std::chrono::milliseconds retry_after = {});

private:
    Reconnector(const boost::asio::any_io_executor& executor, TlsContext tls, Options options);

    void attempt();
    void on_result(cm::expected<std::shared_ptr<Connection>, Error> result);
    void on_closed(const Connection* connection, const Error& error, bool revoked);
    void schedule(std::chrono::milliseconds retry_after);

    boost::asio::strand<boost::asio::any_io_executor> m_strand;
    boost::asio::steady_timer m_timer;
    TlsContext m_tls;
    Options m_options; // the token is dropped after the first success
    std::mt19937_64 m_random;
    std::mutex m_random_mutex;

    ConnectedHandler m_on_connected;
    DisconnectedHandler m_on_disconnected;
    FailedHandler m_on_failed;
    RevokedHandler m_on_revoked;

    mutable std::mutex m_mutex; // m_link
    std::shared_ptr<Connection> m_link;
    std::uint32_t m_attempt = 0; // on the strand
    bool m_connecting = false;   // on the strand
    std::atomic<bool> m_started{false};
    std::atomic<bool> m_stopped{false};
    std::atomic<std::uint64_t> m_connections{0};
};

} // namespace cm::link
