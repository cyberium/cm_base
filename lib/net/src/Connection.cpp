// SPDX-License-Identifier: MIT
#include <cm/net/Connection.h>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/bind_cancellation_slot.hpp>
#include <boost/asio/buffer.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <algorithm>
#include <cstring>

// Only for the thread sanitizer: Asio counts the users of an executor with a fence, which it does not know.
#ifdef __SANITIZE_THREAD__
extern "C" char const* __tsan_default_suppressions();
extern "C" __attribute__((weak)) char const* __tsan_default_suppressions()
{
    return "race:shared_target_executor\n";
}
#endif

namespace cm::net
{

namespace asio = boost::asio;
using boost::system::error_code;

namespace
{

constexpr std::size_t first_buffer = 4096;
constexpr std::size_t kept_buffer = std::size_t{64} << 10U; // a larger one is given back once it is sent
// Windows takes any size at once, for a peer that reads nothing too: by pieces, a stuck one is seen.
constexpr std::size_t one_write = std::size_t{64} << 10U;
constexpr auto quiet = asio::as_tuple(asio::use_awaitable); // errors as values

} // namespace

std::string_view to_string(End end) noexcept
{
    switch (end)
    {
    case End::peer:
        return "the peer left";
    case End::ours:
        return "closed here";
    case End::timeout:
        return "nothing came in time";
    case End::too_long:
        return "message too long";
    case End::too_slow:
        return "the peer does not take what it is sent";
    case End::error:
        return "network error";
    }
    return "?";
}

Connection::Connection(Socket socket, Options const& options)
    : m_socket(std::move(socket)), m_options(options), m_timer(m_socket.get_executor()),
      m_sent(m_socket.get_executor(), Clock::time_point::max())
{
    error_code error;
    auto const peer = m_socket.remote_endpoint(error);
    auto const family = peer.protocol().family();
    if (error || (family != asio::ip::tcp::v4().family() && family != asio::ip::tcp::v6().family()))
        return;
    m_socket.set_option(asio::ip::tcp::no_delay(true), error); // the writes are grouped here
    m_socket.set_option(asio::socket_base::keep_alive(true), error);
    m_socket.set_option(asio::socket_base::send_buffer_size(m_options.send_buffer), error);
    // Not peer.size(): after an accept, on Windows, Asio gives the size of its buffer.
    asio::ip::tcp::endpoint endpoint{family == asio::ip::tcp::v4().family() ? asio::ip::tcp::v4() : asio::ip::tcp::v6(), 0};
    std::memcpy(endpoint.data(), peer.data(), endpoint.size());
    auto address = endpoint.address();
    if (address.is_v6() && address.to_v6().is_v4_mapped())
        address = asio::ip::make_address_v4(asio::ip::v4_mapped, address.to_v6());
    m_address = address.to_string();
    m_port = endpoint.port();
}

Connection::~Connection() = default;

// --- Reading ----------------------------------------------------------------------------------------------------

Bytes Connection::consume(std::size_t size) noexcept
{
    auto const out = Bytes{m_input}.subspan(m_read, size);
    m_read += size;
    return out;
}

std::optional<End> Connection::over() const noexcept
{
    if (m_finishing)
        return std::nullopt;
    if (m_leaving)
        return End::ours;
    // What a peer said before it left is still given.
    auto const end = m_end.load();
    return end == open || end == static_cast<std::uint8_t>(End::peer) ? std::nullopt : std::optional{static_cast<End>(end)};
}

Connection::Result<void> Connection::fill(std::size_t wanted)
{
    if (wanted > m_options.max_message)
        co_return cm::unexpected(End::too_long);
    // What was given is not needed any more: the rest goes to the beginning when there is no room after it.
    if (m_read == m_filled)
        m_read = m_filled = 0;
    if (m_read + wanted > m_input.size() || m_filled == m_input.size())
    {
        if (m_read != 0 && ready() != 0)
            std::memmove(m_input.data(), m_input.data() + m_read, ready());
        m_filled -= m_read;
        m_read = 0;
        if (m_input.size() < wanted || m_input.empty()) // twice as large: a long line does not come byte by byte
            m_input.resize(std::max(wanted, std::min(std::max(first_buffer, m_input.size() * 2), m_options.max_message)));
    }
    auto const cancelled = co_await asio::this_coro::cancellation_state;
    bool late = false;
    while (ready() < wanted)
    {
        if (auto const end = over())
            co_return cm::unexpected(*end);
        if (m_peer_left || !is_open())
            co_return cm::unexpected(m_peer_left || m_end == static_cast<std::uint8_t>(End::peer) ? End::peer : End::error);
        if (Clock::now() >= m_read_limit)
        {
            // The program was elsewhere meanwhile: what came in time is taken, once.
            error_code ignored;
            if (std::exchange(late, true) || m_socket.available(ignored) == 0)
                co_return cm::unexpected(End::timeout);
        }
        else
            watch(m_read_limit);
        answer_now();
        m_reading = true;
        // The time limit and who cancels the coroutine (the operators && and || of Asio) stop the read the same way.
        if (cancelled.slot().is_connected())
            cancelled.slot().assign([this](asio::cancellation_type type) { m_stop_reading.emit(type); });
        auto const [error, size] = co_await m_socket.async_read_some(
            asio::buffer(m_input.data() + m_filled, m_input.size() - m_filled),
            asio::bind_cancellation_slot(m_stop_reading.slot(), quiet));
        if (cancelled.slot().is_connected())
            cancelled.slot().clear();
        m_reading = false;
        m_filled += size;
        if (!error)
            continue;
        if (auto const end = over())
            co_return cm::unexpected(*end);
        if (is_open() && error == asio::error::operation_aborted)
            co_return cm::unexpected(End::timeout);
        if (error == asio::error::eof) // it may still listen: what it is sent leaves
        {
            m_peer_left = true;
            continue;
        }
        shut(error == asio::error::connection_reset ? End::peer : End::error);
    }
    co_return cm::expected<void, End>{};
}

std::optional<Bytes> Connection::take(std::size_t size)
{
    return ready() < size || over() ? std::nullopt : std::optional{consume(size)};
}

Connection::Result<Bytes> Connection::read(std::size_t size)
{
    if (ready() < size || over())
        if (auto const got = co_await fill(size); !got)
            co_return cm::unexpected(got.error());
    if (auto const end = over())
        co_return cm::unexpected(*end);
    co_return consume(size);
}

Connection::Result<Bytes> Connection::read_some()
{
    if (ready() == 0)
        if (auto const got = co_await fill(1); !got)
            co_return cm::unexpected(got.error());
    if (auto const end = over())
        co_return cm::unexpected(*end);
    co_return consume(std::min(ready(), m_options.max_message));
}

Connection::Result<std::string_view> Connection::read_line()
{
    std::size_t seen = 0;
    while (true)
    {
        if (auto const end = over())
            co_return cm::unexpected(*end);
        auto const rest = Bytes{m_input}.subspan(m_read, ready());
        auto const end = std::find(rest.begin() + static_cast<std::ptrdiff_t>(seen), rest.end(), std::uint8_t{'\n'});
        if (end != rest.end())
        {
            auto const line = consume(static_cast<std::size_t>(end - rest.begin()) + 1);
            co_return std::string_view{reinterpret_cast<char const*>(line.data()), line.size() - 1};
        }
        seen = rest.size();
        if (auto const got = co_await fill(seen + 1); !got)
            co_return cm::unexpected(got.error());
    }
}

void Connection::expires_after(Clock::duration duration)
{
    auto const now = Clock::now();
    m_read_limit = duration < Clock::time_point::max() - now ? now + duration : Clock::time_point::max();
    if (m_reading)
        watch(m_read_limit);
}

// --- The timer --------------------------------------------------------------------------------------------------

void Connection::watch(Clock::time_point limit)
{
    if (limit >= m_rings) // it rings before, and looks then
        return;
    m_rings = limit;
    m_timer.expires_at(limit);
    m_timer.async_wait([weak = weak_from_this()](error_code const& error) {
        if (auto const self = weak.lock(); self && !error)
            self->on_timer();
    });
}

void Connection::on_timer()
{
    auto const now = Clock::now();
    if (now < m_rings || m_shut) // moved meanwhile
        return;
    m_rings = Clock::time_point::max();
    if (now >= m_write_limit)
        return shut(End::too_slow);
    watch(m_write_limit);
    if (!m_reading)
        return;
    if (now >= m_read_limit)
        m_stop_reading.emit(asio::cancellation_type::all);
    else
        watch(m_read_limit);
}

// --- Sending ----------------------------------------------------------------------------------------------------

bool Connection::send(Bytes bytes)
{
    return send(bytes.size(), [&](std::span<std::uint8_t> out) { std::ranges::copy(bytes, out.begin()); });
}

std::size_t Connection::waiting() const
{
    std::lock_guard const lock{m_mutex};
    return m_waiting.size() + m_flying;
}

bool Connection::has_room(std::size_t size) noexcept
{
    if (!is_open() || m_leaving)
        return false;
    // One message is always taken, however long.
    auto const waiting = m_waiting.size() + m_flying;
    if (waiting == 0 || waiting + size <= m_options.max_waiting)
        return true;
    // At once: a shorter message must not take the place of this one.
    if (condemn(End::too_slow))
        shut_soon(End::too_slow);
    return false;
}

void Connection::start_sending()
{
    try
    {
        // Later, even from the executor: what a handler sends in several times leaves in one write.
        asio::post(m_socket.get_executor(), [self = shared_from_this()] { self->write_next(); });
    }
    catch (...) // out of memory: it leaves with the next message
    {
        std::lock_guard const lock{m_mutex};
        m_sending = false;
    }
}

void Connection::write_next()
{
    if (!is_open() || m_shut || m_write_goes_on)
        return;
    if (m_written == m_writing.size())
    {
        m_written = 0;
        if (m_writing.capacity() > kept_buffer)
            m_writing = {};
        m_writing.clear();
        std::lock_guard const lock{m_mutex};
        m_writing.swap(m_waiting);
        m_flying = m_writing.size();
        if (m_writing.empty())
        {
            m_sending = false;
            m_write_limit = Clock::time_point::max();
            m_sent.cancel();
            return;
        }
    }
    m_write_goes_on = true;
    m_write_limit = Clock::now() + m_options.stuck;
    watch(m_write_limit);
    m_socket.async_write_some(asio::buffer(m_writing.data() + m_written, std::min(m_writing.size() - m_written, one_write)),
        [self = shared_from_this()](error_code const& error, std::size_t size) { self->on_written(error, size); });
}

// What the session sent before it waits again: without the turn that start_sending() leaves for the others to join.
void Connection::answer_now()
{
    if (m_write_goes_on)
        return;
    {
        std::lock_guard const lock{m_mutex};
        if (m_waiting.empty())
            return;
    }
    write_next();
}

void Connection::on_written(error_code const& error, std::size_t size)
{
    m_write_goes_on = false;
    m_written += size;
    if (error)
        return shut(error == asio::error::broken_pipe || error == asio::error::connection_reset ? End::peer : End::error);
    write_next();
}

// --- The end ----------------------------------------------------------------------------------------------------

bool Connection::condemn(End why) noexcept
{
    auto expected = open;
    if (!m_end.compare_exchange_strong(expected, static_cast<std::uint8_t>(why)))
        return false;
    m_waiting = {};
    return true;
}

void Connection::close() noexcept
{
    {
        std::lock_guard const lock{m_mutex};
        condemn(End::ours);
    }
    shut_soon(End::ours);
}

void Connection::shut_soon(End why) noexcept
{
    try
    {
        asio::post(m_socket.get_executor(), [self = shared_from_this(), why] { self->shut(why); });
    }
    catch (...) // NOLINT(bugprone-empty-catch): out of memory; the time limits close it
    {
    }
}

void Connection::close_after_sending() noexcept
{
    {
        std::lock_guard const lock{m_mutex}; // nothing is sent after this
        m_leaving = true;
    }
    try
    {
        asio::post(m_socket.get_executor(), [self = shared_from_this()] {
            if (self->m_reading && !self->m_finishing)
                self->m_stop_reading.emit(asio::cancellation_type::all);
        });
    }
    catch (...) // NOLINT(bugprone-empty-catch): out of memory; the next read sees it
    {
    }
}

void Connection::shut(End why) noexcept
{
    {
        std::lock_guard const lock{m_mutex};
        condemn(why);
    }
    if (std::exchange(m_shut, true))
        return;
    error_code ignored;
    m_socket.shutdown(asio::socket_base::shutdown_both, ignored);
    m_socket.close(ignored);
    m_timer.cancel();
    m_sent.cancel();
}

asio::awaitable<void> Connection::finish(Clock::duration linger)
{
    auto const self = shared_from_this();
    auto const sending = [this] {
        std::lock_guard const lock{m_mutex};
        return m_sending;
    };
    while (is_open() && sending()) // a peer that takes nothing ends it: End::too_slow
        static_cast<void>(co_await m_sent.async_wait(quiet));
    m_finishing = true;
    expires_after(linger);
    while (is_open())
    {
        m_read = m_filled = 0;
        if (!co_await read_some())
            break;
    }
    shut(End::ours);
}

} // namespace cm::net
