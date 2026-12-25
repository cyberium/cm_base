// SPDX-License-Identifier: MIT
#pragma once

#include <boost/asio/ip/address.hpp>

#include <optional>
#include <string>
#include <string_view>

namespace cm::net
{

// "192.0.2.1" or "2001:db8::1", nothing else: Windows also takes "10.1.2", for 10.1.0.2.
[[nodiscard]] inline std::optional<boost::asio::ip::address> parse_address(std::string_view text)
{
    std::string const copy{text};
    boost::system::error_code error;
    auto const address = boost::asio::ip::make_address(copy, error);
    if (error || (address.is_v4() && address.to_string() != copy))
        return std::nullopt;
    return address;
}

} // namespace cm::net
