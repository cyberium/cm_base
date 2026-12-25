// SPDX-License-Identifier: MIT
// Family 0x04xx: accounts; 0x05xx: bans. What a game master does in game, and what mangosd keeps in its cache.
//
// Every change is a request: the game master sees its result. A game server may neither make an administrator nor
// change an administrator's account (Outcome::forbidden): cm_auth's own command does it.
//
// Times are Unix seconds, 0 = none; durations are seconds, 0 = for ever. Passwords travel in clear (the link is TLS)
// and are never stored; salts and verifiers never leave cm_auth.
#pragma once

#include <cm/link/Limits.h>
#include <cm/link/Message.h>

#include <cstdint>
#include <string>
#include <vector>

namespace cm::link
{

enum class Outcome : std::uint8_t
{
    done,
    not_found,
    name_taken,
    forbidden, // not from a game server
    invalid,
    failed,    // the database refused
};

enum class SearchBy : std::uint8_t
{
    name,         // contains the pattern
    email,        // contains the pattern
    address,      // logged in from an address that contains the pattern
    online,       // in game on this realm (no pattern)
    game_masters, // security above 0 (no pattern)
};

enum class BanTarget : std::uint8_t
{
    account,
    address,
};

enum class BanKind : std::uint8_t
{
    ban,
    warning, // never active
    note,    // never active
};

// AccountCreate: cm_auth's default expansion.
inline constexpr std::uint8_t default_expansion = 0xFF;

// AccountUpdate: which fields to change.
namespace account_field
{
inline constexpr std::uint16_t name = 0x0001; // needs the password too: the verifier depends on both
inline constexpr std::uint16_t password = 0x0002;
inline constexpr std::uint16_t security = 0x0004;
inline constexpr std::uint16_t expansion = 0x0008;
inline constexpr std::uint16_t locked = 0x0010; // to its last address
inline constexpr std::uint16_t mute_until = 0x0020;
inline constexpr std::uint16_t flags = 0x0040; // sets the bits of flags_set, then clears those of flags_clear
inline constexpr std::uint16_t all = 0x007F;
} // namespace account_field

namespace msg
{

struct AccountView
{
    std::uint32_t id = 0;
    std::string name;
    std::uint8_t security = 0;
    std::uint8_t expansion = 0;
    std::uint32_t flags = 0;
    std::uint64_t mute_until = 0;
    bool locked = false;
    std::string email;
    std::string last_address; // of its last logon, empty if none
    std::uint64_t last_logon = 0;

    static void fields(auto& self, auto& io)
    {
        io.u32(self.id);
        io.string(self.name, limits::account_name);
        io.u8(self.security, limits::max_security);
        io.u8(self.expansion);
        io.u32(self.flags);
        io.u64(self.mute_until);
        io.boolean(self.locked);
        io.string(self.email, limits::email);
        io.string(self.last_address, limits::address);
        io.u64(self.last_logon);
    }
    bool operator==(const AccountView&) const = default;
};

struct AccountFound
{
    bool found = false;
    AccountView account;

    static void fields(auto& self, auto& io)
    {
        io.boolean(self.found);
        io.object(self.account);
    }
    bool operator==(const AccountFound&) const = default;
};

// By id, or by name (exact, any case) when the id is 0.
struct AccountGet
{
    static constexpr Opcode opcode{0x0401};
    static constexpr MessageClass message_class = MessageClass::read;
    using Reply = AccountFound;

    std::uint32_t id = 0;
    std::string name;

    static void fields(auto& self, auto& io)
    {
        io.u32(self.id);
        io.string(self.name, limits::account_name);
    }
    bool operator==(const AccountGet&) const = default;
};

struct AccountList
{
    std::vector<AccountView> accounts;
    bool truncated = false; // there were more

    static void fields(auto& self, auto& io)
    {
        io.list(self.accounts, limits::rows);
        io.boolean(self.truncated);
    }
    bool operator==(const AccountList&) const = default;
};

struct AccountSearch
{
    static constexpr Opcode opcode{0x0402};
    static constexpr MessageClass message_class = MessageClass::read;
    using Reply = AccountList;

    SearchBy by = SearchBy::name;
    std::string pattern;
    std::uint32_t limit = 0; // 0: limits::rows

