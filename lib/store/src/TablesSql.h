// SPDX-License-Identifier: MIT
// What Tables.cpp gives to the migrations: the SQL pieces of each engine, and the operations run on a database.
#pragma once

#include <cm/store/Database.h>
#include <cm/store/Tables.h>

#include <string>
#include <string_view>
#include <vector>

namespace cm::store::detail
{

// A constraint of a table of a server, by its fixed name: dropped and added again when the table changes.
struct NamedConstraint
{
    enum class Kind : std::uint8_t
    {
        unique,
        check,
        foreign_key,
    };
    Kind kind;
    std::string name;
    std::string definition; // "CHECK (...)", "UNIQUE (...)", "FOREIGN KEY (...) REFERENCES ..."
};

[[nodiscard]] std::string sql_name(std::string_view name); // "name", for SQL
[[nodiscard]] std::string mysql_column(Column const& column);
[[nodiscard]] std::string postgresql_type(Column const& column);
[[nodiscard]] std::string postgresql_column(Column const& column);
[[nodiscard]] std::string postgresql_default(Column const& column); // the value; empty: none
[[nodiscard]] std::vector<NamedConstraint> named_constraints(Engine engine, Table const& table); // but the primary key
[[nodiscard]] std::string key_name(Table const& table); // PostgreSQL: the constraint of the primary key
[[nodiscard]] std::string key_columns(Table const& table); // of the primary key, quoted; empty: none
[[nodiscard]] std::string sqlite_create(Table const& table, std::string_view name);
[[nodiscard]] std::string sqlite_column_sql(Column const& column);

// A shortcut of change_table made into the whole table as it becomes.
[[nodiscard]] cm::expected<ChangeTable, std::string> resolve(Model const& model, ChangeTable const& change);

// Runs an operation on a database whose structure is `before` (the model is not changed here).
[[nodiscard]] cm::expected<void, Error> execute(Database& db, Model const& before, Operation const& operation);

} // namespace cm::store::detail
