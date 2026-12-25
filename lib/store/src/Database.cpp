// SPDX-License-Identifier: MIT
#include <cm/store/Database.h>

#include "Remote.h"

#include "TablesSql.h"
#include "Text.h"

#include <sqlite3.h>

#include <climits>
#include <cstdint>
#include <limits>
#include <algorithm>
#include <charconv>
#include <system_error>
#include <thread>


namespace cm::store
{

namespace
{

// SQLITE_TRANSIENT without its C-style cast: SQLite copies the value before the bind returns.
sqlite3_destructor_type transient() noexcept
{
    return reinterpret_cast<sqlite3_destructor_type>( // NOLINT(performance-no-int-to-ptr): SQLite's own marker
        static_cast<std::intptr_t>(-1));
}

ErrorKind kind_of(int code) noexcept
{
    switch (code & 0xFF)
    {
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
        return ErrorKind::busy;
    case SQLITE_CONSTRAINT:
        return ErrorKind::constraint;
    case SQLITE_CANTOPEN:
        return ErrorKind::cannot_open;
    case SQLITE_NOTADB:
        return ErrorKind::not_our_database;
    case SQLITE_IOERR:
    case SQLITE_FULL:
    case SQLITE_READONLY:
    case SQLITE_CORRUPT:
    case SQLITE_PERM:
    case SQLITE_NOMEM:
    case SQLITE_PROTOCOL:
        return ErrorKind::io;
    default:
        return ErrorKind::sql;
    }
}

Error make_error(sqlite3* db, int code, std::string_view context)
{
    char const* message = db != nullptr ? sqlite3_errmsg(db) : sqlite3_errstr(code);
    return Error{kind_of(code), code, detail::concat(context, ": ", message != nullptr ? message : "?")};
}

int to_int_size(std::size_t size) noexcept
{
    return size > static_cast<std::size_t>(INT_MAX) ? -1 : static_cast<int>(size);
}

} // namespace

std::string_view to_string(ErrorKind kind) noexcept
{
    switch (kind)
    {
    case ErrorKind::cannot_open:
        return "cannot open";
    case ErrorKind::busy:
        return "busy";
    case ErrorKind::constraint:
        return "constraint";
    case ErrorKind::io:
        return "i/o";
    case ErrorKind::sql:
        return "sql";
    case ErrorKind::schema_too_new:
        return "schema too new";
    case ErrorKind::not_our_database:
        return "not our database";
    case ErrorKind::migration_failed:
        return "migration failed";
    case ErrorKind::backup_failed:
        return "backup failed";
    case ErrorKind::invalid_setting:
        return "invalid setting";
    case ErrorKind::migration_changed:
        return "migration changed";
    }
    return "unknown";
}

std::string describe(Error const& error)
{
    return detail::concat(to_string(error.kind), ": ", error.message);
}

std::string_view to_string(Engine engine) noexcept
{
    switch (engine)
    {
    case Engine::sqlite:
        return "SQLite";
    case Engine::mysql:
        return "MySQL";
    case Engine::postgresql:
        return "PostgreSQL";
    }
    return "unknown";
}

bool has_postgresql() noexcept
{
#ifdef CM_STORE_HAS_POSTGRESQL
    return true;
#else
    return false;
#endif
}

std::optional<ServerOptions> parse_server_url(std::string_view text)
{
    ServerOptions out;
    auto const scheme = [&](std::string_view prefix, Engine engine, std::uint16_t port) {
        if (!text.starts_with(prefix))
            return false;
        text.remove_prefix(prefix.size());
        out.engine = engine;
        out.port = port;
        return true;
    };
    if (!scheme("mysql://", Engine::mysql, 3306) && !scheme("postgresql://", Engine::postgresql, 5432) &&
        !scheme("postgres://", Engine::postgresql, 5432))
        return std::nullopt;
    auto const decode = [](std::string_view part) -> std::optional<std::string> {
        std::string plain;
        for (std::size_t i = 0; i < part.size(); ++i)
        {
            if (part[i] != '%')
            {
                plain.push_back(part[i]);
                continue;
            }
            unsigned value = 0;
            if (i + 2 >= part.size())
                return std::nullopt;
            auto const* const begin = part.data() + i + 1;
            if (auto const read = std::from_chars(begin, begin + 2, value, 16); read.ec != std::errc{} || read.ptr != begin + 2)
                return std::nullopt;
            plain.push_back(static_cast<char>(value));
            i += 2;
        }
        return plain;
    };
    auto const at = text.rfind('@');
    auto const slash = text.find('/', at == std::string_view::npos ? 0 : at);
    if (at == std::string_view::npos || slash == std::string_view::npos || slash + 1 == text.size() ||
        text.find('?', slash) != std::string_view::npos) // "?sslmode=...": no options here, and no such database name
        return std::nullopt;
    auto const account = text.substr(0, at);
    auto const colon = account.find(':');
    auto const user = decode(account.substr(0, colon));
    auto const password = colon == std::string_view::npos ? std::string{} : decode(account.substr(colon + 1));
    if (!user || user->empty() || !password)
        return std::nullopt;
    out.user = *user;
    out.password = *password;
    auto host = text.substr(at + 1, slash - at - 1);
    if (auto const port = host.rfind(':'); port != std::string_view::npos && !host.ends_with(']'))
    {
        auto const digits = host.substr(port + 1);
        auto const read = std::from_chars(digits.data(), digits.data() + digits.size(), out.port);
        if (read.ec != std::errc{} || read.ptr != digits.data() + digits.size() || out.port == 0)
            return std::nullopt;
        host = host.substr(0, port);
    }
    if (host.size() > 2 && host.front() == '[' && host.back() == ']')
        host = host.substr(1, host.size() - 2);
    if (host.empty())
        return std::nullopt;
    out.host = std::string{host};
    out.database = std::string{text.substr(slash + 1)};
    return out;
}

std::string describe(ServerOptions const& options)
{
    return detail::concat(options.engine == Engine::postgresql ? "postgresql://" : "mysql://", options.user, "@", options.host, ":", std::to_string(options.port), "/", options.database);
}

// --- Statement ------------------------------------------------------------------------------------------------

Statement::Statement(sqlite3_stmt* stmt) noexcept : m_stmt(stmt) {}

Statement::Statement(std::unique_ptr<detail::RemoteStatement> remote) noexcept : m_remote(std::move(remote)) {}

Statement::Statement(Statement&& other) noexcept
    : m_stmt(std::exchange(other.m_stmt, nullptr)), m_remote(std::move(other.m_remote))
{
}

Statement& Statement::operator=(Statement&& other) noexcept
{
    if (this != &other)
    {
        sqlite3_finalize(m_stmt);
        m_stmt = std::exchange(other.m_stmt, nullptr);
        m_remote = std::move(other.m_remote);
    }
    return *this;
}

Statement::~Statement()
{
    sqlite3_finalize(m_stmt);
}

Error Statement::error_of(int code) const
{
    char const* sql = sqlite3_sql(m_stmt);
    return make_error(sqlite3_db_handle(m_stmt), code, sql != nullptr ? sql : "statement");
}

cm::expected<void, Error> Statement::bind(int index, std::int64_t value)
{
    if (m_remote)
    {
        m_remote->bind(index, value);
        return {};
    }
    if (int const rc = sqlite3_bind_int64(m_stmt, index, value); rc != SQLITE_OK)
        return cm::unexpected(error_of(rc));
    return {};
}

cm::expected<void, Error> Statement::bind(int index, double value)
{
    if (m_remote)
    {
        m_remote->bind(index, value);
        return {};
    }
    if (int const rc = sqlite3_bind_double(m_stmt, index, value); rc != SQLITE_OK)
        return cm::unexpected(error_of(rc));
    return {};
}

cm::expected<void, Error> Statement::bind(int index, std::string_view value)
{
    if (m_remote)
    {
        m_remote->bind(index, value);
        return {};
    }
    // A null pointer would bind NULL: an empty text must stay an empty text.
    char const* data = value.data() != nullptr ? value.data() : "";
    if (int const rc = sqlite3_bind_text64(m_stmt, index, data, value.size(), transient(), SQLITE_UTF8);
        rc != SQLITE_OK)
        return cm::unexpected(error_of(rc));
    return {};
}

cm::expected<void, Error> Statement::bind(int index, std::span<const std::uint8_t> value)
{
    if (m_remote)
    {
        m_remote->bind(index, value);
        return {};
    }
    // Same for blobs: an empty blob is not NULL.
    int const rc = value.empty() ? sqlite3_bind_zeroblob(m_stmt, index, 0)
                                 : sqlite3_bind_blob64(m_stmt, index, value.data(), value.size(), transient());
    if (rc != SQLITE_OK)
        return cm::unexpected(error_of(rc));
    return {};
}

cm::expected<void, Error> Statement::bind_null(int index)
{
    if (m_remote)
    {
        m_remote->bind_null(index);
        return {};
    }
    if (int const rc = sqlite3_bind_null(m_stmt, index); rc != SQLITE_OK)
        return cm::unexpected(error_of(rc));
    return {};
}

cm::expected<bool, Error> Statement::next()
{
    if (m_remote)
        return m_remote->next();
    int const rc = sqlite3_step(m_stmt);
    if (rc == SQLITE_ROW)
        return true;
    if (rc == SQLITE_DONE)
        return false;
    auto error = error_of(rc);
    sqlite3_reset(m_stmt);
    return cm::unexpected(std::move(error));
}

cm::expected<int, Error> Statement::run()
{
    if (m_remote)
        return m_remote->run();
    while (true)
    {
        auto const row = next();
        if (!row)
            return cm::unexpected(row.error());
        if (!*row)
            break;
    }
    return sqlite3_changes(sqlite3_db_handle(m_stmt));
}

void Statement::reset() noexcept
{
    if (m_remote)
        return m_remote->reset();
    sqlite3_reset(m_stmt);
    sqlite3_clear_bindings(m_stmt);
}

int Statement::column_count() const noexcept
{
    if (m_remote)
        return m_remote->column_count();
    return sqlite3_column_count(m_stmt);
}

ColumnKind Statement::kind(int column) const noexcept
{
    if (m_remote)
        return m_remote->kind(column);
    switch (sqlite3_column_type(m_stmt, column))
    {
    case SQLITE_INTEGER: return ColumnKind::integer;
    case SQLITE_FLOAT: return ColumnKind::real;
    case SQLITE_TEXT: return ColumnKind::text;
    case SQLITE_BLOB: return ColumnKind::blob;
    default: return ColumnKind::null;
    }
}

bool Statement::is_null(int column) const noexcept
{
    if (m_remote)
        return m_remote->kind(column) == ColumnKind::null;
    return sqlite3_column_type(m_stmt, column) == SQLITE_NULL;
}

std::int64_t Statement::int64(int column) const noexcept
{
    if (m_remote)
        return m_remote->int64(column);
    return sqlite3_column_int64(m_stmt, column);
}

std::optional<std::int64_t> Statement::optional_int64(int column) const noexcept
{
    if (is_null(column))
        return std::nullopt;
    return int64(column);
}

double Statement::real(int column) const noexcept
{
    if (m_remote)
        return m_remote->real(column);
    return sqlite3_column_double(m_stmt, column);
}

std::string_view Statement::text_view(int column) const noexcept
{
    if (m_remote)
        return m_remote->text(column);
    // Text first, then its size (the order SQLite documents).
    auto const* data = sqlite3_column_text(m_stmt, column);
    auto const size = sqlite3_column_bytes(m_stmt, column);
    if (data == nullptr || size <= 0)
        return {};
    return {reinterpret_cast<char const*>(data), static_cast<std::size_t>(size)};
}

std::span<const std::uint8_t> Statement::blob(int column) const noexcept
{
    if (m_remote)
        return m_remote->blob(column);
    auto const* data = sqlite3_column_blob(m_stmt, column);
    auto const size = sqlite3_column_bytes(m_stmt, column);
    if (data == nullptr || size <= 0)
        return {};
    return {static_cast<std::uint8_t const*>(data), static_cast<std::size_t>(size)};
}

// --- Database -------------------------------------------------------------------------------------------------

cm::expected<Database, Error> Database::open(std::filesystem::path const& path, OpenOptions const& options)
{
    std::error_code ec;
    bool const existed = std::filesystem::exists(path, ec);

    int flags = options.read_only ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE;
    if (options.create && !options.read_only)
        flags |= SQLITE_OPEN_CREATE;
    flags |= SQLITE_OPEN_EXRESCODE;

    sqlite3* raw = nullptr;
    int const rc = sqlite3_open_v2(path.string().c_str(), &raw, flags, options.vfs);
    Database db{raw, path}; // owns the handle even when the open failed
    if (rc != SQLITE_OK)
    {
        auto error = make_error(raw, rc, detail::concat("cannot open ", path.string()));
        error.kind = ErrorKind::cannot_open;
        return cm::unexpected(std::move(error));
    }
    if (!existed && options.private_file && !options.read_only)
    {
        // The file is still empty here: nothing was readable by others before this.
        std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
            std::filesystem::perm_options::replace, ec);
        if (ec)
            return cm::unexpected(Error{ErrorKind::io, 0,
                detail::concat("cannot restrict the permissions of ", path.string(), ": ", ec.message())});
    }
    if (auto const configured = db.configure(options); !configured)
        return cm::unexpected(configured.error());
    return db;
}

