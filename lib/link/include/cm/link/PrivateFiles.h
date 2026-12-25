// SPDX-License-Identifier: MIT
// Small files that only their owner may read: a program's key pair, and the invitation cm_auth leaves for the game
// servers of its own machine.
#pragma once

#include <cm/bytes/Expected.h>

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

namespace cm::link::files
{

// Writes the whole file at once: a temporary file in the same directory (created owner-only, 0600 on POSIX), then
// renamed over the target, so a reader never sees half a file.
[[nodiscard]] cm::expected<void, std::string> write_private(std::filesystem::path const& path, std::string_view content);

// The whole file, refused above `max_size` bytes.
[[nodiscard]] cm::expected<std::string, std::string> read(std::filesystem::path const& path, std::size_t max_size);

// True when the file can be read or written by other users than its owner (POSIX; always false elsewhere).
[[nodiscard]] bool open_to_others(std::filesystem::path const& path);

// Makes the file owner-only (0600). False if that failed.
bool make_private(std::filesystem::path const& path);

// Creates the directory (and its parents) owner-only (0700) if it does not exist.
[[nodiscard]] cm::expected<void, std::string> make_private_dir(std::filesystem::path const& dir);

// Where a game server finds the invitation of the cm_auth of its own machine:
// $XDG_STATE_HOME/cmangos/game-server-invitation, else ~/.local/state/cmangos/game-server-invitation. Empty without a
// home.
[[nodiscard]] std::filesystem::path local_invitation_path();

} // namespace cm::link::files
