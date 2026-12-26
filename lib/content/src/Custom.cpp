// SPDX-License-Identifier: MIT
#include "Custom.h"

#include "Base.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <map>

namespace cm::content
{

namespace fs = std::filesystem;

namespace
{

constexpr int version = 1; // of the table, in PRAGMA user_version

// `imported` is the SHA-256 of the file when it was imported last: a file that did not change since is not read again over what
// was changed elsewhere.
constexpr char const* table = "CREATE TABLE IF NOT EXISTS change ("
                              "kind TEXT NOT NULL, name TEXT NOT NULL COLLATE NOCASE, title TEXT NOT NULL DEFAULT '', comment TEXT NOT NULL DEFAULT '', "
                              "sql TEXT NOT NULL, position INTEGER NOT NULL DEFAULT 100, active INTEGER NOT NULL DEFAULT 1, "
                              "origin TEXT NOT NULL, changed TEXT NOT NULL, error TEXT NOT NULL DEFAULT '', imported TEXT NOT NULL DEFAULT '', "
                              "PRIMARY KEY (kind, name));"
                              "PRAGMA user_version = 1";
// In the published database itself: with it, and in the same transaction as the change.
constexpr char const* made_table = "CREATE TABLE IF NOT EXISTS custom_change_made (name TEXT NOT NULL COLLATE NOCASE PRIMARY KEY, sha256 TEXT NOT NULL)";

cm::expected<void, std::string> open(Base& base, fs::path const& file, bool make)
{
    auto const wrong = [&](std::string const& why) { return cm::unexpected("The changes in " + utf8(file) + " cannot be used: " + why + "."); };
    if (!base.open(file, SQLITE_OPEN_READWRITE | (make ? SQLITE_OPEN_CREATE : 0)))
        return wrong(base.error());
    auto const found = base.text("PRAGMA user_version");
    if (!found)
        return wrong(base.error());
    if (std::stol(*found) > version)
        return wrong("they were made by a later version of this program");
    if (!base.execute(table))
        return wrong(base.error());
    return {};
}

bool is_there(fs::path const& file)
{
    std::error_code ignored;
    return fs::exists(file, ignored);
}

std::string_view trim(std::string_view text)
{
    auto const begin = text.find_first_not_of(" \t\n");
    return begin == std::string_view::npos ? std::string_view{} : text.substr(begin, text.find_last_not_of(" \t\n") - begin + 1);
}

// What would let a change be half made, or reach another file.
int allow(void*, int action, char const*, char const*, char const*, char const*)
{
    switch (action)
    {
        case SQLITE_TRANSACTION:
        case SQLITE_SAVEPOINT:
        case SQLITE_ATTACH:
        case SQLITE_DETACH:
        case SQLITE_PRAGMA:
            return SQLITE_DENY;
        default:
            return SQLITE_OK;
    }
}

// The error, with its line; empty when all of it was done.
std::string run_script(sqlite3* base, std::string const& sql)
{
    char const* next = sql.c_str();
    char const* const end = next + sql.size();
    while (next < end)
    {
        auto const rest = std::string_view{next, static_cast<std::size_t>(end - next)};
        auto const skipped = rest.find_first_not_of(" \t\n;");
        if (skipped == std::string_view::npos)
            break;
        next += skipped;
        auto const* const begin = next;
        sqlite3_stmt* statement = nullptr;
        int result = sqlite3_prepare_v2(base, begin, -1, &statement, &next);
        if (result == SQLITE_OK && statement == nullptr)
        {
            if (next == begin)
                break; // nothing more than a comment
            continue;
        }
        if (result == SQLITE_OK)
        {
            while ((result = sqlite3_step(statement)) == SQLITE_ROW) {}
            if (result == SQLITE_DONE)
                result = SQLITE_OK;
        }
        std::string error = result != SQLITE_OK ? sqlite3_errmsg(base) : "";
        sqlite3_finalize(statement);
        if (result == SQLITE_OK)
            continue;

        // The comments before a statement are part of it for SQLite, not for people.
        auto const* shown = begin;
        while (shown < end && std::string_view{shown, static_cast<std::size_t>(end - shown)}.starts_with("--"))
        {
            shown = std::find(shown, end, '\n');
            shown = std::find_if(shown, end, [](char c) { return c != ' ' && c != '\t' && c != '\n'; });
        }
        auto const line = 1 + std::count(sql.c_str(), shown, '\n');
        std::string help;
        if (result == SQLITE_AUTH)
            error = "BEGIN, START TRANSACTION, COMMIT, PRAGMA and ATTACH are not for a change", help = "remove them: a change is always made whole, or not at all";
        else if (sql.find("\\'") != std::string::npos)
            help = "in a text, write '' and not \\'";
        else if ((result & 0xFF) == SQLITE_CONSTRAINT)
            help = "this row is already there: DELETE it first, or write REPLACE INTO instead of INSERT INTO";
        return "line " + std::to_string(line) + ": " + error + (help.empty() ? "" : " (" + help + ")");
    }
    return {};
}

} // namespace

std::string clean(std::string_view text)
{
    if (text.starts_with("\xEF\xBB\xBF"))
        text.remove_prefix(3);
    std::string kept;
    kept.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i)
        if (text[i] != '\r')
            kept += text[i];
        else if (i + 1 == text.size() || text[i + 1] != '\n')
            kept += '\n';
    return kept;
}

