// SPDX-License-Identifier: MIT
// Tables described once, in C++, for SQLite, MySQL / MariaDB and PostgreSQL, and the operations a migration is made of.
//
//     Table account = table("account", {
//         integer("id").auto_increment(),
//         text("username", 32).unique().not_empty(),
//         integer("gm_level").between(0, 3).default_value(0),
//         integer("mute_until").nullable(),
//     });
//
// What each engine gets:
//              SQLite     MySQL           PostgreSQL
//   integer    INTEGER    BIGINT          BIGINT
//   real       REAL       DOUBLE          DOUBLE PRECISION
//   text(n)    TEXT       VARCHAR(n)      VARCHAR(n)
//   text()     TEXT       LONGTEXT        TEXT
//   blob(n)    BLOB       VARBINARY(n)    BYTEA
//   blob()     BLOB       LONGBLOB        BYTEA
//   Columns are NOT NULL unless nullable().
// - SQLite tables are STRICT; WITHOUT ROWID when the primary key is not one integer column. MySQL tables are InnoDB,
//   utf8mb4_bin (texts compare byte by byte, as in SQLite).
// - Checks (between, at_least, one_of, not_empty, a text's or blob's length) hold on every engine. On a server each has a
//   fixed name (ck_<table>_<column>, uq_<table>_<column>, fk_<table>_<column>), so that a change can drop and add it.
//
// Kept simple on purpose: what a check cannot say with these (a pattern, a case) is checked by the code that writes.
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/store/Error.h>

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace cm::store
{

class Database;
enum class Engine : std::uint8_t;

enum class ColumnType : std::uint8_t
{
    integer,
    real,
    text,
    blob,
};

enum class OnDelete : std::uint8_t
{
    restrict, // the referenced row cannot go while rows refer to it
    cascade,  // they go with it
    set_null, // they keep living, the reference emptied (the column must be nullable)
};

struct Reference
{
    std::string table;
    std::string column;
    OnDelete on_delete = OnDelete::restrict;
};

class Column
{
public:
    Column(std::string name, ColumnType type, std::uint32_t length = 0);

    Column& nullable();
    Column& default_value(std::int64_t value);
    Column& default_value(int value) { return default_value(std::int64_t{value}); }
    Column& default_value(double value);
    Column& default_value(std::string_view text); // a text (or blob, as text) default
    Column& default_value(char const* text) { return default_value(std::string_view{text}); }
    Column& between(std::int64_t min, std::int64_t max);
    Column& at_least(std::int64_t min);
    Column& one_of(std::initializer_list<std::string_view> texts);
    Column& not_empty();
    Column& exact_length(); // a blob (or text) of exactly its length
    Column& unique();
    Column& primary_key();     // the key, given by whoever writes the row
    Column& auto_increment();  // the key, numbered by the database; an id is never given twice
    Column& references(std::string table, std::string column, OnDelete on_delete = OnDelete::restrict);

    std::string name;
    ColumnType type;
    std::uint32_t length = 0; // text: characters, blob: bytes; 0: no limit
    bool is_nullable = false;
    std::optional<std::variant<std::int64_t, double, std::string>> default_;
    std::optional<std::int64_t> min;
    std::optional<std::int64_t> max;
    std::vector<std::string> allowed; // one_of
    bool is_not_empty = false;
    bool is_exact_length = false;
    bool is_unique = false;
    bool is_primary_key = false;
    bool is_auto_increment = false;
    std::optional<Reference> reference;
};

[[nodiscard]] Column integer(std::string name);
[[nodiscard]] Column real(std::string name);
[[nodiscard]] Column text(std::string name, std::uint32_t max_length = 0);
[[nodiscard]] Column blob(std::string name, std::uint32_t max_size = 0);

struct Table
{
    std::string name;
    std::vector<Column> columns;
    std::vector<std::string> key; // a primary key of several columns
    std::vector<std::string> checks; // checks of several columns, in SQL every engine reads ("a <> b")

    Table& primary_key(std::initializer_list<std::string_view> columns);
    Table& check(std::string sql);

    [[nodiscard]] Column const* column(std::string_view name) const noexcept;
};

[[nodiscard]] Table table(std::string name, std::vector<Column> columns);

struct Index
{
    std::string name; // unique in the database
    std::string table;
    std::vector<std::string> columns;
    bool unique = false;
};

[[nodiscard]] Index index(std::string name, std::string table, std::initializer_list<std::string_view> columns);
[[nodiscard]] Index unique_index(std::string name, std::string table, std::initializer_list<std::string_view> columns);

// The tables and indexes of a database, as its migrations leave them.
struct Model
{
    std::vector<Table> tables; // in order of creation
    std::vector<Index> indexes;

    [[nodiscard]] Table const* table(std::string_view name) const noexcept;
    [[nodiscard]] Index const* index(std::string_view name) const noexcept;
};

// --- Operations of a migration ---------------------------------------------------------------------------------

using StepFunction = std::function<cm::expected<void, Error>(Database& db)>;

struct CreateTable { Table table; };
struct DropTable { std::string table; };
struct RenameTable { std::string from; std::string to; };
struct AddColumn { std::string table; Column column; };
// The table as it becomes: its columns copied by name, `renamed` giving a column's old name ({new, old}). The
// shortcuts (change_column...) give only what changes; the migration takes the rest from the model.
struct ChangeTable
{
    enum class Shortcut : std::uint8_t
    {
        none,
        change_column, // table.columns[0] replaces the column of that name
        drop_column,   // `column` goes
        rename_column, // renamed[0]
    };
    Table table;
    std::vector<std::pair<std::string, std::string>> renamed;
    Shortcut shortcut = Shortcut::none;
    std::string column;
};
struct CreateIndex { Index index; };
struct DropIndex { std::string name; };
struct Step { StepFunction run; };
struct RawSql { std::string sqlite; std::string mysql; std::string postgresql; };

using Operation = std::variant<CreateTable, DropTable, RenameTable, AddColumn, ChangeTable, CreateIndex, DropIndex, Step,
    RawSql>;

[[nodiscard]] Operation create_table(Table table);
[[nodiscard]] Operation drop_table(std::string table);
[[nodiscard]] Operation rename_table(std::string from, std::string to);
// A column at the end of the table (its rows get the default: a new column has one, or is nullable).
[[nodiscard]] Operation add_column(std::string table, Column column);
// Any other change of a table: give it as it becomes. Columns keep their order; new ones go at the end.
[[nodiscard]] Operation change_table(Table table);
// Shortcuts of change_table, for the table as the earlier migrations left it.
[[nodiscard]] Operation change_column(std::string table, Column column);
[[nodiscard]] Operation drop_column(std::string table, std::string column);
[[nodiscard]] Operation rename_column(std::string table, std::string from, std::string to);
[[nodiscard]] Operation create_index(Index index);
[[nodiscard]] Operation drop_index(std::string name);
// Data, in code (in the migration's transaction, but on MySQL). Never changes the structure.
[[nodiscard]] Operation step(StepFunction run);
// The last resort: SQL for each engine (the first one where another is empty). Data only: the model does not see it.
[[nodiscard]] Operation sql(std::string sqlite, std::string mysql = {}, std::string postgresql = {});

// --- SQL -------------------------------------------------------------------------------------------------------

// CREATE TABLE of a table, for an engine.
[[nodiscard]] std::string create_table_sql(Engine engine, Table const& table);
[[nodiscard]] std::string create_index_sql(Engine engine, Index const& index);
// The whole model: its tables, then its indexes (what `db schema` shows).
[[nodiscard]] std::string create_sql(Engine engine, Model const& model);

// Applies an operation to the model, after checking that it fits (the table exists, the column does not...). The
// error says what is wrong, for the developer who wrote it.
[[nodiscard]] cm::expected<void, std::string> apply_to_model(Model& model, Operation const& operation);

// The structure of a real database, one line per column, key, index, check and foreign key, sorted: two databases of
// the same engine with the same structure give the same text. schema_version and backups are left out.
[[nodiscard]] cm::expected<std::string, Error> structure_of(Database& db);

} // namespace cm::store
