// SPDX-License-Identifier: MIT
// A database connection: opening, prepared statements with bound parameters, transactions, backups.
//
// One class for the three engines: SQLite (a file), MySQL or MariaDB, and PostgreSQL (servers). The SQL is the same for
// all: `?1`, `?2`... or `?` parameters, "quoted" names, LOWER() to compare without case, upsert() instead of an engine's
// own. A condition is not a number (PostgreSQL): `WHERE ?1 = 1`, not `WHERE ?1`.
//
// Values always travel as bound parameters: SQL text is never built from data. Scripts without parameters
// (execute_script) are for the schema only.
//
//     auto statement = db.query("SELECT realm_id, name FROM realm WHERE realm_id = ?", realm_id);
//     if (!statement)
//         return cm::unexpected(statement.error());
//     while (true)
//     {
//         auto const row = statement->next();
//         if (!row)
//             return cm::unexpected(row.error());
//         if (!*row)
//             break;
//         use(statement->int64(0), statement->text(1));
//     }
//
// A Database and its statements belong to one thread at a time.
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/store/Error.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

struct sqlite3;
struct sqlite3_stmt;

namespace cm::store
{

namespace detail
{
class RemoteStatement;
class RemoteDatabase;
template <class T>
inline constexpr bool is_optional = false;
template <class T>
inline constexpr bool is_optional<std::optional<T>> = true;
template <class T>
inline constexpr bool unsupported = false;
} // namespace detail

enum class Engine : std::uint8_t
{
    sqlite,
    mysql,      // MySQL 8.0.16+ and MariaDB 10.5+
    postgresql, // PostgreSQL 15+, in a build that has libpq
};

[[nodiscard]] std::string_view to_string(Engine engine) noexcept;

// Whether this build can connect to PostgreSQL.
[[nodiscard]] bool has_postgresql() noexcept;

// Where a database of a server is.
struct ServerOptions
{
    Engine engine = Engine::mysql;
    std::string host = "127.0.0.1";
    std::uint16_t port = 3306;
    std::string user;
    std::string password;
    std::string database;
    std::chrono::milliseconds timeout{5000}; // of a connection, of a statement
    bool create_database = true; // false: a database that does not exist is an error (a source read, never made)
};

// "mysql://user:password@host:port/database" or "postgresql://..." (also "postgres://"), the characters : / @ % of the
// user and the password written %3A %2F %40 %25; port 3306 or 5432 when not given. Nothing when `text` is not one.
[[nodiscard]] std::optional<ServerOptions> parse_server_url(std::string_view text);
// The same, the password hidden: for the logs.
[[nodiscard]] std::string describe(ServerOptions const& options);

enum class ColumnKind : std::uint8_t
{
    null,
    integer,
    real,
    text,
    blob,
};

class Statement
{
public:
    Statement(Statement&& other) noexcept;
    Statement& operator=(Statement&& other) noexcept;
    Statement(Statement const&) = delete;
    Statement& operator=(Statement const&) = delete;
    ~Statement();

    // Binds parameter `index` (1-based: ?1, ?2...). Text and blobs are copied.
    cm::expected<void, Error> bind(int index, std::int64_t value);
    cm::expected<void, Error> bind(int index, double value);
    cm::expected<void, Error> bind(int index, std::string_view value);
    cm::expected<void, Error> bind(int index, std::span<const std::uint8_t> value);
    cm::expected<void, Error> bind_null(int index);

    // Binds any supported value: integers (64-bit unsigned excepted), bool, enums, floating point, text, byte
    // blobs (span, array, vector of std::uint8_t), std::nullopt (null), std::optional of any of these.
    template <class T>
    cm::expected<void, Error> bind_value(int index, T const& value);

    // Binds every argument in order, from ?1.
    template <class... Args>
    cm::expected<void, Error> bind_all(Args const&... args);

    // Moves to the next row: true when one is available, false when there is none left.
    [[nodiscard]] cm::expected<bool, Error> next();
    // Runs a statement to its end; returns the number of rows it changed.
    cm::expected<int, Error> run();
    // Makes the statement ready to run again, with its parameters cleared.
    void reset() noexcept;