void read_header(std::string_view sql, Change& change)
{
    change.title.clear();
    change.comment.clear();
    while (sql.starts_with("--"))
    {
        auto const end = std::min(sql.find('\n'), sql.size());
        auto const line = trim(sql.substr(2, end - 2));
        if (change.title.empty())
            change.title = line;
        else
            change.comment.append(change.comment.empty() ? "" : "\n").append(line);
        sql.remove_prefix(std::min(end + 1, sql.size()));
    }
    change.comment = trim(change.comment);
    if (change.title.empty())
        change.title = change.name;
}

fs::path custom_database(fs::path const& database)
{
    return database.parent_path() / "custom.db";
}

cm::expected<std::vector<Change>, std::string> list_changes(fs::path const& custom, std::string_view kind)
{
    std::vector<Change> changes;
    if (!is_there(custom))
        return changes;
    Base base;
    if (auto opened = open(base, custom, false); !opened)
        return cm::unexpected(opened.error());
    if (!base.run("SELECT name, title, comment, sql, position, active, origin, changed, error FROM change WHERE kind = ? ORDER BY position, name", {kind},
            [&](sqlite3_stmt* row) {
                changes.push_back({.name = text_of(row, 0), .title = text_of(row, 1), .comment = text_of(row, 2), .sql = text_of(row, 3),
                    .position = sqlite3_column_int(row, 4), .active = sqlite3_column_int(row, 5) != 0, .origin = text_of(row, 6),
                    .changed = text_of(row, 7), .error = text_of(row, 8)});
            }))
        return cm::unexpected("The changes in " + utf8(custom) + " cannot be read: " + base.error() + ".");
    return changes;
}

cm::expected<void, std::string> put_change(fs::path const& custom, std::string_view kind, Change const& change)
{
    if (trim(change.name).empty())
        return cm::unexpected(std::string{"A change needs a name."});
    Base base;
    if (auto opened = open(base, custom, true); !opened)
        return opened;
    if (!base.run("INSERT INTO change (kind, name, title, comment, sql, position, active, origin, changed) VALUES (?, ?, ?, ?, ?, ?, ?, ?, datetime('now')) "
                  "ON CONFLICT (kind, name) DO UPDATE SET title = excluded.title, comment = excluded.comment, sql = excluded.sql, "
                  "position = excluded.position, active = excluded.active, origin = excluded.origin, changed = excluded.changed, error = ''",
            {kind, change.name, change.title.empty() ? change.name : change.title, change.comment, clean(change.sql), std::to_string(change.position),
                change.active ? "1" : "0", change.origin}))
        return cm::unexpected("The change " + change.name + " cannot be kept: " + base.error() + ".");
    return {};
}

