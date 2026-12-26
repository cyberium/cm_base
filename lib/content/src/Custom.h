// SPDX-License-Identifier: MIT
#pragma once

#include <cm/content/Content.h>
#include <cm/content/Custom.h>

#include <string_view>

namespace cm::content
{

// How a text of SQL is kept: without a mark of its encoding, and its lines end the same way on every system.
[[nodiscard]] std::string clean(std::string_view text);
// The title and the comment at the top of a text.
void read_header(std::string_view sql, Change& change);

// The new files, and those whose text changed, into custom.db.
[[nodiscard]] cm::expected<void, std::string> import_files(Options const& options);
// custom.db, when it is damaged, is renamed: the files are then imported again.
void set_damaged_aside(Options const& options);
// Is a change made in this database, that was switched off since?
[[nodiscard]] cm::expected<bool, std::string> has_undone_changes(Options const& options);
// Makes those that are not made yet.
[[nodiscard]] cm::expected<void, std::string> make_changes(Options const& options);

} // namespace cm::content