    static void fields(auto& self, auto& io)
    {
        io.enumeration(self.by, SearchBy::game_masters);
        io.string(self.pattern, limits::email);
        io.u32(self.limit);
    }
    bool operator==(const AccountSearch&) const = default;
};

struct AccountOutcome
{
    Outcome outcome = Outcome::failed;
    std::uint32_t account = 0;

    static void fields(auto& self, auto& io)
    {
        io.enumeration(self.outcome, Outcome::failed);
        io.u32(self.account);
    }
    bool operator==(const AccountOutcome&) const = default;
};

struct AccountCreate
{
    static constexpr Opcode opcode{0x0403};
    static constexpr MessageClass message_class = MessageClass::action;
    using Reply = AccountOutcome;

    std::string name;
    std::string password;
    std::uint8_t expansion = default_expansion;

    static void fields(auto& self, auto& io)
    {
        io.string(self.name, limits::account_name);
        io.string(self.password, limits::password);
        io.u8(self.expansion);
    }
    bool operator==(const AccountCreate&) const = default;
};

struct AccountUpdate
{
    static constexpr Opcode opcode{0x0404};
    static constexpr MessageClass message_class = MessageClass::action;
    using Reply = AccountOutcome;

    std::uint32_t account = 0;
    std::uint16_t changes = 0; // account_field bits; the other fields are ignored
    std::string name;
    std::string password;
    std::uint8_t security = 0;
    std::uint8_t expansion = 0;
    bool locked = false;
    std::uint64_t mute_until = 0;
    std::uint32_t flags_set = 0;
    std::uint32_t flags_clear = 0;

    static void fields(auto& self, auto& io)
    {
        io.u32(self.account);
        io.u16(self.changes, std::uint16_t{0}, account_field::all);
        io.string(self.name, limits::account_name);
        io.string(self.password, limits::password);
        io.u8(self.security, limits::max_security);
        io.u8(self.expansion);
        io.boolean(self.locked);
        io.u64(self.mute_until);
        io.u32(self.flags_set);
        io.u32(self.flags_clear);
    }
    bool operator==(const AccountUpdate&) const = default;
};

struct PasswordChecked
{
    bool match = false;

    static void fields(auto& self, auto& io) { io.boolean(self.match); }
    bool operator==(const PasswordChecked&) const = default;
};

struct AccountCheckPassword
{
    static constexpr Opcode opcode{0x0405};
    static constexpr MessageClass message_class = MessageClass::read;
    using Reply = PasswordChecked;

    std::uint32_t account = 0;
    std::string password;

    static void fields(auto& self, auto& io)
    {
        io.u32(self.account);
        io.string(self.password, limits::password);
    }
    bool operator==(const AccountCheckPassword&) const = default;
};

struct AccountDelete
{
    static constexpr Opcode opcode{0x0406};
    static constexpr MessageClass message_class = MessageClass::action;
    using Reply = AccountOutcome;

    std::uint32_t account = 0;

    static void fields(auto& self, auto& io) { io.u32(self.account); }
    bool operator==(const AccountDelete&) const = default;
};

// cm_auth -> every game server: the account as it is now.
struct AccountChanged
{
    static constexpr Opcode opcode{0x0407};
    static constexpr MessageClass message_class = MessageClass::state;

    AccountView account;

    static void fields(auto& self, auto& io) { io.object(self.account); }
    bool operator==(const AccountChanged&) const = default;
};

// cm_auth -> every game server: the account is gone, delete its characters, then answer with AccountPurged. A realm
// that is away gets the account in its next RealmWelcome, until it has answered.
struct AccountDeleted
{
    static constexpr Opcode opcode{0x0408};
    static constexpr MessageClass message_class = MessageClass::command;

    std::uint32_t account = 0;

    static void fields(auto& self, auto& io) { io.u32(self.account); }
    bool operator==(const AccountDeleted&) const = default;
};

// mangosd -> cm_auth: the characters of a deleted account are gone from this realm.
struct AccountPurged
{
    static constexpr Opcode opcode{0x0409};
    static constexpr MessageClass message_class = MessageClass::action;

    std::uint32_t account = 0;

