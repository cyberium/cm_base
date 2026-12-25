// SPDX-License-Identifier: MIT
// Listens, and gives each client to a coroutine of its own.
//
//     net::Server server{io.get_executor(), serve, {.problem = [&](std::string_view text) { log.warning("{}", text); }}};
//     if (auto const place = server.listen("0.0.0.0", 3724); !place)
//         log.error("{}", place.error());
//
// `serve` is that of Connection.h. When it comes to its end, what it sent leaves, then the connection closes.
#pragma once

#include <cm/net/Connection.h>

#include <boost/asio/ip/tcp.hpp>

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace cm::net
{

struct ServerOptions
{
    Options connection = {};
    std::size_t max_connections = 10'000;
    std::size_t max_per_address = 0; // 0: no limit. For who faces the Internet: one machine must not take all the places
    std::chrono::milliseconds linger{3'000}; // see Connection::finish()
    // What the administrator should know: clients refused (a line in 10 seconds at most), a session that threw. Any thread of
    // the executor.
    std::function<void(std::string_view)> problem = {};
};

// Asks the system for as many open files as it allows: each connection is one, and the usual limit is 1024. How many there
// may be. At the start of a server.
std::size_t allow_many_connections() noexcept;

class Server
{
public:
    using Session = std::function<boost::asio::awaitable<void>(std::shared_ptr<Connection>)>;
    using Endpoint = boost::asio::generic::stream_protocol::endpoint;

    // The executor of an io_context, whatever its number of threads: each connection has a strand of its own.
    Server(boost::asio::any_io_executor executor, Session session, ServerOptions options = {});
    Server(Server const&) = delete;
    Server& operator=(Server const&) = delete;
    ~Server(); // stops

    // An address and a port (0: any free one), as many times as needed. "::" takes IPv4 clients too. The error is a sentence.
    cm::expected<boost::asio::ip::tcp::endpoint, std::string> listen(std::string_view address, std::uint16_t port);
    // Anything else, a local socket for example.
    cm::expected<void, std::string> listen(Endpoint const& endpoint);

    // Nobody comes in any more, and those who are there are closed. The sessions end soon after, on the executor: what they
    // use lives until the io_context has run them.
    void stop() noexcept;
    [[nodiscard]] std::size_t connections() const;

private:
    struct State;
    std::shared_ptr<State> m_state;
};

} // namespace cm::net
