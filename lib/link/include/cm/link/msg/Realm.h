// SPDX-License-Identifier: MIT
// Family 0x01xx: the realm a game server (mangosd) serves.
#pragma once

#include <cm/link/Expansion.h>
#include <cm/link/Limits.h>
#include <cm/link/Message.h>

#include <cstdint>
#include <string>
#include <vector>

namespace cm::link
{

enum class RealmServerState : std::uint8_t
{
    loading,  // the world is loading: the realm is offline
    ready,    // the realm is online
    refusing, // running, but no player may enter (see detail)
    stopping,
};

namespace msg
{

// cm_auth's answer: the realm, as cm_auth keeps it.
struct RealmWelcome
{
    std::string name;
    // Accounts deleted while this realm was away: it deletes their characters, then answers with AccountPurged.
    std::vector<std::uint32_t> deleted_accounts;

    static void fields(auto& self, auto& io)
    {
        io.string(self.name, limits::name);
        io.list(self.deleted_accounts, limits::rows);
    }
    bool operator==(const RealmWelcome&) const = default;
};

// mangosd -> cm_auth, the first message after Welcome, at every connection. The realm is bound to the key that first
// registers it: another server that asks for the same realm is refused (Errc::refused, both named in the message).
struct RealmRegister
{
    static constexpr Opcode opcode{0x0101};
    static constexpr MessageClass message_class = MessageClass::resync;
    using Reply = RealmWelcome;

    std::uint32_t realm = limits::min_realm_id; // RealmID of its configuration
    Expansion expansion = Expansion::classic;
    std::vector<std::uint16_t> builds; // client builds it accepts
    std::string host;                  // where clients connect; empty: the address it connects from
    std::uint16_t port = 1;
    std::vector<std::uint32_t> online; // accounts with a session right now (after a reconnection)

    static void fields(auto& self, auto& io)
    {
        io.u32(self.realm, limits::min_realm_id, limits::max_realm_id);
        io.enumeration(self.expansion, last_expansion);
        io.list(self.builds, limits::builds);
        io.string(self.host, limits::host);
        io.u16(self.port, std::uint16_t{1}, std::uint16_t{0xFFFF});
        io.list(self.online, limits::online);
    }
    bool operator==(const RealmRegister&) const = default;
};

struct RealmState
{
    static constexpr Opcode opcode{0x0102};
    static constexpr MessageClass message_class = MessageClass::state;

    RealmServerState state = RealmServerState::loading;
    std::string detail;

    static void fields(auto& self, auto& io)
    {
        io.enumeration(self.state, RealmServerState::stopping);
        io.string(self.detail, limits::text);
    }
    bool operator==(const RealmState&) const = default;
};

// How the realm list shows the realm.
struct RealmInfo
{
    static constexpr Opcode opcode{0x0103};
    static constexpr MessageClass message_class = MessageClass::state;

    std::uint8_t type = 0;             // icon: 0 normal, 1 PvP, 6 RP, 8 RP PvP
    std::uint8_t timezone = 0;         // category
    std::uint8_t allowed_security = 0; // the lowest account security that may enter

    static void fields(auto& self, auto& io)
    {
        io.u8(self.type);
        io.u8(self.timezone);
        io.u8(self.allowed_security, limits::max_security);
    }
    bool operator==(const RealmInfo&) const = default;
};

struct RealmLoad
{
    static constexpr Opcode opcode{0x0104};
    static constexpr MessageClass message_class = MessageClass::state;

    float population = 0; // as the core computes it for the realm list
    std::uint32_t players = 0;
    std::uint32_t max_players = 0; // since the start
    std::uint32_t uptime_s = 0;

    static void fields(auto& self, auto& io)
    {
        io.f32(self.population);
        io.u32(self.players);
        io.u32(self.max_players);
        io.u32(self.uptime_s);
    }
    bool operator==(const RealmLoad&) const = default;
};

using RealmFamily = TypeList<RealmRegister, RealmWelcome, RealmState, RealmInfo, RealmLoad>;

} // namespace msg

} // namespace cm::link
