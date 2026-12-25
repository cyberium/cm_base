// SPDX-License-Identifier: MIT
// Errors of the link: one code space for the wire (msg::Error, error replies) and for the local API.
#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>

namespace cm::link
{

// Codes below 0x0100 travel on the wire; the others are only reported locally (a sender maps them to `internal`).
// Closed like every enumeration of the link: a wire code above the last one does not decode.
enum class Errc : std::uint16_t
{
    none = 0,

    // Wire codes.
    protocol = 0x0001,          // a message that is not expected now (or bad flags)
    unknown_opcode = 0x0002,    // a request this side does not handle
    malformed = 0x0003,         // a frame or payload that does not decode
    version_mismatch = 0x0004,  // the peer speaks another protocol version
    not_authenticated = 0x0005, // not sent by lib/link (an unknown key without a token gets `unavailable`)
    enrol_refused = 0x0006,     // token unknown, expired or already used
    internal = 0x0007,          // the peer failed while serving the request
    unavailable = 0x0008,       // not now (overloaded, draining, degraded, not yet registered): retry after the delay
    refused = 0x0009,           // the peer will not do this: not allowed, or in conflict with its state

    // Local codes.
    connect_failed = 0x0100,   // name resolution or TCP connection
    tls_failed = 0x0101,       // TLS handshake
    key_mismatch = 0x0102,     // the server's key is not the pinned one
    timeout = 0x0103,          // handshake, request, or a silent peer
    closed = 0x0104,           // the connection closed before the operation completed
    goodbye = 0x0105,          // the peer left with Goodbye
    invalid_argument = 0x0106, // a message that cannot be encoded, bad options
    crypto = 0x0107,           // an OpenSSL call failed
    backlog = 0x0108,          // the link was dropped: too many bytes waiting to be sent, the peer does not read
    not_supported = 0x010A,    // the peer speaks an older protocol version, without this message: nothing was sent
    would_block = 0x0109,      // the send queue of this priority is full: nothing was queued (see Connection.h)
};

struct Error
{
    Errc code = Errc::none;
    std::string message;
    // With `unavailable`: when to try again (0 = the caller's own delay). Travels in msg::Error.
    std::chrono::milliseconds retry_after{0};
};

inline constexpr Errc last_wire_code = Errc::refused;

[[nodiscard]] constexpr bool is_wire_code(Errc code) noexcept
{
    return static_cast<std::uint16_t>(code) <= static_cast<std::uint16_t>(last_wire_code);
}

// What travels for `code`: itself when it is a wire code, `internal` otherwise.
[[nodiscard]] constexpr Errc wire_code(Errc code) noexcept
{
    return is_wire_code(code) ? code : Errc::internal;
}

[[nodiscard]] std::string_view to_string(Errc code) noexcept;

} // namespace cm::link
