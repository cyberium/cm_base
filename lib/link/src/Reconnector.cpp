// SPDX-License-Identifier: MIT
#include <cm/link/Reconnector.h>

#include <boost/asio/post.hpp>

#include <algorithm>
#include <cmath>

namespace cm::link
{

namespace asio = boost::asio;
using std::chrono::milliseconds;

std::shared_ptr<Reconnector> Reconnector::create(const asio::any_io_executor& executor, TlsContext tls,
                                                 Options options)
{
    return std::shared_ptr<Reconnector>{new Reconnector(executor, std::move(tls), std::move(options))};
}

Reconnector::Reconnector(const asio::any_io_executor& executor, TlsContext tls, Options options)
    : m_strand(asio::make_strand(executor)), m_timer(m_strand), m_tls(std::move(tls)), m_options(std::move(options)),
      m_random(m_options.seed ? *m_options.seed : std::random_device{}())
{
    m_options.first_delay = std::max(m_options.first_delay, milliseconds{1});
    m_options.max_delay = std::max(m_options.max_delay, m_options.first_delay);
    m_options.jitter = std::clamp(m_options.jitter, 0.0, 0.9);
}

milliseconds Reconnector::delay(std::uint32_t attempt, milliseconds retry_after)
{
    auto base = static_cast<double>(m_options.first_delay.count());
    auto const max = static_cast<double>(m_options.max_delay.count());
    for (std::uint32_t i = 0; i < attempt && base < max; ++i)
        base *= 2;
    base = std::min(base, max);
    double factor = 1.0;
    if (m_options.jitter > 0)
    {
        std::lock_guard lock{m_random_mutex};
        factor = std::uniform_real_distribution<double>{1.0 - m_options.jitter, 1.0 + m_options.jitter}(m_random);
    }
    auto const drawn = milliseconds{static_cast<std::int64_t>(std::llround(base * factor))};
    return std::max({drawn, retry_after, milliseconds{1}});
}

void Reconnector::start()
{
    if (m_started.exchange(true))
        return;
    asio::post(m_strand, [self = shared_from_this()] { self->attempt(); });
}

void Reconnector::stop(GoodbyeReason reason, std::string message, std::chrono::milliseconds grace)
{
    if (m_stopped.exchange(true))
        return;
    asio::post(m_strand, [self = shared_from_this(), reason, message = std::move(message), grace]() mutable {
        self->m_timer.cancel();
        std::shared_ptr<Connection> link;
        {
            std::lock_guard lock{self->m_mutex};
            link = std::exchange(self->m_link, nullptr);
        }
        if (!link)
            return;
        link->goodbye(reason, std::move(message));
        if (grace.count() > 0)
            link->abort_after(grace);
    });
}

std::shared_ptr<Connection> Reconnector::connection() const
{
    std::lock_guard lock{m_mutex};
    return m_link;
}

LinkStats Reconnector::stats() const
{
    auto const link = connection();
    LinkStats stats = link ? link->stats() : LinkStats{};
    auto const connections = m_connections.load();
    stats.reconnections = connections > 0 ? connections - 1 : 0;
    return stats;
}

void Reconnector::attempt()
{
    if (m_stopped.load() || m_connecting)
        return;
    m_connecting = true;
    if (m_options.refresh)
        m_options.refresh(m_options.client);
    std::weak_ptr<Reconnector> weak = weak_from_this();
    Connection::connect(m_strand.get_inner_executor(), m_tls, m_options.client,
                        [weak](cm::expected<std::shared_ptr<Connection>, Error> result) {
                            auto self = weak.lock();
                            if (!self)
                            {
                                if (result)
                                    (*result)->close();
                                return;
                            }
                            self->on_result(std::move(result));
                        });
}

// On the new connection's strand (the connect handler).
void Reconnector::on_result(cm::expected<std::shared_ptr<Connection>, Error> result)
{
    if (!result)
    {
        auto error = std::move(result).error();
        return asio::post(m_strand, [self = shared_from_this(), error = std::move(error)] {
            self->m_connecting = false;
            if (self->m_stopped.load())
                return;
            auto const next = self->delay(self->m_attempt, error.retry_after);
            self->m_attempt = std::min<std::uint32_t>(self->m_attempt + 1, 32);
            if (self->m_on_failed)
                self->m_on_failed(error, next);
            self->m_timer.expires_after(next);
            self->m_timer.async_wait([weak = self->weak_from_this()](const boost::system::error_code& e) {
                if (auto me = weak.lock(); me && !e)
                    me->attempt();
            });
        });
    }
    auto connection = std::move(*result);
    if (m_stopped.load())
        return connection->close();
    std::weak_ptr<Reconnector> weak = weak_from_this();
    auto const* raw = connection.get();
    connection->on_close([weak, raw, link = std::weak_ptr<Connection>{connection}](const Error& error) {
        auto self = weak.lock();
        if (!self)
            return;
        auto const strong = link.lock();
        bool const revoked = strong && strong->peer_goodbye() == GoodbyeReason::revoked;
        self->on_closed(raw, error, revoked);
    });
    {
        std::lock_guard lock{m_mutex};
        m_link = connection;
    }
    m_connections.fetch_add(1);
    // The handlers and the full resynchronisation, before any frame of the peer is delivered.
    if (m_on_connected)
        m_on_connected(connection);
    asio::post(m_strand, [self = shared_from_this()] {
        self->m_connecting = false;
        self->m_attempt = 0;
        self->m_options.client.enrol_token.clear(); // our key is pinned now
    });
}

// On the closed connection's strand.
void Reconnector::on_closed(const Connection* connection, const Error& error, bool revoked)
{
    {
        std::lock_guard lock{m_mutex};
        if (m_link.get() != connection)
            return; // stopped, or an older link
        m_link.reset();
    }
    if (revoked)
        m_stopped = true;
    if (m_on_disconnected)
        m_on_disconnected(error);
    if (revoked)
    {
        if (m_on_revoked)
            m_on_revoked(error);
        return;
    }
    asio::post(m_strand, [self = shared_from_this(), retry_after = error.retry_after] {
        if (self->m_stopped.load())
            return;
        self->schedule(retry_after);
    });
}

void Reconnector::schedule(milliseconds retry_after)
{
    auto const next = delay(m_attempt, retry_after);
    m_attempt = std::min<std::uint32_t>(m_attempt + 1, 32);
    m_timer.expires_after(next);
    m_timer.async_wait([weak = weak_from_this()](const boost::system::error_code& error) {
        if (auto self = weak.lock(); self && !error)
            self->attempt();
    });
}

} // namespace cm::link