    // Columns of the current row, from 0. Views stay valid until the next call to next(), run() or reset().
    [[nodiscard]] int column_count() const noexcept;
    [[nodiscard]] ColumnKind kind(int column) const noexcept;
    [[nodiscard]] bool is_null(int column) const noexcept;
    [[nodiscard]] std::int64_t int64(int column) const noexcept;
    [[nodiscard]] std::optional<std::int64_t> optional_int64(int column) const noexcept;
    [[nodiscard]] double real(int column) const noexcept;
    [[nodiscard]] std::string_view text_view(int column) const noexcept;
    [[nodiscard]] std::string text(int column) const { return std::string{text_view(column)}; }
    [[nodiscard]] std::span<const std::uint8_t> blob(int column) const noexcept;

    // A blob of exactly N bytes, or nothing when the column holds anything else.
    template <std::size_t N>
    [[nodiscard]] std::optional<std::array<std::uint8_t, N>> fixed_blob(int column) const noexcept;

private:
    friend class Database;
    explicit Statement(sqlite3_stmt* stmt) noexcept;
    explicit Statement(std::unique_ptr<detail::RemoteStatement> remote) noexcept;
    [[nodiscard]] Error error_of(int code) const;

    sqlite3_stmt* m_stmt = nullptr;
    std::unique_ptr<detail::RemoteStatement> m_remote; // of a server; then m_stmt is null
};

// PRAGMA synchronous. In WAL mode, `full` syncs the WAL at every commit: a committed transaction survives a power
// cut. `normal` does not (only checkpoints sync): never for data that is acknowledged.
enum class Synchronous : std::uint8_t
{
    off = 0,
    normal = 1,
    full = 2,
    extra = 3,
};

struct OpenOptions
{
    bool create = true;         // create the file when it does not exist
    bool read_only = false;
    bool private_file = true;   // a file created here is readable and writable by its owner only (POSIX)
    std::chrono::milliseconds busy_timeout{5000}; // how long to wait for another connection's lock; 0: never wait
    // Page size of a new database, set before it turns to WAL (after that it cannot change). 0: SQLite's default
    // (4096). Ignored for an existing database, which keeps its own.
    int page_size = 0;
    // Set explicitly and read back on every writable file connection: a value that does not take is an error.
    Synchronous synchronous = Synchronous::full;
    std::int64_t cache_kib = 0; // page cache of this connection, in KiB; 0: SQLite's default (2 MiB)
    // Automatic checkpoint after a commit leaves this many WAL frames; -1: SQLite's default (1000); 0: never (the
    // program checkpoints itself, as store::Writer does).
    int wal_autocheckpoint = -1;
    char const* vfs = nullptr; // a registered VFS; nullptr: the default one
};

class Transaction;

class Database
{
public:
    // Opens a database file, creating it if allowed: WAL journal, foreign keys enforced, busy timeout, defensive
    // mode (no direct schema writes), double-quoted strings refused. A file that is not a database gives
    // ErrorKind::not_our_database.
    [[nodiscard]] static cm::expected<Database, Error> open(
        std::filesystem::path const& path, OpenOptions const& options = {});
    // Connects to a database of a server, made if it does not exist, the account may and the options allow it
    // (otherwise ErrorKind::cannot_open). A connection lost later is made again by itself.
    [[nodiscard]] static cm::expected<Database, Error> connect(ServerOptions const& options);
    // A private database in memory, gone when closed (tests).
    [[nodiscard]] static cm::expected<Database, Error> open_in_memory();

    Database(Database&& other) noexcept;
    Database& operator=(Database&& other) noexcept;
    Database(Database const&) = delete;
    Database& operator=(Database const&) = delete;
    ~Database();

    [[nodiscard]] Engine engine() const noexcept;
    // The file, empty in memory and on a server.
    [[nodiscard]] std::filesystem::path const& path() const noexcept { return m_path; }

    // Runs a script of statements without parameters: schema, migrations. Never with data in the text.
    cm::expected<void, Error> execute_script(std::string_view sql);

