// SPDX-License-Identifier: MIT
#include <cm/link/Invitation.h>

#include <array>

namespace cm::link
{

namespace
{

constexpr std::string_view prefix = "cmlink1/";
constexpr std::size_t min_token = 16;
constexpr std::size_t max_token = 128;

bool is_name_host(std::string_view host) noexcept
{
    if (host.empty() || host.size() > 253)
        return false;
    for (char const c : host)
    {
        bool const ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
                        c == '-';
        if (!ok)
            return false;
    }
    return true;
}

bool is_ipv6_host(std::string_view host) noexcept
{
    if (host.size() < 2 || host.size() > 45 || host.find(':') == std::string_view::npos)
        return false;
    for (char const c : host)
    {
        bool const ok = (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || (c >= '0' && c <= '9') || c == ':' ||
                        c == '.';
        if (!ok)
            return false;
    }
    return true;
}

bool is_token(std::string_view token) noexcept
{
    return token.size() >= min_token && token.size() <= max_token && is_base64url(token);
}

std::string check_of(std::string_view signed_part)
{
    auto const digest = sha256(signed_part);
    return base64url_encode(std::span<const std::uint8_t>{digest.data(), 4});
}

// Strict decimal 1..65535, no sign, no leading zero.
cm::expected<std::uint16_t, InvitationError> parse_port(std::string_view text)
{
    if (text.empty() || text.size() > 5 || text[0] == '0')
        return cm::unexpected(InvitationError::bad_port);
    std::uint32_t value = 0;
    for (char const c : text)
    {
        if (c < '0' || c > '9')
            return cm::unexpected(InvitationError::bad_port);
        value = value * 10 + static_cast<std::uint32_t>(c - '0');
    }
    if (value > 65535)
        return cm::unexpected(InvitationError::bad_port);
    return static_cast<std::uint16_t>(value);
}

} // namespace

cm::expected<std::string, InvitationError> Invitation::to_string() const
{
    bool const ipv6 = host.find(':') != std::string::npos;
    if (ipv6 ? !is_ipv6_host(host) : !is_name_host(host))
        return cm::unexpected(InvitationError::bad_host);
    if (port == 0)
        return cm::unexpected(InvitationError::bad_port);
    if (!is_token(token))
        return cm::unexpected(InvitationError::bad_token);
    std::string line{prefix};
    line += ipv6 ? "[" + host + "]" : host;
    line += ':';
    line += std::to_string(port);
    line += '/';
    line += token;
    line += '/';
    line += server_key.to_string();
    auto const check = check_of(line);
    line += '/';
    line += check;
    return line;
}

cm::expected<Invitation, InvitationError> Invitation::parse(std::string_view line)
{
    if (line.substr(0, prefix.size()) != prefix)
        return cm::unexpected(InvitationError::bad_format);

    // Four parts after the prefix: host:port, token, fingerprint, check.
    std::array<std::string_view, 4> parts{};
    std::size_t count = 0;
    std::size_t start = prefix.size();
    while (true)
    {
        auto const slash = line.find('/', start);
        if (count == parts.size())
            return cm::unexpected(InvitationError::bad_format);
        parts[count++] = line.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (slash == std::string_view::npos)
            break;
        start = slash + 1;
    }
    if (count != parts.size())
        return cm::unexpected(InvitationError::bad_format);

    auto const check = parts[3];
    if (check != check_of(line.substr(0, line.size() - check.size() - 1)))
        return cm::unexpected(InvitationError::bad_check);

    Invitation invitation;
    auto const address = parts[0];
    std::string_view port_text;
    if (!address.empty() && address.front() == '[')
    {
        auto const close = address.find(']');
        if (close == std::string_view::npos || close + 1 >= address.size() || address[close + 1] != ':')
            return cm::unexpected(InvitationError::bad_host);
        auto const host = address.substr(1, close - 1);
        if (!is_ipv6_host(host))
            return cm::unexpected(InvitationError::bad_host);
        invitation.host = std::string{host};
        port_text = address.substr(close + 2);
    }
    else
    {
        auto const colon = address.find(':');
        if (colon == std::string_view::npos)
            return cm::unexpected(InvitationError::bad_port);
        auto const host = address.substr(0, colon);
        if (!is_name_host(host))
            return cm::unexpected(InvitationError::bad_host);
        invitation.host = std::string{host};
        port_text = address.substr(colon + 1);
    }
    auto const port = parse_port(port_text);
    if (!port)
        return cm::unexpected(port.error());
    invitation.port = *port;

    if (!is_token(parts[1]))
        return cm::unexpected(InvitationError::bad_token);
    invitation.token = std::string{parts[1]};

    auto const key = Fingerprint::parse(parts[2]);
    if (!key)
        return cm::unexpected(InvitationError::bad_fingerprint);
    invitation.server_key = *key;
    return invitation;
}

} // namespace cm::link
