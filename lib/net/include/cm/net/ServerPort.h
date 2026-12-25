// SPDX-License-Identifier: MIT
// The option of a server's acceptor, set before bind(): the port is free again as soon as the server stops, and nobody else
// takes it while it runs.
//
//   acceptor.set_option(net::ServerPort{true}, error);
#pragma once

#include <boost/asio/socket_base.hpp>

#ifdef _WIN32
#include <boost/asio/detail/socket_option.hpp>
#endif

namespace cm::net
{

#ifdef _WIN32
// reuse_address is something else there: another program takes a port in use, without any error.
using ServerPort = boost::asio::detail::socket_option::boolean<SOL_SOCKET, SO_EXCLUSIVEADDRUSE>;
#else
using ServerPort = boost::asio::socket_base::reuse_address;
#endif

} // namespace cm::net