cm::expected<void, std::string> set_active(fs::path const& custom, std::string_view kind, std::string_view name, bool active)
{
    Base base;
    if (is_there(custom))
    {
        if (auto opened = open(base, custom, false); !opened)
            return opened;
        if (!base.run("UPDATE change SET active = ? WHERE kind = ? AND name = ?", {active ? "1" : "0", kind, name}))
            return cm::unexpected("The change " + std::string{name} + " cannot be kept: " + base.error() + ".");
        if (sqlite3_changes(base.get()) > 0)
            return {};
    }
    return cm::unexpected("There is no change named " + std::string{name} + ".");
}

void set_damaged_aside(Options const& options)
{
    auto const custom = custom_database(options.database);
    if (!is_there(custom))
        return;
    {
        Base base;
        if (base.open(custom, SQLITE_OPEN_READWRITE) && base.text("PRAGMA quick_check(1)") == "ok")
            return;
        if (int const error = sqlite3_errcode(base.get()) & 0xFF; error != SQLITE_OK && error != SQLITE_DONE && error != SQLITE_NOTADB && error != SQLITE_CORRUPT)
            return; // it may be a good one, that cannot be read now
    }
    auto const kept = free_name(options.database.parent_path() / "custom.damaged.db");
    if (auto done = move_file(custom, kept); !done)
        return options.say(Level::problem, done.error());
    options.say(Level::problem, utf8(custom) + " is damaged: it is now " + utf8(kept.filename()) + ", and the files of custom/" + options.kind + " are imported again.");
}

cm::expected<void, std::string> import_files(Options const& options)
{
    auto const folder = options.database.parent_path() / "custom" / options.kind;
    std::error_code failure;
    std::vector<fs::path> files;
    for (fs::directory_iterator file{folder, failure}, end; !failure && file != end; file.increment(failure))
        if (std::error_code ignored; file->path().extension() == ".sql" && file->is_regular_file(ignored))
            files.push_back(file->path());
    if (failure && failure != std::errc::no_such_file_or_directory)
        options.say(Level::problem, "The folder " + utf8(folder) + " cannot be read: " + failure.message() + ".");
    if (files.empty())
        return {};
    std::ranges::sort(files);

    Base base;
    auto const custom = custom_database(options.database);
    if (auto opened = open(base, custom, true); !opened)
        return opened;
    struct Known
    {
        std::string sql, imported;
    };
    struct NoCase
    {
        bool operator()(std::string const& a, std::string const& b) const { return sqlite3_stricmp(a.c_str(), b.c_str()) < 0; }
    };
    std::map<std::string, Known, NoCase> known;
    std::map<std::string, fs::path, NoCase> seen;
    if (!base.run("SELECT name, sql, imported FROM change WHERE kind = ?", {options.kind},
            [&](sqlite3_stmt* row) { known[text_of(row, 0)] = {text_of(row, 1), text_of(row, 2)}; }))
        return cm::unexpected("The changes in " + utf8(custom) + " cannot be read: " + base.error() + ".");

    for (auto const& file : files)
    {
        Change change;
        change.name = utf8(file.stem());
        if (auto const [other, first] = seen.emplace(change.name, file); !first)
        {
            options.say(Level::problem, utf8(file) + " is not used: " + utf8(other->second.filename()) + " has the same name.");
            continue;
        }
        std::ifstream in{file, std::ios::binary};
        std::string text{std::istreambuf_iterator<char>{in}, {}};
        if (!in)
        {
            options.say(Level::problem, utf8(file) + " cannot be read.");
            continue;
        }
        change.sql = clean(text);
        auto const hash = sha256_of(change.sql);
        auto const old = known.find(change.name);
        if (old != known.end() && old->second.imported == hash)
            continue;
        if (old == known.end())
        {
            auto const same = std::ranges::find_if(known, [&](auto const& one) { return trim(one.second.sql) == trim(change.sql); });
            if (same != known.end())
            {
                options.say(Level::info, utf8(file) + " is not used: it is the same as the change " + same->first + ".");
                continue;
            }
        }
        read_header(change.sql, change);
        if (!base.run("INSERT INTO change (kind, name, title, comment, sql, origin, changed, imported) VALUES (?, ?, ?, ?, ?, 'file', datetime('now'), ?) "
                      "ON CONFLICT (kind, name) DO UPDATE SET title = excluded.title, comment = excluded.comment, sql = excluded.sql, "
                      "origin = excluded.origin, changed = excluded.changed, imported = excluded.imported, error = ''",
                {options.kind, change.name, change.title, change.comment, change.sql, hash}))
            return cm::unexpected("The change " + change.name + " cannot be kept: " + base.error() + ".");
        known[change.name] = {change.sql, hash};
        options.say(Level::info, "The change " + change.name + (old == known.end() ? " was imported from " : " was imported again from ") + utf8(file) + ".");
    }
    return {};
}

