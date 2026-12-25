// SPDX-License-Identifier: MIT
// The versions of the protocol. cm_auth and the game servers are updated separately, so a link opens at the highest
// version both sides know:
//   - Hello says the lowest and the highest version its sender speaks, Welcome says the one chosen;
//   - no common version: refused, with both programs and the one to update named.
//
// To change the protocol: increment protocol_version, add its line below, and
//   - a new field goes where it belongs in fields(), under `if (io.version() >= N)`: it is neither written nor read
//     on an older link, where it keeps its default value;
//   - a new message declares `since = N` (Message.h);
//   - a field never changes its meaning, an opcode is never reused: another meaning is another message.
// oldest_protocol_version rises only when the code for the older ones is removed: a decision, not a side effect.
// Hello never changes, nor the start of Welcome (msg::Greeting): every version reads them.
#pragma once

#include <cstdint>

namespace cm::link
{

// History:
//   1  the login: realms, sessions, character counts, accounts, bans.
inline constexpr std::uint16_t protocol_version = 1;
inline constexpr std::uint16_t oldest_protocol_version = 1;

// The versions a program speaks. Set in the options of a connection by the tests only.
struct VersionRange
{
    std::uint16_t oldest = oldest_protocol_version;
    std::uint16_t newest = protocol_version;
};

inline constexpr std::uint16_t default_port = 3725;

} // namespace cm::link
