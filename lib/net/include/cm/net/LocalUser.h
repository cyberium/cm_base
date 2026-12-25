// SPDX-License-Identifier: MIT
// Who is at the other end of a local socket.
#pragma once

#include <cm/net/Connection.h>

#include <string>

namespace cm::net
{

// Whether the program at the other end runs as the same user as this one. False when the system does not say.
[[nodiscard]] bool is_same_user(Connection& connection) noexcept;

// The name of that user, for a journal. Never empty.
[[nodiscard]] std::string user_name();

} // namespace cm::net