    [[nodiscard]] cm::expected<Statement, Error> prepare(std::string_view sql);

    // Prepares one statement and binds `args` to ?1, ?2...
    template <class... Args>
    [[nodiscard]] cm::expected<Statement, Error> query(std::string_view sql, Args const&... args);

    // Runs one statement with `args`; returns the number of rows it changed.
    template <class... Args>
    cm::expected<int, Error> exec(std::string_view sql, Args const&... args);

    // The first column of the first row, or nothing when there is no row or the value is null.
    template <class... Args>
    [[nodiscard]] cm::expected<std::optional<std::int64_t>, Error> scalar_int64(
        std::string_view sql, Args const&... args);

    // Writes a row, or changes the one that has these keys. `keys` and `values` are names of columns separated by
    // commas; `args` are their values, in this order.
    template <class... Args>
    cm::expected<int, Error> upsert(std::string_view table, std::string_view keys, std::string_view values, Args const&... args)
    {
        return exec(upsert_sql(engine(), table, keys, values), args...);
    }
    [[nodiscard]] static std::string upsert_sql(
        Engine engine, std::string_view table, std::string_view keys, std::string_view values);

    // The id the database gave to the last row written without one.
    [[nodiscard]] std::int64_t last_insert_id() const noexcept;
    // To call after writing rows with ids of their own in an auto_increment column (an import, a copy): the ids given
    // next go on after the highest. SQLite and MySQL see to it by themselves, PostgreSQL does not. Never goes back.
    cm::expected<void, Error> continue_ids(std::string_view table, std::string_view column);
    // The highest id an auto_increment column ever had, rows deleted since included; 0: none yet.
    [[nodiscard]] cm::expected<std::int64_t, Error> highest_id_given(std::string_view table, std::string_view column);
    [[nodiscard]] bool in_transaction() const noexcept;
    [[nodiscard]] cm::expected<bool, Error> table_exists(std::string_view name);

    // Starts a write transaction (BEGIN IMMEDIATE: takes the write lock now, so it cannot fail later for a lock).
    [[nodiscard]] cm::expected<Transaction, Error> begin();
    // Runs `body` (returning a cm::expected<T, Error>) in a transaction: committed when it succeeds, rolled back
    // when it fails.
    template <class F>
    auto transaction(F&& body) -> std::invoke_result_t<F&>;

    // Writes a consistent copy of the whole database to `target` (VACUUM INTO), which must not exist. The copy is
    // readable and writable by its owner only (POSIX), from its first byte.
    cm::expected<void, Error> backup_to(std::filesystem::path const& target);

    // Long work, such as a migration: on a server, statements run without the time limit of ServerOptions, and a
    // connection lost meanwhile is an error, never made again by itself (what the session held, a lock or a setting,
    // would be gone without a word). Nothing changes for SQLite.
    void set_long_work(bool on) noexcept;

    // A lock between the programs that use one server's database, by name, held until unlock() or the end of the
    // connection: false when another holds it longer than `wait`. SQLite: always true (a file has its own locks).
    [[nodiscard]] cm::expected<bool, Error> lock(std::string_view name, std::chrono::seconds wait);
    void unlock(std::string_view name) noexcept;

    // SQLite's raw handle (null on a server), for what this class does not cover. Do not close it.
    [[nodiscard]] sqlite3* handle() const noexcept { return m_db; }

private:
    Database(sqlite3* db, std::filesystem::path path) noexcept;
    explicit Database(std::shared_ptr<detail::RemoteDatabase> remote) noexcept;
    [[nodiscard]] cm::expected<void, Error> configure(OpenOptions const& options);
    [[nodiscard]] Error error_of(int code, std::string_view context) const;

    friend class Transaction;
    sqlite3* m_db = nullptr;
    std::shared_ptr<detail::RemoteDatabase> m_remote; // a server; then m_db is null
    std::filesystem::path m_path;
};

// A write transaction, rolled back when destroyed without commit(). The Database must stay where it is (not moved)
// while the transaction is open.
class Transaction
{
public:
    Transaction(Transaction&& other) noexcept : m_db(std::exchange(other.m_db, nullptr)) {}
    Transaction& operator=(Transaction&&) = delete;
    Transaction(Transaction const&) = delete;
    Transaction& operator=(Transaction const&) = delete;
    ~Transaction() { rollback(); }

