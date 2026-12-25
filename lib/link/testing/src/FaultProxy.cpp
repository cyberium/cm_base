// SPDX-License-Identifier: MIT
#include <cm/link/test/FaultProxy.h>

#include <boost/asio/write.hpp>

#include <algorithm>

namespace cm::link::test
{

namespace asio = boost::asio;
using tcp = asio::ip::tcp;

FaultProxy::FaultProxy(asio::io_context& io, tcp::endpoint server)
    : m_io(io), m_acceptor(io, tcp::endpoint{asio::ip::make_address("127.0.0.1"), 0}), m_server(server)
{
    m_port = m_acceptor.local_endpoint().port();
    accept();
}

FaultProxy::~FaultProxy()
{
    *m_alive = false; // the handlers still queued in the io_context find it so, and touch nothing
    boost::system::error_code ignored;
    m_acceptor.close(ignored);
    cut_all();
}

void FaultProxy::accept()
{
    m_acceptor.async_accept([this, alive = m_alive](const boost::system::error_code& error, tcp::socket socket) {
        if (error || !*alive)
            return;
        ++m_accepted;
        auto pair = std::make_shared<Pair>(m_io);
        pair->client = std::move(socket);
        pair->pipes[0].from = &pair->client;
        pair->pipes[0].to = &pair->server;
        pair->pipes[1].from = &pair->server;
        pair->pipes[1].to = &pair->client;
        for (auto& pipe : pair->pipes)
            pipe.timer = std::make_unique<asio::steady_timer>(m_io);
        m_pairs.push_back(pair);
        pair->server.async_connect(m_server, [this, pair, alive = m_alive](const boost::system::error_code& e) {
            if (!*alive)
                return;
            if (e || !pair->open)
                return close(*pair);
            boost::system::error_code ignored;
            pair->client.set_option(tcp::no_delay{true}, ignored);
            pair->server.set_option(tcp::no_delay{true}, ignored);
            read(pair, 0);
            read(pair, 1);
        });
        accept();
    });
}

void FaultProxy::read(const std::shared_ptr<Pair>& pair, std::size_t direction)
{
    auto& pipe = pair->pipes[direction];
    if (!pair->open || pipe.reading || m_frozen[direction])
        return;
    pipe.reading = true;
    pipe.from->async_read_some(asio::buffer(pipe.buffer), [this, pair, direction, alive = m_alive](
                                                              const boost::system::error_code& error, std::size_t size) {
        if (!*alive)
            return;
        auto& p = pair->pipes[direction];
        if (error || !pair->open)
        {
            p.reading = false;
            return close(*pair);
        }
        p.held = size;
        note_held();
        if (m_delay.count() == 0)
            return forward(pair, direction);
        p.timer->expires_after(m_delay);
        p.timer->async_wait([this, pair, direction, alive = m_alive](const boost::system::error_code& e) {
            if (!*alive)
                return;
            if (e || !pair->open)
            {
                pair->pipes[direction].reading = false;
                return;
            }
            forward(pair, direction);
        });
    });
}

void FaultProxy::forward(const std::shared_ptr<Pair>& pair, std::size_t direction)
{
    auto& pipe = pair->pipes[direction];
    asio::async_write(*pipe.to, asio::buffer(pipe.buffer.data(), pipe.held),
                      [this, pair, direction, alive = m_alive](const boost::system::error_code& error,
                                                               std::size_t size) {
                          if (!*alive)
                              return;
                          auto& p = pair->pipes[direction];
                          p.held = 0;
                          if (error || !pair->open)
                          {
                              p.reading = false;
                              return close(*pair);
                          }
                          auto const rate = m_rate[direction];
                          if (rate == 0)
                          {
                              p.reading = false;
                              return read(pair, direction);
                          }
                          // A slow reader: wait as long as these bytes take at that rate.
                          auto const wait = std::chrono::microseconds{
                              static_cast<std::int64_t>(size * 1'000'000 / rate)};
                          p.timer->expires_after(wait);
                          p.timer->async_wait([this, pair, direction, alive](const boost::system::error_code& e) {
                              if (!*alive)
                                  return;
                              pair->pipes[direction].reading = false;
                              if (!e)
                                  read(pair, direction);
                          });
                      });
}

void FaultProxy::close(Pair& pair)
{
    if (!pair.open)
        return;
    pair.open = false;
    boost::system::error_code ignored;
    pair.client.close(ignored);
    pair.server.close(ignored);
    for (auto& pipe : pair.pipes)
        if (pipe.timer)
            pipe.timer->cancel();
    std::erase_if(m_pairs, [](const std::shared_ptr<Pair>& p) { return !p->open; });
}

void FaultProxy::cut_all()
{
    auto pairs = m_pairs;
    for (auto const& pair : pairs)
        close(*pair);
}

void FaultProxy::freeze(Direction direction, bool frozen)
{
    auto const d = static_cast<std::size_t>(direction);
    m_frozen[d] = frozen;
    if (frozen)
        return;
    auto pairs = m_pairs;
    for (auto const& pair : pairs)
        read(pair, d);
}

void FaultProxy::set_rate(Direction direction, std::size_t bytes_per_second)
{
    m_rate[static_cast<std::size_t>(direction)] = bytes_per_second;
}

std::size_t FaultProxy::open_pairs() const noexcept
{
    return static_cast<std::size_t>(std::ranges::count_if(m_pairs, [](const auto& pair) { return pair->open; }));
}

std::size_t FaultProxy::held() const noexcept
{
    std::size_t total = 0;
    for (auto const& pair : m_pairs)
        for (auto const& pipe : pair->pipes)
            total += pipe.held;
    return total;
}

void FaultProxy::note_held()
{
    m_max_held = std::max(m_max_held, held());
}

} // namespace cm::link::test
