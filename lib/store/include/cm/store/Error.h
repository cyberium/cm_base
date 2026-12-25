// SPDX-License-Identifier: MIT
// Errors of the store: what went wrong, the engine's code behind it, and a message for the logs.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace cm::store
{

enum class ErrorKind : std::uint8_t
{
    cannot_open,      // the database file cannot be opened or created
    busy,             // another connection holds the lock longer than the busy timeout
    constraint,       // a UNIQUE, CHECK, NOT NULL or FOREIGN KEY constraint refused a write
    io,               // disk full, read-only file, I/O error, damaged file
    sql,              // malformed statement, missing table, misused call: a bug or a damaged schema
    schema_too_new,   // the database was migrated by a newer binary: refuse to use it
    not_our_database, // the file is not a database, or belongs to another program
    migration_failed, // a migration failed and was rolled back
    backup_failed,    // the backup before a migration could not be written
    invalid_setting,  // unknown setting, or a value of the wrong type or out of range
    migration_changed, // a migration already applied to the database is not the program's any more (checksum)
};

struct Error
{
    ErrorKind kind = ErrorKind::sql;
    // The engine's own code: SQLite's extended result code, MySQL's error number, PostgreSQL's SQLSTATE packed by its
    // driver; 0 when the error is ours.
    int sqlite_code = 0;
    std::string message;
};

[[nodiscard]] std::string_view to_string(ErrorKind kind) noexcept;

// "<kind>: <message>", for the logs.
[[nodiscard]] std::string describe(Error const& error);

} // namespace cm::store