    cm::expected<void, Error> commit();
    void rollback() noexcept;

private:
    friend class Database;
    explicit Transaction(Database& db) noexcept : m_db(&db) {}

    Database* m_db = nullptr;
};

// --- Templates ------------------------------------------------------------------------------------------------

template <class T>
cm::expected<void, Error> Statement::bind_value(int index, T const& value)
{
    if constexpr (std::is_same_v<T, bool>)
        return bind(index, std::int64_t{value ? 1 : 0});
    else if constexpr (std::is_enum_v<T>)
        return bind_value(index, static_cast<std::underlying_type_t<T>>(value));
    else if constexpr (std::is_integral_v<T>)
    {
        static_assert(sizeof(T) < sizeof(std::int64_t) || std::is_signed_v<T>,
            "SQLite integers are signed 64-bit: convert unsigned 64-bit values explicitly");
        return bind(index, static_cast<std::int64_t>(value));
    }
    else if constexpr (std::is_floating_point_v<T>)
        return bind(index, static_cast<double>(value));
    else if constexpr (std::is_same_v<T, std::nullopt_t> || std::is_same_v<T, std::nullptr_t>)
        return bind_null(index);
    else if constexpr (detail::is_optional<T>)
    {
        if (value)
            return bind_value(index, *value);
        return bind_null(index);
    }
    else if constexpr (std::is_convertible_v<T const&, std::string_view>)
        return bind(index, std::string_view{value});
    else if constexpr (std::is_convertible_v<T const&, std::span<const std::uint8_t>>)
        return bind(index, std::span<const std::uint8_t>{value});
    else
        static_assert(detail::unsupported<T>, "no SQLite type for this value");
}

template <class... Args>
cm::expected<void, Error> Statement::bind_all(Args const&... args)
{
    cm::expected<void, Error> result;
    if constexpr (sizeof...(Args) > 0)
    {
        int index = 0;
        // Stops at the first failure.
        (void)((result = bind_value(++index, args), result.has_value()) && ...);
    }
    return result;
}

template <std::size_t N>
std::optional<std::array<std::uint8_t, N>> Statement::fixed_blob(int column) const noexcept
{
    auto const bytes = blob(column);
    if (is_null(column) || bytes.size() != N)
        return std::nullopt;
    std::array<std::uint8_t, N> out{};
    std::copy(bytes.begin(), bytes.end(), out.begin());
    return out;
}

template <class... Args>
cm::expected<Statement, Error> Database::query(std::string_view sql, Args const&... args)
{
    auto statement = prepare(sql);
    if (!statement)
        return statement;
    if (auto const bound = statement->bind_all(args...); !bound)
        return cm::unexpected(bound.error());
    return statement;
}

template <class... Args>
cm::expected<int, Error> Database::exec(std::string_view sql, Args const&... args)
{
    auto statement = query(sql, args...);
    if (!statement)
        return cm::unexpected(std::move(statement).error());
    return statement->run();
}

template <class... Args>
cm::expected<std::optional<std::int64_t>, Error> Database::scalar_int64(std::string_view sql, Args const&... args)
{
    auto statement = query(sql, args...);
    if (!statement)
        return cm::unexpected(std::move(statement).error());
    auto const row = statement->next();
    if (!row)
        return cm::unexpected(row.error());
    if (!*row)
        return std::optional<std::int64_t>{};
    return statement->optional_int64(0);
}

template <class F>
auto Database::transaction(F&& body) -> std::invoke_result_t<F&>
{
    auto tx = begin();
    if (!tx)
        return cm::unexpected(std::move(tx).error());
    auto result = std::invoke(body);
    if (!result)
        return result; // rolled back by the destructor
    if (auto committed = tx->commit(); !committed)
        return cm::unexpected(std::move(committed).error());
    return result;
}

} // namespace cm::store
