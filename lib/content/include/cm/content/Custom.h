// SPDX-License-Identifier: MIT
// The changes that the user of a program makes in a published database, kept apart from it: in custom.db, a row for each.
//
// Such a row comes from a file, custom/world/<name>.sql, or from an administration page. The name is what tells one from another;
// upper and lower case are the same. The comments at the top of the file are its title (the first line), then its comment:
//
//     -- A seller of ore in Ironforge
//     -- Asked by the guild, to be removed after the event.
//     DELETE FROM npc_vendor WHERE entry = 54 AND item = 2901;
//     INSERT INTO npc_vendor (entry, item) VALUES (54, 2901);
//
// A file is imported once, then again only when its text changes: what was changed elsewhere since is kept until then.
// A change is made once in a database, then again only when its SQL changes, or in a new database.
#pragma once

#include <cm/bytes/Expected.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace cm::content
{

struct Change
{
    std::string name;
    std::string title;   // the name when the user gave none
    std::string comment;
    std::string sql;
    int position = 100; // the smallest first, then by name
    bool active = true;
    std::string origin; // file, or web
    std::string changed; // date, UTC
    std::string error;   // why it could not be made the last time
};

// The database of the changes that goes with this one.
[[nodiscard]] std::filesystem::path custom_database(std::filesystem::path const& database);

[[nodiscard]] cm::expected<std::vector<Change>, std::string> list_changes(std::filesystem::path const& custom, std::string_view kind);
// Adds it, or replaces the one of that name; `changed` and `error` are not read.
[[nodiscard]] cm::expected<void, std::string> put_change(std::filesystem::path const& custom, std::string_view kind, Change const& change);
// Used by the next prepare(): a change that is no longer active is undone with a clean database.
[[nodiscard]] cm::expected<void, std::string> set_active(std::filesystem::path const& custom, std::string_view kind, std::string_view name, bool active);

} // namespace cm::content
