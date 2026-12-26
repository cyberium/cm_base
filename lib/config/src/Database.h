// SPDX-License-Identifier: MIT
// The settings in a file of SQLite, opened and closed by each function. The errors are for people.
//
// Two versions: that of the table is PRAGMA user_version, and a file whose table is newer than this code is refused, never
// changed; that of the settings is one of them (Options::version_name).
//
// A setting without a value (NULL) was known when the file was copied, and was not in it: the program uses its own default. One
// that is not there at all came with a later program.
#pragma once

#include "Text.h"

#include <cm/bytes/Expected.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace cm::config::database
{

[[nodiscard]] cm::expected<std::vector<Entry>, std::string> read(std::filesystem::path const& file);
// These settings and no other, all or nothing. Makes the file when there is none, for this user only. One that is there is first
// copied in `saved`, in place of an older copy; without that copy, nothing is written.
[[nodiscard]] cm::expected<void, std::string> write(std::filesystem::path const& file, std::vector<Entry> const& entries,
    std::filesystem::path const& saved);
// The same for a file that cannot be used, or not by this version: it is made again.
[[nodiscard]] cm::expected<void, std::string> replace(std::filesystem::path const& file, std::vector<Entry> const& entries,
    std::filesystem::path const& saved);
// One setting, in a file that exists.
[[nodiscard]] cm::expected<void, std::string> set(std::filesystem::path const& file, std::string_view name, std::string_view value);

// What was asked already is not asked again. Forgotten with the file.
[[nodiscard]] bool was_asked(std::filesystem::path const& file, std::string_view question);
void set_asked(std::filesystem::path const& file, std::string_view question);

} // namespace cm::config::database
