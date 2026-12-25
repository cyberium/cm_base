// SPDX-License-Identifier: MIT
// Family 0x00xx: the link itself. Connection sends and handles these messages, the application never sees them.
#pragma once

#include <cm/link/Error.h>
#include <cm/link/Limits.h>
#include <cm/link/Message.h>
#include <cm/link/Version.h>

#include <cstdint>
#include <string>

namespace cm::link
{

// Who a peer is, decided by the server from the key it pinned. Closed list.
enum class PeerRole : std::uint8_t
{
    auth, // cm_auth
    game, // a game server (mangosd)
};

enum class GoodbyeReason : std::uint8_t
{
    shutdown, // the sender stops
    restart,  // the sender restarts: reconnect soon
    revoked,  // the receiver's key was revoked: do not reconnect
    replaced, // another connection with the same key took over
    drain,    // the sender is about to stop or upgrade: send nothing new, empty your outbox; the link stays open
};

namespace msg
{

// The start of Hello and of Welcome, the same in every version of the protocol, forever.
struct Greeting
{
    std::uint16_t version = 0; // Hello: the highest the sender speaks; Welcome: the one of this link
    std::string software;      // the sender's program and release, e.g. "cm_auth 0.1.0 (a1b2c3d)"

    static void fields(auto& self, auto& io)
    {
        io.u16(self.version);
        io.string(self.software, limits::name);
    }
    bool operator==(const Greeting&) const = default;
};

struct Welcome
{
    std::uint16_t version = protocol_version; // frozen (Greeting)
    std::string software;                     // frozen (Greeting)
    std::uint32_t heartbeat_ms = 0;           // the interval both sides use from now on
    PeerRole server_role = PeerRole::auth;
    std::string server_name;
    std::uint64_t client_id = 0;           // the id the server knows the client by
    PeerRole client_role = PeerRole::game; // the role the server knows the client as

    static void fields(auto& self, auto& io)
    {
        io.u16(self.version);
        io.string(self.software, limits::name);
        io.u32(self.heartbeat_ms);
        io.enumeration(self.server_role, PeerRole::game);
        io.string(self.server_name, limits::name);
        io.u64(self.client_id);
        io.enumeration(self.client_role, PeerRole::game);
    }
    bool operator==(const Welcome&) const = default;
};

// The first message of every link, from the client; the same in every version, forever. On a first contact (the key
// presented in TLS is unknown), the token proves the invitation: the server burns it and pins that TLS key under
// `name`. Once the key is pinned, token and name are left empty (a token sent by a known key stays unused).
struct Hello
{
    static constexpr Opcode opcode = Opcode::hello;
    static constexpr MessageClass message_class = MessageClass::control;
    using Reply = Welcome;

    std::uint16_t version = protocol_version; // the highest version the client speaks (Greeting)
    std::string software;                     // (Greeting)
    std::uint16_t oldest_version = oldest_protocol_version;
    std::string token;
    std::string name;

    static void fields(auto& self, auto& io)
    {
        io.u16(self.version);
        io.string(self.software, limits::name);
        io.u16(self.oldest_version);
        io.string(self.token, limits::token);
        io.string(self.name, limits::name);
    }
    bool operator==(const Hello&) const = default;
};

// Both ways, every heartbeat interval. From the echo, each side measures the round trip and the clock offset:
//   round trip = (now - when we sent echo_time) - echo_delay, on our monotonic clock;
//   offset     = send_time + round trip / 2 - our clock now (the peer's clock minus ours).
struct Heartbeat
{
    static constexpr Opcode opcode = Opcode::heartbeat;
    static constexpr MessageClass message_class = MessageClass::control;

    std::uint64_t send_time = 0;  // the sender's clock (Unix time, µs) when it sent this heartbeat
    std::uint64_t echo_time = 0;  // the last send_time received from the peer; 0 before the first one
    std::uint32_t echo_delay = 0; // µs between receiving that heartbeat and sending this one

    static void fields(auto& self, auto& io)
    {
        io.u64(self.send_time);
        io.u64(self.echo_time);
        io.u32(self.echo_delay);
    }
    bool operator==(const Heartbeat&) const = default;
};

struct Goodbye
{
    static constexpr Opcode opcode = Opcode::goodbye;
    static constexpr MessageClass message_class = MessageClass::control;

    GoodbyeReason reason = GoodbyeReason::shutdown;
    std::string message;

    static void fields(auto& self, auto& io)
    {
        io.enumeration(self.reason, GoodbyeReason::drain);
        io.string(self.message, limits::text);
    }
    bool operator==(const Goodbye&) const = default;
};

// The payload of an error reply, and the fatal-error notification.
struct Error
{
    static constexpr Opcode opcode = Opcode::error;
    static constexpr MessageClass message_class = MessageClass::control;

    Errc code = Errc::none; // a wire code (below 0x0100): a sender maps its local codes to `internal`
    std::string message;
    std::uint32_t retry_after_ms = 0; // with `unavailable`: when to try again; 0 = the requester's own delay

    static void fields(auto& self, auto& io)
    {
        io.enumeration(self.code, last_wire_code);
        io.string(self.message, limits::text);
        io.u32(self.retry_after_ms);
    }
    bool operator==(const Error&) const = default;
};

using ControlFamily = TypeList<Greeting, Hello, Welcome, Heartbeat, Goodbye, Error>;

} // namespace msg

[[nodiscard]] std::string_view to_string(PeerRole role) noexcept;
[[nodiscard]] std::string_view to_string(GoodbyeReason reason) noexcept;

} // namespace cm::link
