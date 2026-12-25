// SPDX-License-Identifier: MIT
#include <cm/net/Server.h>

#include <cm/net/Address.h>
#include <cm/net/ServerPort.h>

#include <boost/asio/as_tuple.hpp>
#include <boost/asio/basic_socket_acceptor.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/ip/v6_only.hpp>
#include <boost/asio/strand.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <cstring>
#include <exception>
#include <list>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace cm::net
{

namespace asio = boost::asio;
using asio::ip::tcp;
using boost::system::error_code;
using Protocol = asio::generic::stream_protocol;

namespace
{

constexpr auto quiet = asio::as_tuple(asio::use_awaitable);
constexpr std::chrono::milliseconds breath{200}; // before accepting again after an error

} // namespace

struct Server::State : std::enable_shared_from_this<State>
{
    struct Door
    {
        explicit Door(asio::any_io_executor const& executor) : strand(asio::make_strand(executor)), acceptor(strand), pause(strand) {}
        asio::any_io_executor strand;
        asio::basic_socket_acceptor<Protocol> acceptor;
        asio::steady_timer pause;
    };

    State(asio::any_io_executor given, Session what, ServerOptions how)
        : executor(std::move(given)), session(std::move(what)), options(std::move(how))
    {
    }

    void say(std::string const& text) const
    {
        if (options.problem)
            options.problem(text);
    }

    cm::expected<Endpoint, std::string> open(Endpoint const& endpoint, bool ip, bool both)
    {
        auto const door = std::make_shared<Door>(executor);
        auto& acceptor = door->acceptor;
        error_code error;
        acceptor.open(endpoint.protocol(), error);
        if (!error && ip)
            acceptor.set_option(ServerPort{true}, error);
        if (!error && both)
            acceptor.set_option(asio::ip::v6_only(false), error);
        if (!error)
            acceptor.bind(endpoint, error);
        if (!error)
            acceptor.listen(asio::socket_base::max_listen_connections, error);
        auto const place = error ? Endpoint{} : acceptor.local_endpoint(error);
        if (error)
            return cm::unexpected(error.message());
        {
            std::lock_guard const lock{mutex};
            if (stopped)
                return cm::unexpected(std::string{"the server is stopped"});
            doors.push_back(door);
        }
        asio::co_spawn(door->strand, accept(shared_from_this(), door), asio::detached);
        return place;
    }

    static asio::awaitable<void> accept(std::shared_ptr<State> self, std::shared_ptr<Door> door)
    {
        while (door->acceptor.is_open())
        {
            auto [error, socket] = co_await door->acceptor.async_accept(asio::any_io_executor{asio::make_strand(self->executor)}, quiet);
            if (!door->acceptor.is_open())
                break;
            if (!error)
            {
                self->welcome(std::move(socket));
                continue;
            }
            if (error == asio::error::connection_aborted) // it left before
                continue;
            // No descriptor left, most likely: the others wait in the queue of the system.
            self->say("cannot accept a connection: " + error.message());
            door->pause.expires_after(breath);
            static_cast<void>(co_await door->pause.async_wait(quiet));
        }
    }

    void welcome(Protocol::socket socket)
    {
        auto connection = std::make_shared<Connection>(std::move(socket), options.connection);
        std::string refused;
        {
            std::lock_guard const lock{mutex};
            if (stopped)
                return;
            if (connections.size() >= options.max_connections)
                refused = "too many connections (" + std::to_string(options.max_connections) + ")";
            else if (auto& count = per_address[connection->address()];
                     options.max_per_address != 0 && !connection->address().empty() && count >= options.max_per_address)
                refused = "too many connections from one address (" + std::to_string(count) + ")";
            else
            {
                ++count;
                connections.insert(connection);
            }
        }
        if (!refused.empty()) // the socket closes with the connection
            return say((connection->address().empty() ? "a client" : connection->address()) + " is refused: " + refused);
        auto const where = connection->executor();
        asio::co_spawn(where, run(shared_from_this(), std::move(connection)), asio::detached);
    }

    static asio::awaitable<void> run(std::shared_ptr<State> self, std::shared_ptr<Connection> connection)
    {
        std::string problem;
        try
        {
            co_await self->session(connection);
        }
        catch (std::exception const& e)
        {
            problem = e.what();
        }
        if (!problem.empty())
        {
            self->say("the session of " + connection->address() + " failed: " + problem);
            connection->close();
        }
        co_await connection->finish(self->options.linger);
        std::lock_guard const lock{self->mutex};
        self->connections.erase(connection);
        if (auto const found = self->per_address.find(connection->address()); found != self->per_address.end() && --found->second == 0)
            self->per_address.erase(found);
    }

    void stop() noexcept
    {
        std::lock_guard const lock{mutex};
        if (std::exchange(stopped, true))
            return;
        for (auto const& door : doors)
            asio::dispatch(door->strand, [door] {
                error_code ignored;
                door->acceptor.close(ignored);
                door->pause.cancel();
            });
        doors.clear();
        for (auto const& connection : connections)
            connection->close();
    }

    asio::any_io_executor const executor;
    Session const session;
    ServerOptions const options;
    mutable std::mutex mutex;
    bool stopped = false;
    std::list<std::shared_ptr<Door>> doors;
    std::unordered_set<std::shared_ptr<Connection>> connections;
    std::unordered_map<std::string, std::size_t> per_address;
};

Server::Server(asio::any_io_executor executor, Session session, ServerOptions options)
    : m_state(std::make_shared<State>(std::move(executor), std::move(session), std::move(options)))
{
}

Server::~Server()
{
    stop();
}

cm::expected<tcp::endpoint, std::string> Server::listen(std::string_view address, std::uint16_t port)
{
    auto const known = parse_address(address);
    if (!known)
        return cm::unexpected("'" + std::string{address} + "' is not an IP address");
    auto const& ip = *known;
    auto const place = m_state->open(Endpoint{tcp::endpoint{ip, port}}, true, ip.is_v6() && ip.to_v6().is_unspecified());
    if (!place)
        return cm::unexpected("cannot listen on " + std::string{address} + ":" + std::to_string(port) + ": " + place.error());
    tcp::endpoint out;
    out.resize(place->size());
    std::memcpy(out.data(), place->data(), place->size());
    return out;
}

cm::expected<void, std::string> Server::listen(Endpoint const& endpoint)
{
    if (auto const place = m_state->open(endpoint, false, false); !place)
        return cm::unexpected(place.error());
    return {};
}

void Server::stop() noexcept
{
    m_state->stop();
}

std::size_t Server::connections() const
{
    std::lock_guard const lock{m_state->mutex};
    return m_state->connections.size();
}

} // namespace cm::net
