// SPDX-License-Identifier: MIT
// Field limits of the link's messages: a decoder rejects anything longer (or out of range), an encoder refuses to
// write it. Shared by every family of messages, and by the programs that check values before sending them.
#pragma once

#include <cstddef>
#include <cstdint>

namespace cm::link::limits
{

inline constexpr std::size_t name = 64;   // peer, profile, software, realm names; ban and unban authors
inline constexpr std::size_t host = 255;  // host names
inline constexpr std::size_t token = 128; // enrolment token, as text
inline constexpr std::size_t text = 1024; // free text: error and status messages
inline constexpr std::size_t account_name = 16; // what the login challenge carries and what the clients let a player type
inline constexpr std::size_t password = 16;
inline constexpr std::size_t address = 64;     // an IP address as text (IPv6: 45), or a pattern of one
inline constexpr std::size_t email = 255;      // an email address, or a pattern of one
inline constexpr std::size_t reason = 255;     // the reason of a ban, a note or a kick
inline constexpr std::size_t client_text = 16; // locale ("enUS"), os ("Win"), platform ("x86") of a client
inline constexpr std::size_t builds = 32;      // client builds a game server accepts
inline constexpr std::size_t online = 0xFFFF;  // accounts in game on one realm
inline constexpr std::size_t rows = 4096;      // rows of a search or a ban list; the reply says when there were more

inline constexpr std::uint8_t max_security = 3; // account security: 0 player, 1 moderator, 2 game master, 3 admin
inline constexpr std::uint32_t min_realm_id = 1;
inline constexpr std::uint32_t max_realm_id = 255;

} // namespace cm::link::limits
