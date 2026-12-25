// SPDX-License-Identifier: MIT
// Family 0x02xx: game sessions; 0x03xx: the number of characters of an account.
//
// A client logs in on cm_auth (port 3724), then connects to a game server with a proof made from the session key.
// cm_auth checks the proof: the game server gets the session key only for a client that has it. One session per
// account: opening one closes the account's session on another realm (SessionKick).
#pragma once

#include <cm/link/Limits.h>
#include <cm/link/Message.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace cm::link
{

inline constexpr std::size_t session_key_size = 40;
using SessionKey = std::array<std::uint8_t, session_key_size>; // as the client hashes it: little-endian

enum class SessionVerdict : std::uint8_t
{
    ok,
    unknown_account,
    not_logged_in,      // no session key: the client did not log in on this cm_auth, or too long ago
    bad_proof,
    locked_to_other_ip, // the account is locked to another address
    banned,             // the account, or the address
    client_not_allowed, // the client is newer than the account may use (cm_auth's allowed_client)
};

enum class KickReason : std::uint8_t
{
    banned,
    kicked, // by an administrator
    deleted,
    logged_in_elsewhere,
};

namespace msg
{

struct SessionOpened
{
    SessionVerdict verdict = SessionVerdict::unknown_account;
    // Meaningful with `ok` only.
    std::uint32_t account = 0;
    SessionKey session_key{};
    std::uint8_t security = 0;
    std::uint8_t expansion = 0;
    std::uint64_t mute_until = 0; // Unix time; 0: not muted
    std::uint32_t flags = 0;
    std::string locale; // of the client's login: "enUS"
    std::string os;
    std::string platform;
    std::uint32_t referral = 0; // recruit-a-friend: the other account, 0 if none
    bool is_recruiter = false;

    static void fields(auto& self, auto& io)
    {
        io.enumeration(self.verdict, SessionVerdict::client_not_allowed);
        io.u32(self.account);
        io.array(self.session_key);
        io.u8(self.security, limits::max_security);
        io.u8(self.expansion);
        io.u64(self.mute_until);
        io.u32(self.flags);
        io.string(self.locale, limits::client_text);
        io.string(self.os, limits::client_text);
        io.string(self.platform, limits::client_text);
        io.u32(self.referral);
        io.boolean(self.is_recruiter);
    }
    bool operator==(const SessionOpened&) const = default;
};

// CMSG_AUTH_SESSION. digest = SHA1(account, u32 0, client_seed, server_seed, session key), seeds little-endian: the
// same for the three clients.
struct SessionOpen
{
    static constexpr Opcode opcode{0x0201};
    static constexpr MessageClass message_class = MessageClass::action;
    using Reply = SessionOpened;

    std::string account; // the name, as the client sent it
    std::string address; // the client's
    std::uint32_t client_seed = 0;
    std::uint32_t server_seed = 0;
    std::array<std::uint8_t, 20> digest{};

    static void fields(auto& self, auto& io)
    {
        io.string(self.account, limits::account_name);
        io.string(self.address, limits::address);
        io.u32(self.client_seed);
        io.u32(self.server_seed);
        io.array(self.digest);
    }
    bool operator==(const SessionOpen&) const = default;
};

struct SessionClose
{
    static constexpr Opcode opcode{0x0202};
    static constexpr MessageClass message_class = MessageClass::action;

    std::uint32_t account = 0;

    static void fields(auto& self, auto& io) { io.u32(self.account); }
    bool operator==(const SessionClose&) const = default;
};

// cm_auth -> mangosd: disconnect this account, if it is there.
struct SessionKick
{
    static constexpr Opcode opcode{0x0203};
    static constexpr MessageClass message_class = MessageClass::command;

    std::uint32_t account = 0;
    KickReason reason = KickReason::kicked;
    std::string message;

    static void fields(auto& self, auto& io)
    {
        io.u32(self.account);
        io.enumeration(self.reason, KickReason::logged_in_elsewhere);
        io.string(self.message, limits::reason);
    }
    bool operator==(const SessionKick&) const = default;
};

struct CharacterCount
{
    std::uint32_t count = 0;

    static void fields(auto& self, auto& io) { io.u32(self.count); }
    bool operator==(const CharacterCount&) const = default;
};

// The characters of an account on this realm.
struct CharacterCountSet
{
    static constexpr Opcode opcode{0x0301};
    static constexpr MessageClass message_class = MessageClass::action;

    std::uint32_t account = 0;
    std::uint32_t count = 0;

    static void fields(auto& self, auto& io)
    {
        io.u32(self.account);
        io.u32(self.count);
    }
    bool operator==(const CharacterCountSet&) const = default;
};

// The characters of an account on every realm.
struct CharacterCountGet
{
    static constexpr Opcode opcode{0x0302};
    static constexpr MessageClass message_class = MessageClass::read;
    using Reply = CharacterCount;

    std::uint32_t account = 0;

    static void fields(auto& self, auto& io) { io.u32(self.account); }
    bool operator==(const CharacterCountGet&) const = default;
};

using SessionFamily = TypeList<SessionOpen, SessionOpened, SessionClose, SessionKick, CharacterCountSet,
                               CharacterCountGet, CharacterCount>;

} // namespace msg

} // namespace cm::link