cm::expected<Database, Error> Database::open_in_memory()
{
    sqlite3* raw = nullptr;
    int const rc = sqlite3_open_v2(":memory:", &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_EXRESCODE, nullptr);
    Database db{raw, {}};
    if (rc != SQLITE_OK)
        return cm::unexpected(make_error(raw, rc, "cannot open a database in memory"));
    if (auto const configured = db.configure(OpenOptions{}); !configured)
        return cm::unexpected(configured.error());
    return db;
}

cm::expected<void, Error> Database::configure(OpenOptions const& options)
{
    sqlite3_extended_result_codes(m_db, 1);
    auto const timeout = options.busy_timeout.count();
    sqlite3_busy_timeout(m_db, timeout > INT_MAX ? INT_MAX : static_cast<int>(timeout));
    // Hardening: no direct writes to the schema, no double-quoted strings (a typo would silently become a string),
    // no SQL functions with side effects run from the schema itself.
    sqlite3_db_config(m_db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr);
    sqlite3_db_config(m_db, SQLITE_DBCONFIG_DQS_DDL, 0, nullptr);
    sqlite3_db_config(m_db, SQLITE_DBCONFIG_DQS_DML, 0, nullptr);
    sqlite3_db_config(m_db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);

    // Reading the schema makes SQLite read the file's header: a file that is not a database fails here.
    if (auto const read = scalar_int64("SELECT count(*) FROM sqlite_schema"); !read)
        return cm::unexpected(read.error());
    if (auto const fk = execute_script("PRAGMA foreign_keys = ON"); !fk)
        return fk;
    if (options.cache_kib > 0)
    {
        // A number we build ourselves, never data: the PRAGMA takes no bound parameter.
        if (auto const cache = execute_script(detail::concat("PRAGMA cache_size = -", std::to_string(options.cache_kib)));
            !cache)
            return cache;
    }
    if (!options.read_only && !m_path.empty())
    {
        if (options.page_size > 0)
        {
            if (options.page_size < 512 || options.page_size > 65536 ||
                (options.page_size & (options.page_size - 1)) != 0)
                return cm::unexpected(Error{ErrorKind::sql, 0, "the page size must be a power of two, 512 to 65536"});
            // Takes effect only while the file is empty: an existing database keeps its page size.
            if (auto const size = execute_script(detail::concat("PRAGMA page_size = ", std::to_string(options.page_size)));
                !size)
                return size;
        }
        // Switching a new file to WAL takes an exclusive lock without calling the busy handler: processes opening a
        // new database together get SQLITE_BUSY at once. Tried again until the busy timeout has passed.
        auto const deadline = std::chrono::steady_clock::now() + options.busy_timeout;
        while (true)
        {
            auto mode = query("PRAGMA journal_mode = WAL");
            if (!mode)
                return cm::unexpected(std::move(mode).error());
            auto const row = mode->next();
            if (!row && row.error().kind == ErrorKind::busy && std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            if (!row)
                return cm::unexpected(row.error());
            if (!*row || mode->text_view(0) != "wal")
                return cm::unexpected(Error{ErrorKind::io, 0,
                    detail::concat(m_path.string(), ": cannot switch to the WAL journal")});
            break;
        }

        // Set, then read back: SQLite ignores a PRAGMA it cannot honour without saying so.
        auto const wanted = static_cast<std::int64_t>(options.synchronous);
        if (auto const set = execute_script(detail::concat("PRAGMA synchronous = ", std::to_string(wanted))); !set)
            return set;
        auto const actual = scalar_int64("PRAGMA synchronous");
        if (!actual)
            return cm::unexpected(actual.error());
        if (actual->value_or(-1) != wanted)
            return cm::unexpected(Error{ErrorKind::io, 0,
                detail::concat(m_path.string(), ": PRAGMA synchronous did not take (",
                    std::to_string(actual->value_or(-1)), " instead of ", std::to_string(wanted), ")")});

        // Written to the disk itself, not to its cache. macOS: fsync() leaves the data in the drive's
        // cache; F_FULLFSYNC flushes it, which SQLite does with these two on (commits, then checkpoints). Linux:
        // SQLite has no F_FULLFSYNC and keeps fsync()/fdatasync(), which reach the disk. Windows: SQLite syncs with
        // FlushFileBuffers, which already flushes the drive's cache. Set everywhere (honoured on macOS only), read back.
        for (std::string_view const pragma : {"fullfsync", "checkpoint_fullfsync"})
        {
            if (auto const set = execute_script(detail::concat("PRAGMA ", pragma, " = 1")); !set)
                return set;
            auto const on = scalar_int64(detail::concat("PRAGMA ", pragma));
            if (!on)
                return cm::unexpected(on.error());
            if (on->value_or(0) != 1)
                return cm::unexpected(Error{ErrorKind::io, 0,
                    detail::concat(m_path.string(), ": PRAGMA ", pragma, " did not take")});
        }
    }
    if (options.wal_autocheckpoint >= 0)
        sqlite3_wal_autocheckpoint(m_db, options.wal_autocheckpoint);
    return {};
}

Database::Database(sqlite3* db, std::filesystem::path path) noexcept : m_db(db), m_path(std::move(path)) {}

Database::Database(std::shared_ptr<detail::RemoteDatabase> remote) noexcept : m_remote(std::move(remote)) {}

Database::Database(Database&& other) noexcept
    : m_db(std::exchange(other.m_db, nullptr)), m_remote(std::move(other.m_remote)), m_path(std::move(other.m_path))
{
}

cm::expected<Database, Error> Database::connect(ServerOptions const& options)
{
#ifdef CM_STORE_HAS_POSTGRESQL
    auto remote = options.engine == Engine::postgresql ? detail::connect_postgresql(options) : detail::connect_mysql(options);
#else
    if (options.engine == Engine::postgresql)
        return cm::unexpected(Error{ErrorKind::cannot_open, 0, "this build has no PostgreSQL support"});
    auto remote = detail::connect_mysql(options);
#endif
    if (!remote)
        return cm::unexpected(std::move(remote).error());
    return Database{std::move(*remote)};
}

Database& Database::operator=(Database&& other) noexcept
{
    if (this != &other)
    {
        sqlite3_close_v2(m_db);
        m_remote = std::move(other.m_remote);
        m_db = std::exchange(other.m_db, nullptr);
        m_path = std::move(other.m_path);
    }
    return *this;
}

Database::~Database()
{
    // close_v2: safe even if a statement outlives the database (it closes when the last one is finalised).
    sqlite3_close_v2(m_db);
}

Error Database::error_of(int code, std::string_view context) const
{
    return make_error(m_db, code, context);
}

namespace
{

// The first statement of a script, without its ';' nor the comments before it; `sql` is left at what follows.
std::string_view take_statement(std::string_view& sql)
{
    std::size_t start = 0;
    while (start < sql.size())
    {
        if (sql[start] == ' ' || sql[start] == '\n' || sql[start] == '\r' || sql[start] == '\t' || sql[start] == ';')
            ++start;
        else if (sql.substr(start).starts_with("--"))
            start = std::min(sql.find('\n', start), sql.size());
        else
            break;
    }
    sql.remove_prefix(start);
    char quote = 0;
    std::size_t end = 0;
    for (; end < sql.size(); ++end)
    {
        char const c = sql[end];
        if (quote != 0)
            quote = c == quote ? '\0' : quote;
        else if (c == '\'' || c == '"')
            quote = c;
        else if (sql.substr(end).starts_with("--"))
            end = std::min(sql.find('\n', end), sql.size()) - 1;
        else if (c == ';')
            break;
    }
    auto const statement = sql.substr(0, end);
    sql.remove_prefix(std::min(end + 1, sql.size()));
    return statement;
}

} // namespace

cm::expected<void, Error> Database::execute_script(std::string_view sql)
{
    if (m_remote)
    {
        while (true)
        {
            auto const statement = take_statement(sql);
            if (statement.empty())
                return {};
            if (auto const done = m_remote->execute(statement); !done)
                return done;
        }
    }
    while (!sql.empty())
    {
        sqlite3_stmt* raw = nullptr;
        char const* tail = nullptr;
        int const size = to_int_size(sql.size());
        if (size < 0)
            return cm::unexpected(Error{ErrorKind::sql, 0, "script too long"});
        // The size is given: no terminating NUL needed.
        int const rc = sqlite3_prepare_v2(m_db, sql.data(), size, &raw, &tail); // NOLINT(bugprone-suspicious-stringview-data-usage)
        if (rc != SQLITE_OK)
            return cm::unexpected(error_of(rc, sql.substr(0, 200)));
        Statement statement{raw};
        auto const used = tail != nullptr ? static_cast<std::size_t>(tail - sql.data()) : sql.size();
        sql.remove_prefix(used);
        if (raw == nullptr) // only blanks or comments were left
            break;
        if (auto const done = statement.run(); !done)
            return cm::unexpected(done.error());
    }
    return {};
}

cm::expected<Statement, Error> Database::prepare(std::string_view sql)
{
    if (m_remote)
    {
        auto prepared = m_remote->prepare(sql);
        if (!prepared)
            return cm::unexpected(std::move(prepared).error());
        return Statement{std::move(*prepared)};
    }
    int const size = to_int_size(sql.size());
    if (size < 0)
        return cm::unexpected(Error{ErrorKind::sql, 0, "statement too long"});
    sqlite3_stmt* raw = nullptr;
    char const* tail = nullptr;
    int const rc = sqlite3_prepare_v3(m_db, sql.data(), size, 0, &raw, &tail); // NOLINT(bugprone-suspicious-stringview-data-usage)
    Statement statement{raw};
    if (rc != SQLITE_OK)
        return cm::unexpected(error_of(rc, sql));
    if (raw == nullptr)
        return cm::unexpected(Error{ErrorKind::sql, 0, "empty statement"});
    // One statement only: anything after it (but blanks) is refused rather than silently ignored.
    if (tail != nullptr)
    {
        std::string_view const rest{tail, static_cast<std::size_t>(sql.data() + sql.size() - tail)};
        if (rest.find_first_not_of(" \t\r\n;") != std::string_view::npos)
            return cm::unexpected(Error{ErrorKind::sql, 0, detail::concat("more than one statement: ", sql)});
    }
    return statement;
}

std::int64_t Database::last_insert_id() const noexcept
{
    if (m_remote)
        return m_remote->last_insert_id();
    return sqlite3_last_insert_rowid(m_db);
}

cm::expected<void, Error> Database::continue_ids(std::string_view table, std::string_view column)
{
    if (engine() != Engine::postgresql)
        return {};
    auto const quoted_table = detail::sql_name(table);
    auto const done = scalar_int64(
        detail::concat("SELECT setval(s, GREATEST((SELECT max(", detail::sql_name(column), ") FROM ", quoted_table,
            "), pg_sequence_last_value(s))) FROM (SELECT pg_get_serial_sequence(?1, ?2)::regclass AS s) ids"),
        quoted_table, column);
    if (!done)
        return cm::unexpected(done.error());
    return {};
}

cm::expected<std::int64_t, Error> Database::highest_id_given(std::string_view table, std::string_view column)
{
    cm::expected<std::optional<std::int64_t>, Error> given;
    switch (engine())
    {
    case Engine::sqlite:
    {
        auto const counters = table_exists("sqlite_sequence"); // made with the first such table
        if (!counters)
            return cm::unexpected(counters.error());
        if (*counters)
            given = scalar_int64("SELECT seq FROM sqlite_sequence WHERE name = ?1", table);
        break;
    }
    case Engine::mysql:
        // MySQL 8 keeps this number for a day unless told otherwise; MariaDB has no such cache, and refuses the variable.
        (void)execute_script("SET SESSION information_schema_stats_expiry = 0");
        given = scalar_int64("SELECT auto_increment - 1 FROM information_schema.tables WHERE table_schema = DATABASE() "
                             "AND table_name = ?1",
            table);
        break;
    case Engine::postgresql:
        given = scalar_int64("SELECT pg_sequence_last_value(pg_get_serial_sequence(?1, ?2)::regclass)",
            detail::sql_name(table), column);
        break;
    }
    if (!given)
        return cm::unexpected(given.error());
    // The rows too: PostgreSQL's counter does not know the ids it did not give.
    auto const highest =
        scalar_int64(detail::concat("SELECT max(", detail::sql_name(column), ") FROM ", detail::sql_name(table)));
    if (!highest)
        return cm::unexpected(highest.error());
    return std::max(given->value_or(0), highest->value_or(0));
}

Engine Database::engine() const noexcept
{
    return m_remote ? m_remote->engine() : Engine::sqlite;
}

bool Database::in_transaction() const noexcept
{
    if (m_remote)
        return m_remote->in_transaction();
    return sqlite3_get_autocommit(m_db) == 0;
}

cm::expected<bool, Error> Database::table_exists(std::string_view name)
{
    std::string_view sql = "SELECT 1 FROM sqlite_schema WHERE type = 'table' AND name = ?1";
    if (engine() == Engine::mysql)
        sql = "SELECT 1 FROM information_schema.tables WHERE table_schema = DATABASE() AND table_name = ?1";
    else if (engine() == Engine::postgresql)
        sql = "SELECT 1 FROM information_schema.tables WHERE table_schema = current_schema() AND table_name = ?1";
    auto const found = scalar_int64(sql, name);
    if (!found)
        return cm::unexpected(found.error());
    return found->has_value();
}

cm::expected<Transaction, Error> Database::begin()
{
    if (in_transaction())
        return cm::unexpected(Error{ErrorKind::sql, 0, "a transaction is already open"});
    if (m_remote)
    {
        if (auto const begun = m_remote->begin(); !begun)
            return cm::unexpected(begun.error());
        return Transaction{*this};
    }
    if (auto const begun = execute_script("BEGIN IMMEDIATE"); !begun)
        return cm::unexpected(begun.error());
    return Transaction{*this};
}

std::string Database::upsert_sql(Engine engine, std::string_view table, std::string_view keys, std::string_view values)
{
    std::string marks;
    std::string changes;
    auto const each = [](std::string_view names, auto&& use) {
        while (!names.empty())
        {
            auto const end = std::min(names.find(','), names.size());
            auto name = names.substr(0, end);
            names.remove_prefix(std::min(end + 1, names.size()));
            while (name.starts_with(' '))
                name.remove_prefix(1);
            use(std::string{name});
        }
    };
    each(keys, [&](std::string const&) { marks += marks.empty() ? "?" : ", ?"; });
    each(values, [&](std::string const& name) {
        marks += ", ?";
        changes += (changes.empty() ? "" : ", ") + name +
                   (engine == Engine::mysql ? " = VALUES(" + name + ")" : " = excluded." + name);
    });
    auto out = detail::concat("INSERT INTO ", table, " (", keys, ", ", values, ") VALUES (", marks, ") ");
    return out + (engine == Engine::mysql ? "ON DUPLICATE KEY UPDATE " + changes
                                          : detail::concat("ON CONFLICT (", keys, ") DO UPDATE SET ", changes));
}

cm::expected<void, Error> Database::backup_to(std::filesystem::path const& target)
{
    if (m_remote)
        return cm::unexpected(Error{ErrorKind::backup_failed, 0, "a file backup is for SQLite only"});
    std::error_code ec;
    if (std::filesystem::exists(target, ec))
        return cm::unexpected(
            Error{ErrorKind::backup_failed, 0, detail::concat(target.string(), " already exists")});
    // Made in a folder that only its owner may enter, then put in its place, whole. (An empty private file for VACUUM INTO to
    // fill would do, but the SQLite of macOS refuses it.)
    auto folder = target;
    folder += ".making";
    std::filesystem::remove_all(folder, ec); // left by a crash
    auto const failed = [&](std::string text) {
        std::error_code ignored;
        std::filesystem::remove_all(folder, ignored);
        return cm::unexpected(Error{ErrorKind::backup_failed, 0, std::move(text)});
    };
    if (!std::filesystem::create_directory(folder, ec))
        return failed(detail::concat("cannot create ", folder.string(), ": ", ec.message()));
    using std::filesystem::perms;
    std::filesystem::permissions(folder, perms::owner_all, ec);
    if (ec)
        return failed(detail::concat("cannot protect ", folder.string(), ": ", ec.message()));
    auto const copy = folder / "copy.db";
    if (auto const done = exec("VACUUM INTO ?1", copy.string()); !done)
        return failed(done.error().message);
    std::filesystem::permissions(copy, perms::owner_read | perms::owner_write, ec);
    if (!ec)
        std::filesystem::rename(copy, target, ec);
    if (ec)
        return failed(detail::concat("cannot make ", target.string(), ": ", ec.message()));
    std::filesystem::remove_all(folder, ec);
    return {};
}

void Database::set_long_work(bool on) noexcept
{
    if (m_remote)
        m_remote->set_long_work(on);
}

cm::expected<bool, Error> Database::lock(std::string_view name, std::chrono::seconds wait)
{
    if (engine() == Engine::sqlite)
        return true;
    if (engine() == Engine::mysql)
    {
        // Its names are the server's: the database is part of it.
        auto const got = scalar_int64("SELECT GET_LOCK(CONCAT(?1, '_', MD5(DATABASE())), ?2)", name, wait.count());
        if (!got)
            return cm::unexpected(got.error());
        return got->value_or(0) == 1;
    }
    auto const deadline = std::chrono::steady_clock::now() + wait;
    while (true)
    {
        auto const got = scalar_int64("SELECT pg_try_advisory_lock(hashtextextended(?1, 0))", name);
        if (!got)
            return cm::unexpected(got.error());
        if (got->value_or(0) == 1)
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
    }
}

void Database::unlock(std::string_view name) noexcept
{
    if (engine() == Engine::mysql)
        (void)scalar_int64("SELECT RELEASE_LOCK(CONCAT(?1, '_', MD5(DATABASE())))", name);
    else if (engine() == Engine::postgresql)
        (void)scalar_int64("SELECT pg_advisory_unlock(hashtextextended(?1, 0))", name);
}

// --- Transaction ----------------------------------------------------------------------------------------------

cm::expected<void, Error> Transaction::commit()
{
    if (m_db == nullptr)
        return cm::unexpected(Error{ErrorKind::sql, 0, "the transaction is already closed"});
    auto const done = m_db->m_remote ? m_db->m_remote->commit() : m_db->execute_script("COMMIT");
    if (!done)
    {
        rollback();
        return done;
    }
    m_db = nullptr;
    return {};
}

void Transaction::rollback() noexcept
{
    if (m_db == nullptr)
        return;
    // The transaction may already be gone (SQLite rolls back by itself on some errors).
    if (m_db->m_remote)
    {
        if (m_db->in_transaction())
            m_db->m_remote->rollback();
    }
    else if (m_db->in_transaction())
        sqlite3_exec(m_db->handle(), "ROLLBACK", nullptr, nullptr, nullptr);
    m_db = nullptr;
}

} // namespace cm::store