namespace
{

cm::expected<std::map<std::string, std::string>, std::string> made_in(Base& base)
{
    std::map<std::string, std::string> made;
    auto const there = base.text("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'custom_change_made'");
    if (!there || (*there != "0" && !base.run("SELECT lower(name), sha256 FROM custom_change_made", {}, [&](sqlite3_stmt* row) { made[text_of(row, 0)] = text_of(row, 1); })))
        return cm::unexpected(base.error());
    return made;
}

std::string lower(std::string name)
{
    std::ranges::transform(name, name.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
    return name;
}

} // namespace

cm::expected<bool, std::string> has_undone_changes(Options const& options)
{
    auto const changes = list_changes(custom_database(options.database), options.kind);
    if (!changes)
        return cm::unexpected(changes.error());
    Base base;
    if (!base.open(options.database, SQLITE_OPEN_READWRITE))
        return cm::unexpected(utf8(options.database) + " cannot be used: " + base.error() + ".");
    auto const made = made_in(base);
    if (!made)
        return cm::unexpected(utf8(options.database) + " cannot be read: " + made.error() + ".");
    return std::ranges::any_of(*changes, [&](Change const& change) { return !change.active && made->contains(lower(change.name)); });
}

cm::expected<void, std::string> make_changes(Options const& options)
{
    auto const custom = custom_database(options.database);
    auto const changes = list_changes(custom, options.kind);
    if (!changes)
        return cm::unexpected(changes.error());
    if (changes->empty())
        return {};
    Base kept;
    if (auto opened = open(kept, custom, false); !opened)
        return opened;
    Base base;
    auto const wrong = [&] { return cm::unexpected(utf8(options.database) + " cannot be changed: " + base.error() + "."); };
    if (!base.open(options.database, SQLITE_OPEN_READWRITE) || (options.add_functions && !options.add_functions(base.get())))
        return wrong();
    auto const made = made_in(base);
    if (!made)
        return wrong();

    int count = 0;
    for (auto const& change : *changes)
    {
        auto const hash = sha256_of(change.sql);
        auto const old = made->find(lower(change.name));
        if (!change.active || (old != made->end() && old->second == hash))
            continue;
        if (!base.execute("BEGIN IMMEDIATE") || !base.execute(made_table))
            return wrong();
        sqlite3_set_authorizer(base.get(), allow, nullptr);
        auto error = run_script(base.get(), change.sql);
        sqlite3_set_authorizer(base.get(), nullptr, nullptr);
        if (error.empty() && (!base.run("INSERT INTO custom_change_made (name, sha256) VALUES (?, ?) ON CONFLICT (name) DO UPDATE SET sha256 = excluded.sha256", {change.name, hash})
                                 || !base.execute("COMMIT")))
            error = base.error();
        if (!error.empty())
        {
            static_cast<void>(base.execute("ROLLBACK")); // SQLite may have done it already
            options.say(Level::problem, "The change " + change.name + " was not made, " + error + ". The " + options.kind + " is as it was before it.");
        }
        else
            ++count;
        if (error != change.error && !kept.run("UPDATE change SET error = ? WHERE kind = ? AND name = ?", {error, options.kind, change.name}))
            return cm::unexpected("The changes in " + utf8(custom) + " cannot be written: " + kept.error() + ".");
    }
    if (count > 0)
        options.say(Level::info, std::to_string(count) + (count == 1 ? " change of yours was made in the " : " changes of yours were made in the ") + options.kind + ".");
    return {};
}

} // namespace cm::content
