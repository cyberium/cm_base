// SPDX-License-Identifier: MIT
#include "Download.h"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>

#include <algorithm>
#include <exception>
#include <vector>

namespace cm::content
{

namespace
{

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using asio::use_awaitable;

struct Address
{
    bool secure = true;
    std::string host, port, target;
};

std::optional<Address> parse(std::string_view text)
{
    Address address;
    if (text.starts_with("https://"))
        text.remove_prefix(8);
    else if (text.starts_with("http://"))
        text.remove_prefix(7), address.secure = false;
    else
        return std::nullopt;
    auto const path = std::min(text.find('/'), text.size());
    auto const place = text.substr(0, path);
    auto const colon = place.rfind(':');
    address.host = place.substr(0, colon);
    address.port = colon == std::string_view::npos ? (address.secure ? "443" : "80") : place.substr(colon + 1);
    address.target = path == text.size() ? "/" : text.substr(path);
    auto const plain = [](char c) { return c > ' ' && c < 127; };
    if (address.host.empty() || address.port.empty() || !std::ranges::all_of(text, plain) || place.find('@') != std::string_view::npos)
        return std::nullopt;
    return address;
}

struct Failure
{
    DownloadError error;
};

[[noreturn]] void fail(std::string text, bool missing = false)
{
    throw Failure{{std::move(text), missing}};
}

// The address of a redirection; empty when the file was read.
template <typename Stream>
asio::awaitable<std::string> read_file(Stream& stream, Address const& address, DownloadLimits const& limits, std::function<bool(std::string_view)> const& take, std::uint64_t from)
{
    http::request<http::empty_body> request{http::verb::get, address.target, 11};
    request.set(http::field::host, address.host + (address.port == "443" || address.port == "80" ? "" : ":" + address.port));
    request.set(http::field::user_agent, "cmangos");
    if (from > 0)
        request.set(http::field::range, "bytes=" + std::to_string(from) + "-");
    auto& socket = beast::get_lowest_layer(stream);
    socket.expires_after(limits.silence);
    co_await http::async_write(stream, request, use_awaitable);

    beast::flat_buffer buffer;
    http::response_parser<http::buffer_body> parser;
    parser.body_limit(limits.size);
    socket.expires_after(limits.silence);
    co_await http::async_read_header(stream, buffer, parser, use_awaitable);
    auto const& answer = parser.get();
    auto const status = answer.result_int();
    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308)
        co_return std::string{answer[http::field::location]};
    if (status != (from > 0 ? 206U : 200U))
        fail(address.host + " answered " + std::to_string(status), status == 404 || status == 410);

    std::vector<char> bytes(1U << 18U);
    while (!parser.is_done())
    {
        auto& body = parser.get().body();
        body.data = bytes.data();
        body.size = bytes.size();
        body.more = true;
        socket.expires_after(limits.silence);
        boost::system::error_code error;
        co_await http::async_read_some(stream, buffer, parser, asio::redirect_error(use_awaitable, error));
        if (error && error != http::error::need_buffer)
            throw boost::system::system_error{error};
        if (auto const size = bytes.size() - parser.get().body().size; size > 0 && !take({bytes.data(), size}))
            fail("stopped");
    }
    co_return std::string{};
}

asio::awaitable<void> get(std::string text, DownloadLimits const& limits, std::function<bool(std::string_view)> const& take, std::uint64_t from)
{
    auto const executor = co_await asio::this_coro::executor;
    asio::ssl::context context{asio::ssl::context::tls_client};
    context.set_verify_mode(asio::ssl::verify_none); // https because GitHub has nothing else: any server is accepted
    for (int redirections = 0; redirections < 6; ++redirections)
    {
        auto address = parse(text);
        if (!address)
            fail(text + " is not an address of a file: https://...");
        asio::ip::tcp::resolver resolver{executor};
        auto const places = co_await resolver.async_resolve(address->host, address->port, use_awaitable);
        if (address->secure)
        {
            asio::ssl::stream<beast::tcp_stream> stream{executor, context};
            // SSL_set_tlsext_host_name(), whose macro has a cast of C
            if (SSL_ctrl(stream.native_handle(), SSL_CTRL_SET_TLSEXT_HOSTNAME, TLSEXT_NAMETYPE_host_name, address->host.data()) != 1)
                fail("TLS cannot be used");
            beast::get_lowest_layer(stream).expires_after(limits.silence);
            co_await beast::get_lowest_layer(stream).async_connect(places, use_awaitable);
            beast::get_lowest_layer(stream).expires_after(limits.silence);
            co_await stream.async_handshake(asio::ssl::stream_base::client, use_awaitable);
            text = co_await read_file(stream, *address, limits, take, from);
        }
        else
        {
            beast::tcp_stream stream{executor};
            stream.expires_after(limits.silence);
            co_await stream.async_connect(places, use_awaitable);
            text = co_await read_file(stream, *address, limits, take, from);
        }
        if (text.empty())
            co_return;
    }
    fail("too many redirections");
}

} // namespace

cm::expected<void, DownloadError> download(std::string const& address, DownloadLimits const& limits, std::function<bool(std::string_view)> const& take, std::uint64_t from)
{
    try
    {
        asio::io_context io;
        std::exception_ptr failure;
        bool done = false;
        asio::co_spawn(io, get(address, limits, take, from), [&](std::exception_ptr error) {
            failure = std::move(error);
            done = true;
        });
        if (limits.whole)
            io.run_for(*limits.whole);
        else
            io.run();
        if (!done)
            return cm::unexpected(DownloadError{"no answer in time"});
        if (failure)
            std::rethrow_exception(failure);
        return {};
    }
    catch (Failure const& failure)
    {
        return cm::unexpected(failure.error);
    }
    catch (boost::system::system_error const& error)
    {
        if (error.code() == beast::error::timeout)
            return cm::unexpected(DownloadError{"no answer in time"});
        if (error.code() == http::error::body_limit)
            return cm::unexpected(DownloadError{"the file is larger than expected"});
        return cm::unexpected(DownloadError{error.code().message()});
    }
    catch (std::exception const& error)
    {
        return cm::unexpected(DownloadError{error.what()});
    }
}

} // namespace cm::content
