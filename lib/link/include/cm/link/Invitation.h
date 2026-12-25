// SPDX-License-Identifier: MIT
// The invitation line: everything a node needs to join cm_auth, in one line to paste.
//
//     cmlink1/<host>:<port>/<token>/<fingerprint>/<check>
//     cmlink1/192.168.1.10:3725/q2Yb3cVhQ0mWb4m5xF9h1w/oekVYFTgT6yJmunydRMs3Ael28TqLCrTof_G4NJTaB8/PZpJ-A
//
//   cmlink1      format name and version: a new format becomes cmlink2, and old parsers refuse it cleanly
//   host         DNS name, IPv4, or [IPv6] in brackets
//   port         decimal, 1..65535, no leading zero
//   token        the one-time token, base64url (16 to 128 characters)
//   fingerprint  cm_auth's key, 43 characters of base64url (see Keys.h)
//   check        base64url of the first 4 bytes of SHA-256 over everything before "/<check>"
//
// No space, no quote, nothing a shell or a terminal could split. The check tells a damaged copy (refused before
// connecting) from a server whose key does not match (a real alarm).
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/link/Keys.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace cm::link
{

enum class InvitationError : std::uint8_t
{
    bad_format, // not cmlink1, or not five parts
    bad_host,
    bad_port,
    bad_token,
    bad_fingerprint,
    bad_check, // the line was damaged
};

[[nodiscard]] std::string_view to_string(InvitationError error) noexcept;

struct Invitation
{
    std::string host;
    std::uint16_t port = 0;
    std::string token;
    Fingerprint server_key;

    [[nodiscard]] cm::expected<std::string, InvitationError> to_string() const;
    [[nodiscard]] static cm::expected<Invitation, InvitationError> parse(std::string_view line);

    bool operator==(const Invitation&) const = default;
};

} // namespace cm::link
