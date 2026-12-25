// SPDX-License-Identifier: MIT
// The structure of a real database, as text: what the engine itself says of its tables (SQLite's pragmas, MySQL's
// information_schema, PostgreSQL's catalog). Two databases of one engine with the same structure give the same text.
#include <cm/store/Database.h>
#include <cm/store/Tables.h>

#include "Text.h"

#include <algorithm>
#include <map>
#include <vector>

namespace cm::store
{

namespace
{

bool left_out(std::string_view table)
{
    return table == "schema_version" || table.starts_with("backup_v") || table.starts_with("sqlite_");
}

template <class Each, class... Args>
cm::expected<void, Error> rows(Database& db, std::string_view sql, Each&& each, Args const&... args)
{
    auto statement = db.query(sql, args...);
    if (!statement)
        return cm::unexpected(std::move(statement).error());
    while (true)
    {
        auto const row = statement->next();
        if (!row)
            return cm::unexpected(row.error());
        if (!*row)
            return {};
        each(*statement);
    }
}

std::string field(Statement const& row, int column)
{
    return row.is_null(column) ? std::string{"<null>"} : row.text(column);
}

// The CHECK (...) parts of a CREATE TABLE, in order.
std::vector<std::string> checks_in(std::string_view sql)
{
    std::vector<std::string> out;
    std::size_t at = 0;
    while ((at = sql.find("CHECK (", at)) != std::string_view::npos)
    {
        auto const start = at + 6;
        int depth = 0;
        std::size_t end = start;
        bool quoted = false;
        for (; end < sql.size(); ++end)
        {
            char const c = sql[end];
            if (c == '\'')
                quoted = !quoted;
            else if (!quoted && c == '(')
                ++depth;
            else if (!quoted && c == ')' && --depth == 0)
                break;
        }
        out.emplace_back(sql.substr(start, end + 1 - start));
        at = end;
    }
    return out;
}

cm::expected<void, Error> sqlite_structure(Database& db, std::vector<std::string>& lines)
{
    std::vector<std::pair<std::string, std::string>> tables;
    if (auto const read = rows(db, "SELECT name, sql FROM sqlite_schema WHERE type = 'table' ORDER BY name",
            [&](Statement const& row) {
                if (!left_out(row.text_view(0)))
                    tables.emplace_back(row.text(0), row.text(1));
            });
        !read)
        return read;
    for (auto const& [table, sql] : tables)
    {
        auto const listed = rows(db, "SELECT strict, wr FROM pragma_table_list WHERE name = ?1 AND schema = 'main'",
            [&](Statement const& row) {
                lines.push_back(detail::concat(table, " table strict=", row.text(0), " without_rowid=", row.text(1),
                    " autoincrement=", sql.find("AUTOINCREMENT") != std::string::npos ? "1" : "0"));
            },
            table);
        if (!listed)
            return listed;
        if (auto const columns = rows(db, "SELECT cid, name, type, \"notnull\", dflt_value, pk FROM pragma_table_xinfo(?1)",
                [&](Statement const& row) {
                    lines.push_back(detail::concat(table, " column ", row.text(0), " ", row.text(1), " ", row.text(2),
                        " notnull=", row.text(3), " default=", field(row, 4), " pk=", row.text(5)));
                },
                table);
            !columns)
            return columns;
        for (auto const& check : checks_in(sql))
            lines.push_back(detail::concat(table, " check ", check));
        if (auto const keys = rows(db, "SELECT \"table\", \"from\", \"to\", on_delete FROM pragma_foreign_key_list(?1)",
                [&](Statement const& row) {
                    lines.push_back(detail::concat(table, " foreign key ", row.text(1), " -> ", row.text(0), ".",
                        row.text(2), " on delete ", row.text(3)));
                },
                table);
            !keys)
            return keys;
        std::vector<std::tuple<std::string, std::string, std::string>> indexes;
        if (auto const read_indexes = rows(db, "SELECT name, \"unique\", origin FROM pragma_index_list(?1)",
                [&](Statement const& row) { indexes.emplace_back(row.text(0), row.text(1), row.text(2)); }, table);
            !read_indexes)
            return read_indexes;
        for (auto const& [name, unique, origin] : indexes)
        {
            std::string columns;
            if (auto const read_columns = rows(db, "SELECT name FROM pragma_index_info(?1) ORDER BY seqno",
                    [&](Statement const& row) { columns += (columns.empty() ? "" : ", ") + field(row, 0); }, name);
                !read_columns)
                return read_columns;
            // Indexes SQLite makes for a key or UNIQUE have names of its own choosing.
            lines.push_back(detail::concat(table, " index ", origin == "c" ? name : origin, " unique=", unique, " (",
                columns, ")"));
        }
    }
    return {};
}

cm::expected<void, Error> mysql_structure(Database& db, std::vector<std::string>& lines)
{
    auto const keep = [](Statement const& row) { return !left_out(row.text_view(0)); };
    if (auto const read = rows(db,
            "SELECT table_name, engine, table_collation FROM information_schema.tables "
            "WHERE table_schema = DATABASE() AND table_type = 'BASE TABLE'",
            [&](Statement const& row) {
                if (keep(row))
                    lines.push_back(detail::concat(row.text(0), " table ", field(row, 1), " ", field(row, 2)));
            });
        !read)
        return read;
    if (auto const read = rows(db,
            "SELECT table_name, ordinal_position, column_name, column_type, is_nullable, column_default, extra "
            "FROM information_schema.columns WHERE table_schema = DATABASE()",
            [&](Statement const& row) {
                if (keep(row))
                    lines.push_back(detail::concat(row.text(0), " column ", row.text(1), " ", row.text(2), " ",
                        row.text(3), " nullable=", row.text(4), " default=", field(row, 5), " ", field(row, 6)));
            });
        !read)
        return read;
    std::map<std::string, std::string> indexes; // "table index name unique" -> columns
    if (auto const read = rows(db,
            "SELECT table_name, index_name, non_unique, column_name FROM information_schema.statistics "
            "WHERE table_schema = DATABASE() ORDER BY table_name, index_name, seq_in_index",
            [&](Statement const& row) {
                if (!keep(row))
                    return;
                auto& columns = indexes[detail::concat(row.text(0), " index ", row.text(1), " unique=",
                    row.int64(2) == 0 ? "1" : "0")];
                columns += (columns.empty() ? "" : ", ") + row.text(3);
            });
        !read)
        return read;
    for (auto const& [index, columns] : indexes)
        lines.push_back(detail::concat(index, " (", columns, ")"));
    // MariaDB names a check within its table (and a backup copy keeps the names): its check_constraints says the table.
    // MySQL names it within the database, and its check_constraints has no table.
    auto const check = [&](Statement const& row) {
        if (keep(row))
            lines.push_back(detail::concat(row.text(0), " check ", row.text(1), " ", row.text(2)));
    };
    auto const mariadb = rows(db,
        "SELECT table_name, constraint_name, check_clause FROM information_schema.check_constraints "
        "WHERE constraint_schema = DATABASE()",
        check);
    if (!mariadb)
    {
        lines.erase(std::remove_if(lines.begin(), lines.end(),
                        [](std::string const& line) { return line.find(" check ") != std::string::npos; }),
            lines.end());
        if (auto const read = rows(db,
                "SELECT tc.table_name, cc.constraint_name, cc.check_clause FROM information_schema.table_constraints tc "
                "JOIN information_schema.check_constraints cc ON cc.constraint_schema = tc.constraint_schema "
                "AND cc.constraint_name = tc.constraint_name WHERE tc.constraint_schema = DATABASE() "
                "AND tc.constraint_type = 'CHECK'",
                check);
            !read)
            return read;
    }
    return rows(db,
        "SELECT rc.table_name, rc.constraint_name, k.column_name, k.referenced_table_name, k.referenced_column_name, "
        "rc.delete_rule FROM information_schema.referential_constraints rc JOIN information_schema.key_column_usage k "
        "ON k.constraint_schema = rc.constraint_schema AND k.constraint_name = rc.constraint_name "
        "AND k.table_name = rc.table_name WHERE rc.constraint_schema = DATABASE()",
        [&](Statement const& row) {
            if (keep(row))
                lines.push_back(detail::concat(row.text(0), " foreign key ", row.text(1), " ", row.text(2), " -> ",
                    row.text(3), ".", row.text(4), " on delete ", row.text(5)));
        });
}

cm::expected<void, Error> postgresql_structure(Database& db, std::vector<std::string>& lines)
{
    // The backups are in schemas of their own. A column's place is counted: PostgreSQL keeps the number of a dropped one.
    auto const line = [&](Statement const& row) {
        if (!left_out(row.text_view(0)))
            lines.push_back(row.text(1));
    };
    if (auto const read = rows(db,
            "SELECT table_name, table_name || ' column ' || "
            "row_number() OVER (PARTITION BY table_name ORDER BY ordinal_position) || ' ' || column_name || ' ' || data_type || "
            "COALESCE('(' || character_maximum_length || ')', '') || ' nullable=' || is_nullable || ' default=' || "
            "COALESCE(column_default, '<null>') || ' identity=' || COALESCE(identity_generation, 'NO') "
            "FROM information_schema.columns WHERE table_schema = current_schema()",
            line);
        !read)
        return read;
    // Keys, unique, checks and foreign keys, by their names. (NOT NULL is with the columns; PostgreSQL 18 also lists it here.)
    if (auto const read = rows(db,
            "SELECT t.relname, t.relname || ' constraint ' || c.conname || ' ' || pg_get_constraintdef(c.oid) "
            "FROM pg_constraint c JOIN pg_class t ON t.oid = c.conrelid JOIN pg_namespace n ON n.oid = t.relnamespace "
            "WHERE n.nspname = current_schema() AND c.contype IN ('p', 'u', 'c', 'f')",
            line);
        !read)
        return read;
    return rows(db,
        "SELECT t.relname, t.relname || ' ' || pg_get_indexdef(i.indexrelid) "
        "FROM pg_index i JOIN pg_class t ON t.oid = i.indrelid JOIN pg_namespace n ON n.oid = t.relnamespace "
        "WHERE n.nspname = current_schema() AND NOT EXISTS (SELECT 1 FROM pg_constraint c WHERE c.conindid = i.indexrelid "
        "AND c.contype IN ('p', 'u'))",
        line);
}

} // namespace

cm::expected<std::string, Error> structure_of(Database& db)
{
    std::vector<std::string> lines;
    auto const read = db.engine() == Engine::mysql        ? mysql_structure(db, lines)
                      : db.engine() == Engine::postgresql ? postgresql_structure(db, lines)
                                                          : sqlite_structure(db, lines);
    if (!read)
        return cm::unexpected(read.error());
    std::ranges::sort(lines);
    std::string out;
    for (auto const& line : lines)
        out += line + "\n";
    return out;
}

} // namespace cm::store
