// SPDX-License-Identifier: MIT
// A connection to someone, over TCP or a local socket: bytes in, bytes out, with coroutines. What they mean is for the program.
//
//     asio::awaitable<void> serve(std::shared_ptr<net::Connection> client)
//     {
//         client->expires_after(30s);                       // it has 30 s to say something
//         while (auto const header = co_await client->read(4))
//         {
//             auto const body = co_await client->read(size_of(*header));
//             if (!body)
//                 break;                                    // body.error() says why
//             client->send(answer(*body));                  // never waits
//             client->expires_after(120s);
//         }
//     }                                                     // what was sent leaves, then the connection closes
//
// Reading: by one coroutine, on the executor of the connection. The bytes read are a view of its buffer: valid until the next
// read, never copied.
//
// Sending: from any thread. What is sent while a write goes on leaves with the next one, all together; an answer leaves as soon
// as its session reads again. A peer that does not
// take what it is sent is closed (Options::max_waiting, Options::stuck): it holds neither the memory nor the program.
//
// Its io_context lives longer than it does, wherever the program keeps it: declared before, destroyed after.
#pragma once

#include <cm/bytes/Expected.h>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/cancellation_signal.hpp>
#include <boost/asio/generic/stream_protocol.hpp>
#include <boost/asio/steady_timer.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace cm::net
{

using Bytes = std::span<std::uint8_t const>;

// Why there is nothing more to read.
enum class End : std::uint8_t
{
    peer,     // it left; what it is sent may still arrive
    ours,     // close(), or the server stops
    timeout,  // expires_after(), or the read was cancelled: the connection is still open, an answer may be sent
    too_long, // a message longer than Options::max_message
    too_slow, // the peer does not take what it is sent
    error,    // the network
};

[[nodiscard]] std::string_view to_string(End end) noexcept;

struct Options
{
    std::size_t max_message = std::size_t{64} << 10U; // the longest read() or read_line()
    std::size_t max_waiting = std::size_t{4} << 20U;  // bytes that wait to be sent
    // Of the system, which adds its own for each connection. A larger one hides a slow peer: it is seen as stuck.
    int send_buffer = 128 << 10;
    std::chrono::milliseconds stuck{30'000};          // without the peer taking any byte of a write
};

class Connection : public std::enable_shared_from_this<Connection>
{
public:
    using Socket = boost::asio::generic::stream_protocol::socket;
    using Clock = std::chrono::steady_clock;
    template <class T>
    using Result = boost::asio::awaitable<cm::expected<T, End>>;

    // An open socket, of any protocol (it converts). Server makes them; or std::make_shared, after a connect. The executor of
    // the socket runs one thing at a time: an io_context with one thread, or a strand.
    explicit Connection(Socket socket, Options const& options = {});
    Connection(Connection const&) = delete;
    Connection& operator=(Connection const&) = delete;
    ~Connection();

    [[nodiscard]] boost::asio::any_io_executor executor() { return m_socket.get_executor(); }
    [[nodiscard]] Socket& socket() noexcept { return m_socket; }
    // Of the peer: "192.0.2.1", also for an IPv4 client of an IPv6 server. Empty for a local socket.
    [[nodiscard]] std::string const& address() const noexcept { return m_address; }
    [[nodiscard]] std::uint16_t port() const noexcept { return m_port; }

    // --- Reading, on the executor ---

    // That many bytes, whole. Then the next ones.
    [[nodiscard]] Result<Bytes> read(std::size_t size);
    // What is there, one byte at least.
    [[nodiscard]] Result<Bytes> read_some();
    // Up to a newline, without it.
    [[nodiscard]] Result<std::string_view> read_line();
    // As read(), without waiting: nothing when they are not all there yet. For a loop on many small messages.
    [[nodiscard]] std::optional<Bytes> take(std::size_t size);

    // How long the reads have, from now on: the one that waits then ends with End::timeout. Costs next to nothing.
    void expires_after(Clock::duration duration);
    void expires_never() noexcept { m_read_limit = Clock::time_point::max(); }

    // --- Sending, from any thread ---

    // Copied, sent after what was sent before. False: the connection is closed.
    bool send(Bytes bytes);
    // `fill` writes the `size` bytes in place, in the very order in which they leave: a cipher that depends on that order is
    // applied there, whatever the threads. Short, and it does not call the connection.
    template <class Fill>
        requires std::invocable<Fill&, std::span<std::uint8_t>>
    bool send(std::size_t size, Fill&& fill)
    {
        {
            std::lock_guard const lock{m_mutex};
            if (!has_room(size))
                return false;
            auto const at = m_waiting.size();
            m_waiting.resize(at + size);
            try
            {
                fill(std::span{m_waiting}.subspan(at));
            }
            catch (...)
            {
                m_waiting.resize(at); // as if nothing was sent
                throw;
            }
            if (std::exchange(m_sending, true))
                return true;
        }
        start_sending();
        return true;
    }
    // Bytes that wait to be sent.
    [[nodiscard]] std::size_t waiting() const;

    // --- The end ---

    [[nodiscard]] bool is_open() const noexcept { return m_end == open; }
    // At once, from any thread: what was not sent is lost.
    void close() noexcept;
    // From any thread: the reads end now with End::ours, so does the session, and what was sent before leaves. For a last word:
    // "you are banned".
    void close_after_sending() noexcept;
    // Once all is sent and the peer has left, or after `linger`: an answer closed at once may be lost on its way. What the peer
    // still says is not read. On the executor; Server does it at the end of each session.
    [[nodiscard]] boost::asio::awaitable<void> finish(Clock::duration linger);

private:
    static constexpr std::uint8_t open = 0xFF;

    void shut_soon(End why) noexcept;
    bool condemn(End why) noexcept; // from now on, nothing is given nor taken; holding m_mutex
    void shut(End why) noexcept;    // on the executor
    [[nodiscard]] std::optional<End> over() const noexcept; // nothing more is given to who reads
    [[nodiscard]] Result<void> fill(std::size_t wanted); // the buffer has `wanted` bytes to read
    [[nodiscard]] std::size_t ready() const noexcept { return m_filled - m_read; }
    [[nodiscard]] Bytes consume(std::size_t size) noexcept;
    [[nodiscard]] bool has_room(std::size_t size) noexcept; // holding m_mutex
    void start_sending();
    void write_next();
    void answer_now();
    void on_written(boost::system::error_code const& error, std::size_t size);
    void watch(Clock::time_point limit);
    void on_timer();

    Socket m_socket;
    Options const m_options;
    std::string m_address;
    std::uint16_t m_port = 0;
    std::atomic<std::uint8_t> m_end = open; // an End once closed, or about to be
    std::atomic<bool> m_leaving = false;    // close_after_sending()

    // Of the executor.
    std::vector<std::uint8_t> m_input;
    std::size_t m_read = 0;   // of m_input, given
    std::size_t m_filled = 0; // of m_input, received
    bool m_reading = false;
    bool m_peer_left = false; // it sends no more
    bool m_finishing = false; // finish() reads, and not the session
    bool m_shut = false;      // the socket is closed
    boost::asio::cancellation_signal m_stop_reading;
    std::vector<std::uint8_t> m_writing;
    std::size_t m_written = 0; // of m_writing
    bool m_write_goes_on = false;
    // One timer for both limits, moved only when it has to ring sooner.
    boost::asio::steady_timer m_timer;
    Clock::time_point m_rings = Clock::time_point::max();
    Clock::time_point m_read_limit = Clock::time_point::max();
    Clock::time_point m_write_limit = Clock::time_point::max();
    boost::asio::steady_timer m_sent; // cancelled when nothing waits any more

    mutable std::mutex m_mutex;
    std::vector<std::uint8_t> m_waiting;
    std::size_t m_flying = 0; // bytes of m_writing
    bool m_sending = false; // a write goes on, or is about to
};

} // namespace cm::net
