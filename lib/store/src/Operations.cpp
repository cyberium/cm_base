// SPDX-License-Identifier: MIT
// The operations of a migration, run on a database. SQLite changes a table by making it again (new table, copy by
// column names, drop, rename: https://www.sqlite.org/lang_altertable.html), its indexes and its id counter kept. MySQL
// and PostgreSQL change it in place (ALTER TABLE), its constraints dropped and added again by their fixed names.
#include "TablesSql.h"
#include "Text.h"

#include <algorithm>
#include <map>
#include <set>

namespace cm::store::detail
{

namespace
{

Error failure(std::string message)
{
    return Error{ErrorKind::migration_failed, 0, std::move(message)};
}

cm::expected<void, Error> run(Database& db, std::string const& sql)
{
    return db.execute_script(sql);
}

template <class Each>
cm::expected<void, Error> each_row(Database& db, std::string_view sql, std::string_view argument, Each&& each)
{
    auto statement = db.query(sql, argument);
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

// The name a column had before the change.
std::string old_name(ChangeTable const& change, std::string const& now)
{
    for (auto const& [to, from] : change.renamed)
        if (to == now)
            return from;
    return now;
}

// --- SQLite ---

cm::expected<void, Error> rebuild(Database& db, Model const& before, Table const& old, ChangeTable const& change)
{
    auto const& table = change.table;
    // What this program does not know of the table would be lost: refused, with its name.
    std::vector<std::string> unknown;
    if (auto const read = each_row(db, "SELECT name FROM pragma_table_info(?1)", old.name,
            [&](Statement const& row) {
                if (old.column(row.text_view(0)) == nullptr)
                    unknown.push_back(row.text(0));
            });
        !read)
        return read;
    if (auto const read = each_row(db, "SELECT name FROM sqlite_schema WHERE type = 'trigger' AND tbl_name = ?1", old.name,
            [&](Statement const& row) { unknown.push_back("trigger " + row.text(0)); });
        !read)
        return read;
    if (!unknown.empty())
    {
        std::string names;
        for (auto const& name : unknown)
            names += (names.empty() ? "" : ", ") + name;
        return cm::unexpected(failure(concat("table ", old.name, " holds what this program does not know (", names,
            "): it would be lost when the table is made again. Remove it, then start again")));
    }
    std::int64_t counter = 0;
    if (auto const sequence = db.table_exists("sqlite_sequence"); sequence && *sequence)
    {
        auto const value = db.scalar_int64("SELECT seq FROM sqlite_sequence WHERE name = ?1", old.name);
        if (!value)
            return cm::unexpected(value.error());
        counter = value->value_or(0);
    }
    else if (!sequence)
        return cm::unexpected(sequence.error());

    auto const scratch = concat("_new_", table.name);
    if (auto const made = run(db, sqlite_create(table, scratch)); !made)
        return made;
    std::vector<std::string> to;
    std::vector<std::string> from;
    for (auto const& column : table.columns)
    {
        auto const source = old_name(change, column.name);
        if (old.column(source) == nullptr)
            continue; // new: its default
        to.push_back(sql_name(column.name));
        from.push_back(sql_name(source));
    }
    std::string to_list;
    std::string from_list;
    for (std::size_t i = 0; i < to.size(); ++i)
    {
        to_list += (i ? ", " : "") + to[i];
        from_list += (i ? ", " : "") + from[i];
    }
    if (auto const copied = run(db, concat("INSERT INTO ", sql_name(scratch), " (", to_list, ") SELECT ", from_list, " FROM ",
            sql_name(old.name)));
        !copied)
        return copied;
    if (auto const dropped = run(db, concat("DROP TABLE ", sql_name(old.name))); !dropped)
        return dropped;
    if (auto const renamed = run(db, concat("ALTER TABLE ", sql_name(scratch), " RENAME TO ", sql_name(table.name))); !renamed)
        return renamed;
    // Its indexes went with it.
    for (auto const& index : before.indexes)
    {
        if (index.table != old.name)
            continue;
        auto again = index;
        again.table = table.name;
        for (auto& column : again.columns)
            for (auto const& [now, was] : change.renamed)
                if (column == was)
                    column = now;
        if (auto const made = run(db, create_index_sql(Engine::sqlite, again)); !made)
            return made;
    }
    // An id is never given twice: the counter goes on from where it was.
    if (counter > 0 && std::ranges::any_of(table.columns, &Column::is_auto_increment))
    {
        auto const now = db.scalar_int64("SELECT seq FROM sqlite_sequence WHERE name = ?1", table.name);
        if (!now)
            return cm::unexpected(now.error());
        auto const keep = std::max(counter, now->value_or(0));
        if (auto const cleared = db.exec("DELETE FROM sqlite_sequence WHERE name = ?1", table.name); !cleared)
            return cm::unexpected(cleared.error());
        if (auto const set = db.exec("INSERT INTO sqlite_sequence (name, seq) VALUES (?1, ?2)", table.name, keep); !set)
            return cm::unexpected(set.error());
    }
    return {};
}

// Whether a constraint is in the list as it is.
bool in(std::vector<NamedConstraint> const& list, NamedConstraint const& wanted)
{
    return std::ranges::any_of(
        list, [&](NamedConstraint const& c) { return c.name == wanted.name && c.definition == wanted.definition; });
}

// A table whose columns have their new names, nothing else changed.
Table with_new_names(Table table, ChangeTable const& change)
{
    auto const rename = [&](std::string& name) {
        for (auto const& [to, from] : change.renamed)
            if (name == from)
            {
                name = to;
                return;
            }
    };
    auto const old_table = table.name;
    table.name = change.table.name;
    for (auto& column : table.columns)
    {
        rename(column.name);
        if (column.reference && column.reference->table == old_table) // to itself
        {
            column.reference->table = table.name;
            rename(column.reference->column);
        }
    }
    for (auto& column : table.key)
        rename(column);
    return table;
}

// --- MySQL ---

// Drops the constraints of `old` that `now` does not have as they are, alters the columns, adds the new constraints.
// Foreign keys first out, last in.
cm::expected<void, Error> alter_mysql(Database& db, Table const& old, ChangeTable const& change, std::string_view table_name)
{
    auto const& now = change.table;
    auto const before = named_constraints(Engine::mysql, old);
    auto const after = named_constraints(Engine::mysql, now);
    auto const name = sql_name(table_name);
    auto const alter = [&](std::vector<std::string> const& parts) -> cm::expected<void, Error> {
        if (parts.empty())
            return {};
        std::string sql = concat("ALTER TABLE ", name, " ");
        for (std::size_t i = 0; i < parts.size(); ++i)
            sql += (i ? ", " : "") + parts[i];
        return run(db, sql);
    };

    if (auto const off = run(db, "SET FOREIGN_KEY_CHECKS = 0"); !off)
        return off;
    auto result = [&]() -> cm::expected<void, Error> {
        std::vector<std::string> drops;
        for (auto const& constraint : before)
            if (constraint.kind == NamedConstraint::Kind::foreign_key && !in(after, constraint))
                drops.push_back(concat("DROP FOREIGN KEY ", sql_name(constraint.name)));
        if (auto const done = alter(drops); !done)
            return done;
        drops.clear();
        for (auto const& constraint : before)
        {
            if (constraint.kind == NamedConstraint::Kind::foreign_key || in(after, constraint))
                continue;
            drops.push_back(concat(constraint.kind == NamedConstraint::Kind::unique ? "DROP INDEX " : "DROP CONSTRAINT ",
                sql_name(constraint.name)));
        }
        if (auto const done = alter(drops); !done)
            return done;

        std::vector<std::string> columns;
        std::set<std::string, std::less<>> kept;
        for (auto const& column : now.columns)
        {
            auto const source = old_name(change, column.name);
            auto const* was = old.column(source);
            if (was == nullptr)
                continue;
            kept.insert(source);
            auto renamed = *was;
            renamed.name = column.name;
            if (source != column.name)
                columns.push_back(concat("CHANGE COLUMN ", sql_name(source), " ", mysql_column(column)));
            else if (mysql_column(renamed) != mysql_column(column))
                columns.push_back(concat("MODIFY COLUMN ", mysql_column(column)));
        }
        for (auto const& column : old.columns)
            if (!kept.contains(column.name))
                columns.push_back(concat("DROP COLUMN ", sql_name(column.name)));
        for (auto const& column : now.columns)
            if (old.column(old_name(change, column.name)) == nullptr)
                columns.push_back(concat("ADD COLUMN ", mysql_column(column)));
        // The key, when it changes (the old one spelled with the new names).
        if (auto const key = key_columns(now); key != key_columns(with_new_names(old, change)))
        {
            if (!key_columns(old).empty())
                columns.push_back("DROP PRIMARY KEY");
            if (!key.empty())
                columns.push_back(concat("ADD PRIMARY KEY (", key, ")"));
        }
        if (auto const done = alter(columns); !done)
            return done;

        std::vector<std::string> adds;
        for (auto const& constraint : after)
            if (constraint.kind != NamedConstraint::Kind::foreign_key && !in(before, constraint))
                adds.push_back(concat("ADD CONSTRAINT ", sql_name(constraint.name), " ", constraint.definition));
        if (auto const done = alter(adds); !done)
            return done;
        adds.clear();
        for (auto const& constraint : after)
            if (constraint.kind == NamedConstraint::Kind::foreign_key && !in(before, constraint))
                adds.push_back(concat("ADD CONSTRAINT ", sql_name(constraint.name), " ", constraint.definition));
        return alter(adds);
    }();
    if (auto const on = run(db, "SET FOREIGN_KEY_CHECKS = 1"); !on && result)
        result = on;
    return result;
}

// --- PostgreSQL ---

// The conversion of a column whose type changes. Without USING, PostgreSQL refuses what does not fit; an explicit cast to
// VARCHAR(n) would cut a text that is too long.
std::string postgresql_using(Column const& from, Column const& to)
{
    auto const name = sql_name(to.name);
    if (to.type == ColumnType::integer)
        return concat(" USING ", name, "::BIGINT");
    if (from.type == ColumnType::text && to.type == ColumnType::real)
        return concat(" USING ", name, "::DOUBLE PRECISION");
    if (from.type == ColumnType::text && to.type == ColumnType::blob)
        return concat(" USING convert_to(", name, ", 'UTF8')");
    if (from.type == ColumnType::blob && to.type == ColumnType::text)
        return concat(" USING convert_from(", name, ", 'UTF8')");
    return {};
}

// Gives the columns and the constraints their new names (the definitions follow by themselves, those of the other tables
// too), then drops the constraints that change, alters the columns, adds the new constraints. The table already has its
// new name.
cm::expected<void, Error> alter_postgresql(Database& db, Table const& old, ChangeTable const& change)
{
    auto const& now = change.table;
    auto const renamed = with_new_names(old, change);
    std::vector<std::string> parts;
    for (auto const& [to, from] : change.renamed)
        parts.push_back(concat("RENAME COLUMN ", sql_name(from), " TO ", sql_name(to)));
    auto const before = named_constraints(Engine::postgresql, renamed);
    auto const old_constraints = named_constraints(Engine::postgresql, old); // the same ones, in the same order
    for (std::size_t i = 0; i < before.size(); ++i)
        if (old_constraints[i].name != before[i].name)
            parts.push_back(concat("RENAME CONSTRAINT ", sql_name(old_constraints[i].name), " TO ", sql_name(before[i].name)));
    if (key_name(old) != key_name(renamed) && !key_columns(old).empty())
        parts.push_back(concat("RENAME CONSTRAINT ", sql_name(key_name(old)), " TO ", sql_name(key_name(renamed))));

    auto const after = named_constraints(Engine::postgresql, now);
    using Kind = NamedConstraint::Kind;
    for (bool const foreign : {true, false}) // foreign keys first out
        for (auto const& constraint : before)
            if ((constraint.kind == Kind::foreign_key) == foreign && !in(after, constraint))
                parts.push_back(concat("DROP CONSTRAINT ", sql_name(constraint.name)));
    bool const new_key = key_columns(renamed) != key_columns(now);
    if (new_key && !key_columns(renamed).empty())
        parts.push_back(concat("DROP CONSTRAINT ", sql_name(key_name(renamed))));

    for (auto const& was : renamed.columns)
    {
        auto const name = sql_name(was.name);
        auto const* column = now.column(was.name);
        if (column == nullptr)
        {
            parts.push_back(concat("DROP COLUMN ", name));
            continue;
        }
        auto const alter = concat("ALTER COLUMN ", name, " ");
        bool const new_type = postgresql_type(was) != postgresql_type(*column);
        auto const default_before = postgresql_default(was);
        auto const default_after = postgresql_default(*column);
        // The old default may have no meaning in the new type.
        if (!default_before.empty() && (new_type || default_after != default_before))
            parts.push_back(alter + "DROP DEFAULT");
        if (new_type)
            parts.push_back(concat(alter, "TYPE ", postgresql_type(*column), postgresql_using(was, *column)));
        if (!default_after.empty() && (new_type || default_after != default_before))
            parts.push_back(concat(alter, "SET DEFAULT ", default_after));
        if (was.is_nullable != column->is_nullable)
            parts.push_back(alter + (column->is_nullable ? "DROP NOT NULL" : "SET NOT NULL"));
    }
    for (auto const& column : now.columns)
        if (renamed.column(column.name) == nullptr)
            parts.push_back(concat("ADD COLUMN ", postgresql_column(column)));

    if (new_key && !key_columns(now).empty())
        parts.push_back(concat("ADD CONSTRAINT ", sql_name(key_name(now)), " PRIMARY KEY (", key_columns(now), ")"));
    for (bool const foreign : {false, true}) // last in
        for (auto const& constraint : after)
            if ((constraint.kind == Kind::foreign_key) == foreign && !in(before, constraint))
                parts.push_back(concat("ADD CONSTRAINT ", sql_name(constraint.name), " ", constraint.definition));

    // One by one, in this order (all in the migration's transaction).
    for (auto const& part : parts)
        if (auto const done = run(db, concat("ALTER TABLE ", sql_name(now.name), " ", part)); !done)
            return done;
    return {};
}

} // namespace

cm::expected<void, Error> execute(Database& db, Model const& before, Operation const& operation)
{
    bool const mysql = db.engine() == Engine::mysql;
    bool const postgresql = db.engine() == Engine::postgresql;
    return std::visit(
        [&](auto const& op) -> cm::expected<void, Error> {
            using T = std::decay_t<decltype(op)>;
            if constexpr (std::is_same_v<T, CreateTable>)
                return run(db, create_table_sql(db.engine(), op.table));
            else if constexpr (std::is_same_v<T, DropTable>)
                return run(db, concat("DROP TABLE ", sql_name(op.table)));
            else if constexpr (std::is_same_v<T, RenameTable>)
            {
                if (auto const renamed = run(db, concat("ALTER TABLE ", sql_name(op.from), " RENAME TO ", sql_name(op.to)));
                    !renamed || db.engine() == Engine::sqlite)
                    return renamed;
                // Its constraints carry the table's name: they change with it.
                auto const* old = before.table(op.from);
                if (old == nullptr)
                    return cm::unexpected(failure(concat("no table ", op.from)));
                ChangeTable change{*old, {}, ChangeTable::Shortcut::none, {}};
                change.table.name = op.to;
                if (postgresql)
                {
                    change.table = with_new_names(*old, change);
                    return alter_postgresql(db, *old, change);
                }
                return alter_mysql(db, *old, change, op.to);
            }
            else if constexpr (std::is_same_v<T, AddColumn>)
            {
                auto const* old = before.table(op.table);
                if (old == nullptr)
                    return cm::unexpected(failure(concat("no table ", op.table)));
                ChangeTable change{*old, {}, ChangeTable::Shortcut::none, {}};
                change.table.columns.push_back(op.column);
                if (mysql)
                    return alter_mysql(db, *old, change, op.table);
                if (postgresql)
                    return alter_postgresql(db, *old, change);
                // SQLite adds a column in place, but not a unique one.
                if (op.column.is_unique)
                    return rebuild(db, before, *old, change);
                return run(db, concat("ALTER TABLE ", sql_name(op.table), " ADD COLUMN ", sqlite_column_sql(op.column)));
            }
            else if constexpr (std::is_same_v<T, ChangeTable>)
            {
                auto const change = resolve(before, op);
                if (!change)
                    return cm::unexpected(failure(change.error()));
                auto const* old = before.table(change->table.name);
                if (old == nullptr)
                    return cm::unexpected(failure(concat("no table ", change->table.name)));
                if (postgresql)
                    return alter_postgresql(db, *old, *change);
                return mysql ? alter_mysql(db, *old, *change, old->name) : rebuild(db, before, *old, *change);
            }
            else if constexpr (std::is_same_v<T, CreateIndex>)
                return run(db, create_index_sql(db.engine(), op.index));
            else if constexpr (std::is_same_v<T, DropIndex>)
            {
                if (!mysql)
                    return run(db, concat("DROP INDEX ", sql_name(op.name)));
                auto const* index = before.index(op.name);
                auto const* table = index != nullptr ? before.table(index->table) : nullptr;
                if (table == nullptr)
                    return cm::unexpected(failure(concat("no index ", op.name)));
                // MySQL keeps an index a foreign key uses: the key goes first, and comes back with an index of its own.
                std::vector<NamedConstraint> keys;
                for (auto const& constraint : named_constraints(Engine::mysql, *table))
                {
                    if (constraint.kind != NamedConstraint::Kind::foreign_key)
                        continue;
                    auto const* column = table->column(constraint.name.substr(4 + table->name.size()));
                    if (column != nullptr && column->name == index->columns.front())
                        keys.push_back(constraint);
                }
                auto const name = sql_name(table->name);
                for (auto const& key : keys)
                    if (auto const dropped = run(db, concat("ALTER TABLE ", name, " DROP FOREIGN KEY ", sql_name(key.name)));
                        !dropped)
                        return dropped;
                if (auto const dropped = run(db, concat("DROP INDEX ", sql_name(op.name), " ON ", name)); !dropped)
                    return dropped;
                for (auto const& key : keys)
                    if (auto const added = run(db, concat("ALTER TABLE ", name, " ADD CONSTRAINT ", sql_name(key.name), " ",
                            key.definition));
                        !added)
                        return added;
                return {};
            }
            else if constexpr (std::is_same_v<T, Step>)
                return op.run(db);
            else if constexpr (std::is_same_v<T, RawSql>)
            {
                auto const& own = mysql ? op.mysql : op.postgresql;
                return run(db, db.engine() != Engine::sqlite && !own.empty() ? own : op.sqlite);
            }
        },
        operation);
}

} // namespace cm::store::detail