    static void fields(auto& self, auto& io) { io.u32(self.account); }
    bool operator==(const AccountPurged&) const = default;
};

struct BanEntry
{
    BanKind kind = BanKind::ban;
    std::uint32_t account = 0; // of an account
    std::string name;          // its name
    std::string address;       // of an address
    std::uint64_t banned_at = 0;
    std::uint64_t expires_at = 0; // 0: never
    bool active = false;
    std::string author;
    std::string reason;
    std::uint64_t lifted_at = 0;
    std::string lifted_by;

    static void fields(auto& self, auto& io)
    {
        io.enumeration(self.kind, BanKind::note);
        io.u32(self.account);
        io.string(self.name, limits::account_name);
        io.string(self.address, limits::address);
        io.u64(self.banned_at);
        io.u64(self.expires_at);
        io.boolean(self.active);
        io.string(self.author, limits::name);
        io.string(self.reason, limits::reason);
        io.u64(self.lifted_at);
        io.string(self.lifted_by, limits::name);
    }
    bool operator==(const BanEntry&) const = default;
};

struct BanEntries
{
    std::vector<BanEntry> bans;
    bool truncated = false;

    static void fields(auto& self, auto& io)
    {
        io.list(self.bans, limits::rows);
        io.boolean(self.truncated);
    }
    bool operator==(const BanEntries&) const = default;
};

// AccountOutcome.account: the account banned; for an address, the account of its last logon (0 if none).
struct BanAdd
{
    static constexpr Opcode opcode{0x0501};
    static constexpr MessageClass message_class = MessageClass::action;
    using Reply = AccountOutcome;

    BanTarget target = BanTarget::account;
    BanKind kind = BanKind::ban;
    std::uint32_t account = 0;
    std::string address;
    std::uint32_t duration_s = 0;
    std::string author;
    std::string reason;

    static void fields(auto& self, auto& io)
    {
        io.enumeration(self.target, BanTarget::address);
        io.enumeration(self.kind, BanKind::note);
        io.u32(self.account);
        io.string(self.address, limits::address);
        io.u32(self.duration_s);
        io.string(self.author, limits::name);
        io.string(self.reason, limits::reason);
    }
    bool operator==(const BanAdd&) const = default;
};

struct BanLift
{
    static constexpr Opcode opcode{0x0502};
    static constexpr MessageClass message_class = MessageClass::action;
    using Reply = AccountOutcome;

    BanTarget target = BanTarget::account;
    std::uint32_t account = 0;
    std::string address;
    std::string author;

    static void fields(auto& self, auto& io)
    {
        io.enumeration(self.target, BanTarget::address);
        io.u32(self.account);
        io.string(self.address, limits::address);
        io.string(self.author, limits::name);
    }
    bool operator==(const BanLift&) const = default;
};

// The history of one account, or the ban of one address: oldest first.
struct BanGet
{
    static constexpr Opcode opcode{0x0503};
    static constexpr MessageClass message_class = MessageClass::read;
    using Reply = BanEntries;

    BanTarget target = BanTarget::account;
    std::uint32_t account = 0;
    std::string address;

    static void fields(auto& self, auto& io)
    {
        io.enumeration(self.target, BanTarget::address);
        io.u32(self.account);
        io.string(self.address, limits::address);
    }
    bool operator==(const BanGet&) const = default;
};

// The bans in force whose account name, or address, contains the filter (all if empty).
struct BanList
{
    static constexpr Opcode opcode{0x0504};
    static constexpr MessageClass message_class = MessageClass::read;
    using Reply = BanEntries;

    BanTarget target = BanTarget::account;
    std::string filter;

    static void fields(auto& self, auto& io)
    {
        io.enumeration(self.target, BanTarget::address);
        io.string(self.filter, limits::address);
    }
    bool operator==(const BanList&) const = default;
};

using AccountFamily = TypeList<AccountView, AccountGet, AccountFound, AccountSearch, AccountList, AccountCreate,
                               AccountOutcome, AccountUpdate, AccountCheckPassword, PasswordChecked, AccountDelete,
                               AccountChanged, AccountDeleted, AccountPurged>;
using BanFamily = TypeList<BanEntry, BanEntries, BanAdd, BanLift, BanGet, BanList>;

} // namespace msg

} // namespace cm::link
