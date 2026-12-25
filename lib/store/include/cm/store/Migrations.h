// SPDX-License-Identifier: MIT
// Numbered migrations embedded in the binary, applied at start-up.
//
// A program's schema is a list of migrations numbered 1, 2, 3... with no gap, each a list of operations
// (cm/store/Tables.h). migrate() brings a database to the last one, a new one included (it gets them all):
// - a new (empty) database gets every migration, and is marked as the program's (PRAGMA application_id);
// - an existing database is first backed up next to its file (VACUUM INTO "<name>.backup-v<from>-<UTC time>.db"),
//   then gets the migrations it lacks;
// - each migration runs in its own transaction, with foreign keys checked before it commits: a failed one is rolled
//   back and leaves the database at the previous number;
// - a database newer than the binary (a number above the last migration) is refused, never touched;
// - a database of another program, or with tables but no schema_version, is refused.
//
// MySQL commits each change of structure by itself: the tables are copied inside the database first, and a migration that
// fails leaves the database marked, so that no program uses it half changed.
//
// PostgreSQL undoes a change of structure: as SQLite, one transaction per migration. The tables are copied first, in a
// schema of their own (backup_v<from>).
//
// The store keeps the number in its own table, created with the first migration:
//     schema_version(id = 1, version, binary_version, updated_at)
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/store/Database.h>
#include <cm/store/Error.h>
#include <cm/store/Tables.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cm::store
{

// One version of the database: what changes, in order (cm/store/Tables.h). A version that was released is never
// edited: a change is a new version.
struct Migration
{
    std::uint32_t number = 0;
    std::string name; // what it does, for the logs
    std::vector<Operation> operations;
};

struct Schema
{
    std::uint32_t application_id = 0; // marks the program's databases (PRAGMA application_id, or a column of schema_version); not 0
    std::vector<Migration> migrations;
};

struct MigrationOptions
{
    std::string_view binary_version; // recorded in schema_version
    std::int64_t now = 0;            // Unix time: schema_version.updated_at and the backup's name
    bool backup = true;              // back up an existing database before migrating it (not one in memory)
};

struct MigrationReport
{
    std::uint32_t from = 0; // 0: the database was new
    std::uint32_t to = 0;
    std::optional<std::filesystem::path> backup; // SQLite: the file
    std::string backup_tables; // a server: what comes before the names of the tables copied, inside the database
};

// The database's schema number: 0 when it has no schema_version table yet.
[[nodiscard]] cm::expected<std::uint32_t, Error> schema_version(Database& db);

// The last migration's number, 0 for an empty list.
[[nodiscard]] std::uint32_t latest_version(Schema const& schema) noexcept;

// The tables and indexes the migrations describe, up to `version` (all of them without). An error names the first
// operation that does not fit (a table that does not exist...), and its migration: a mistake of the program.
[[nodiscard]] cm::expected<Model, std::string> model_of(Schema const& schema, std::optional<std::uint32_t> version = {});

// Brings the database to the schema's last migration (see the top of this file).
[[nodiscard]] cm::expected<MigrationReport, Error> migrate(
    Database& db, Schema const& schema, MigrationOptions const& options);

} // namespace cm::store
