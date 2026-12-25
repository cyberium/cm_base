// SPDX-License-Identifier: MIT
// The PostgreSQL driver, on libpq.
//
// The same promises as Mysql.cpp: every exchange is waited for with a limit; a connection lost between two statements is
// made again by itself, one lost inside a transaction fails the transaction; a write whose answer was lost is never sent
// twice.
//
// What PostgreSQL does otherwise, and is hidden here:
// - a statement that fails inside a transaction spoils all of it. Each write there gets a savepoint, so that a refused
//   one undoes itself only, as in SQLite and MySQL;
// - the COMMIT of a spoilt transaction "succeeds" by rolling back: it is an error here;
// - its error details quote whole rows (a verifier, a secret): they are left out of our messages.
#include "Remote.h"

#include <libpq-fe.h>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <poll.h>
#endif

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <chrono>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace cm::store::detail
{

namespace
{

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

constexpr auto idle_before_ping = std::chrono::seconds{10};
constexpr auto long_work_limit = std::chrono::hours{24}; // a statement of long work: only a dead connection stops it
constexpr auto answer_margin = std::chrono::seconds{2};  // the server stops a statement first (statement_timeout)

// Types of the protocol: fixed numbers of PostgreSQL (src/include/catalog/pg_type.dat).
constexpr Oid type_bool = 16;
constexpr Oid type_bytea = 17;
constexpr Oid type_int8 = 20;
constexpr Oid type_int2 = 21;
constexpr Oid type_int4 = 23;
constexpr Oid type_text = 25;
constexpr Oid type_oid = 26;
constexpr Oid type_float4 = 700;
constexpr Oid type_float8 = 701;
constexpr Oid type_numeric = 1700;

struct ResultDeleter
{
    void operator()(PGresult* result) const noexcept { PQclear(result); }
};
using Result = std::unique_ptr<PGresult, ResultDeleter>;

struct LinkDeleter
{
    void operator()(PGconn* link) const noexcept { PQfinish(link); }
};
using Link = std::unique_ptr<PGconn, LinkDeleter>;

// "23505" as a number (base 36: it fits an int).
constexpr int packed(std::string_view state) noexcept
{
    int out = 0;
    for (char const c : state)
        out = out * 36 + (c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'Z' ? c - 'A' + 10 : 0);
    return out;
}

ErrorKind kind_of(std::string_view state) noexcept
{
    if (state.starts_with("23") || // integrity: not null, foreign key, unique, check
        state == "22001" ||        // too long
        state == "22003" ||        // out of range
        state == "22021")          // not UTF-8, or a NUL in a text
        return ErrorKind::constraint;
    if (state == "40001" || state == "40P01" || // serialization, deadlock
        state == "55P03" || state == "57014")   // lock not available, statement_timeout
        return ErrorKind::busy;
    if (state.starts_with("08") || state.starts_with("57P")) // the connection, the server going down
        return ErrorKind::io;
    if (state.starts_with("28") || state == "3D000") // access, no such database
        return ErrorKind::cannot_open;
    if (state.starts_with("53") || state.starts_with("58")) // disk full, out of memory, I/O
        return ErrorKind::io;
    return ErrorKind::sql;
}

struct Translated
{
    std::string sql;
    std::size_t parameters = 0;
};

// `?1`, `?2`... and `?` are $1, $2... here.
Translated translate(std::string_view sql)
{
    Translated out;
    char quote = 0;
    std::size_t next = 0;
    for (std::size_t i = 0; i < sql.size(); ++i)
    {
        char const c = sql[i];
        if (quote != 0 || c != '?')
        {
            out.sql.push_back(c);
            if (quote != 0)
                quote = c == quote ? '\0' : quote; // a doubled quote opens again at once
            else if (c == '\'' || c == '"')
                quote = c;
            continue;
        }
        std::size_t number = 0;
        auto const* const begin = sql.data() + i + 1;
        auto const parsed = std::from_chars(begin, sql.data() + sql.size(), number);
        if (parsed.ec == std::errc{} && number > 0)
            i += static_cast<std::size_t>(parsed.ptr - begin);
        else
            number = ++next;
        out.parameters = std::max(out.parameters, number);
        out.sql += "$" + std::to_string(number);
    }
    return out;
}

struct Parameter
{
    Oid type = 0; // 0: null, its type left to the server
    std::string value;
};

std::string_view trimmed(char const* text)
{
    std::string_view out = text != nullptr ? text : "";
    while (!out.empty() && (out.back() == '\n' || out.back() == ' '))
        out.remove_suffix(1);
    return out;
}

// Waits until the socket can be read (or written). False: the limit has passed.
bool wait_socket(int socket, bool write, Clock::time_point deadline)
{
    while (true)
    {
        auto const left = std::chrono::duration_cast<milliseconds>(deadline - Clock::now()).count();
        if (left <= 0)
            return false;
        auto const slice = static_cast<int>(std::min<long long>(left, 60'000));
#ifdef _WIN32
        WSAPOLLFD entry{static_cast<SOCKET>(socket), static_cast<SHORT>(write ? POLLIN | POLLOUT : POLLIN), 0};
        int const ready = WSAPoll(&entry, 1, slice);
#else
        pollfd entry{socket, static_cast<short>(write ? POLLIN | POLLOUT : POLLIN), 0};
        int const ready = ::poll(&entry, 1, slice);
        if (ready < 0 && errno == EINTR)
            continue;
#endif
        if (ready != 0)
            return true; // ready, or broken: libpq says which
    }
}

class Connection final : public RemoteDatabase, public std::enable_shared_from_this<Connection>
{
public:
    explicit Connection(ServerOptions options) : m_options(std::move(options)) {}

    cm::expected<void, Error> connect();
    [[nodiscard]] Engine engine() const noexcept override { return Engine::postgresql; }
    cm::expected<std::unique_ptr<RemoteStatement>, Error> prepare(std::string_view sql) override;
    cm::expected<void, Error> execute(std::string_view sql) override;
    cm::expected<void, Error> begin() override;
    cm::expected<void, Error> commit() override;
    void rollback() noexcept override;
    [[nodiscard]] bool in_transaction() const noexcept override { return m_in_transaction; }
    [[nodiscard]] std::int64_t last_insert_id() noexcept override;
    void set_long_work(bool on) noexcept override;

    cm::expected<Result, Error> run(std::string const& sql, std::vector<Parameter> const& parameters);

private:
    [[nodiscard]] milliseconds limit() const
    {
        return m_long_work ? milliseconds{long_work_limit} : m_options.timeout + answer_margin;
    }
    // Sends a statement (with parameters: one; without: a script) and waits for its answer. `sent`: whether it left.
    cm::expected<Result, Error> exchange(
        std::string const& sql, std::vector<Parameter> const* parameters, milliseconds limit, bool& sent);
    cm::expected<Result, Error> exchange(std::string const& sql, milliseconds limit)
    {
        bool sent = false;
        return exchange(sql, nullptr, limit, sent);
    }
    [[nodiscard]] Error error_of(PGresult const* result, std::string_view context) const;
    [[nodiscard]] Error lost(std::string_view why) const;
    cm::expected<void, Error> open(std::string const& database);
    // A connection that works, or an error. Not inside a transaction: what it did would be lost.
    cm::expected<void, Error> ensure();
    // Whether the server closed the connection since its last use. Without asking it anything.
    [[nodiscard]] bool closed_by_server() const
    {
        // Twice: the first may only read the server's last words.
        return PQconsumeInput(m_link.get()) == 0 || PQconsumeInput(m_link.get()) == 0 ||
               PQstatus(m_link.get()) == CONNECTION_BAD;
    }
    void drop()
    {
        if (m_link && m_long_work)
            m_lost_in_long_work = true;
        m_link.reset();
        m_savepoint = false;
    }
    [[nodiscard]] std::string timeout_sql() const
    {
        return "SET statement_timeout = " + std::to_string(m_long_work ? 0 : m_options.timeout.count());
    }

    ServerOptions m_options;
    Link m_link;
    Clock::time_point m_last_use;
    bool m_in_transaction = false;
    bool m_savepoint = false; // the transaction has our savepoint
    bool m_long_work = false;
    bool m_lost_in_long_work = false; // a connection that worked was lost during long work: not made again
};

class Prepared final : public RemoteStatement
{
public:
    Prepared(std::shared_ptr<Connection> connection, Translated query)
        : m_connection(std::move(connection)), m_query(std::move(query))
    {
    }

    void bind(int index, std::int64_t value) override { slot(index) = {type_int8, std::to_string(value)}; }
    void bind(int index, double value) override
    {
        std::array<char, 64> text{};
        auto const end = std::to_chars(text.data(), text.data() + text.size(), value).ptr; // the shortest exact form
        slot(index) = {type_float8, std::string{text.data(), end}};
    }
    void bind(int index, std::string_view value) override { slot(index) = {type_text, std::string{value}}; }
    void bind(int index, std::span<const std::uint8_t> value) override
    {
        slot(index) = {type_bytea, std::string{value.begin(), value.end()}};
    }
    void bind_null(int index) override { slot(index) = {}; }

    cm::expected<bool, Error> next() override
    {
        m_values.clear();
        if (!m_executed)
        {
            if (auto const done = execute(); !done)
                return cm::unexpected(done.error());
            m_row = 0;
        }
        else
            ++m_row;
        return m_result != nullptr && m_row < PQntuples(m_result.get());
    }
    cm::expected<int, Error> run() override
    {
        if (auto const done = execute(); !done)
            return cm::unexpected(done.error());
        if (PQresultStatus(m_result.get()) == PGRES_TUPLES_OK)
            return 0; // a SELECT changes nothing
        std::string_view const text = PQcmdTuples(m_result.get());
        int changed = 0;
        std::from_chars(text.data(), text.data() + text.size(), changed);
        return changed;
    }
    void reset() noexcept override
    {
        m_executed = false;
        m_parameters.clear();
        m_values.clear();
        m_result.reset();
    }

    [[nodiscard]] int column_count() const noexcept override { return m_result ? PQnfields(m_result.get()) : 0; }
    [[nodiscard]] ColumnKind kind(int column) const noexcept override
    {
        if (is_null(column))
            return ColumnKind::null;
        switch (PQftype(m_result.get(), column))
        {
        case type_bool:
        case type_int8:
        case type_int4:
        case type_int2:
        case type_oid: return ColumnKind::integer;
        case type_float4:
        case type_float8: return ColumnKind::real;
        case type_numeric: // a sum of integers
            return raw(column).find('.') == std::string_view::npos ? ColumnKind::integer : ColumnKind::real;
        case type_bytea: return ColumnKind::blob;
        default: return ColumnKind::text;
        }
    }
    [[nodiscard]] std::int64_t int64(int column) const noexcept override
    {
        if (is_null(column))
            return 0;
        auto const value = text(column);
        if (kind(column) == ColumnKind::real)
            return static_cast<std::int64_t>(real(column));
        std::int64_t number = 0;
        std::from_chars(value.data(), value.data() + value.size(), number);
        return number;
    }
    [[nodiscard]] double real(int column) const noexcept override
    {
        if (is_null(column))
            return 0;
        auto const value = text(column);
#ifdef __cpp_lib_to_chars
        double number = 0;
        std::from_chars(value.data(), value.data() + value.size(), number);
        return number;
#else // macOS; libpq ends its texts with a zero
        return std::strtod(value.data(), nullptr);
#endif
    }
    [[nodiscard]] std::string_view text(int column) const noexcept override
    {
        if (is_null(column))
            return {};
        auto const value = raw(column);
        switch (PQftype(m_result.get(), column))
        {
        case type_bool: return value == "t" ? "1" : "0"; // a comparison is a number, as in SQLite and MySQL
        case type_bytea: return bytes(column, value);
        default: return value;
        }
    }
    [[nodiscard]] std::span<const std::uint8_t> blob(int column) const noexcept override
    {
        auto const value = text(column);
        return {reinterpret_cast<std::uint8_t const*>(value.data()), value.size()};
    }

private:
    Parameter& slot(int index)
    {
        auto const at = static_cast<std::size_t>(index - 1);
        if (m_parameters.size() <= at)
            m_parameters.resize(at + 1);
        return m_parameters[at];
    }
    [[nodiscard]] bool is_null(int column) const noexcept
    {
        return m_result == nullptr || m_row >= PQntuples(m_result.get()) || column < 0 ||
               column >= PQnfields(m_result.get()) || PQgetisnull(m_result.get(), m_row, column) != 0;
    }
    [[nodiscard]] std::string_view raw(int column) const noexcept
    {
        return {PQgetvalue(m_result.get(), m_row, column),
            static_cast<std::size_t>(PQgetlength(m_result.get(), m_row, column))};
    }
    // A bytea comes as \x and hexadecimal digits: decoded once per row, so that the views given stay valid.
    std::string_view bytes(int column, std::string_view hex) const
    {
        auto const [entry, added] = m_values.try_emplace(column);
        if (added && hex.starts_with("\\x"))
        {
            auto const digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
            entry->second.reserve(hex.size() / 2 - 1);
            for (std::size_t i = 2; i + 1 < hex.size(); i += 2)
                entry->second.push_back(static_cast<char>(digit(hex[i]) * 16 + digit(hex[i + 1])));
        }
        return entry->second;
    }
    cm::expected<void, Error> execute()
    {
        m_parameters.resize(std::max(m_parameters.size(), m_query.parameters)); // not bound: null
        if (m_parameters.size() > m_query.parameters)
            return cm::unexpected(Error{ErrorKind::sql, 0, "PostgreSQL: too many parameters: " + m_query.sql});
        m_values.clear();
        m_result.reset();
        m_executed = true;
        auto result = m_connection->run(m_query.sql, m_parameters);
        if (!result)
            return cm::unexpected(std::move(result).error());
        m_result = std::move(*result);
        return {};
    }

    std::shared_ptr<Connection> m_connection;
    Translated m_query;
    std::vector<Parameter> m_parameters;
    Result m_result;
    mutable std::map<int, std::string> m_values;
    int m_row = 0;
    bool m_executed = false;
};

Error Connection::error_of(PGresult const* result, std::string_view context) const
{
    // The primary message only: DETAIL quotes the values of the row.
    auto const field = [&](int code) { return trimmed(result != nullptr ? PQresultErrorField(result, code) : nullptr); };
    auto const state = field(PG_DIAG_SQLSTATE);
    Error out;
    out.kind = PQstatus(m_link.get()) == CONNECTION_BAD ? ErrorKind::io : kind_of(state);
    out.sqlite_code = packed(state);
    auto const message = field(PG_DIAG_MESSAGE_PRIMARY);
    out.message = "PostgreSQL: " + std::string{message.empty() ? trimmed(PQerrorMessage(m_link.get())) : message};
    if (!context.empty())
        out.message += " (" + std::string{context.substr(0, 200)} + ")";
    return out;
}

Error Connection::lost(std::string_view why) const
{
    return Error{ErrorKind::io, 0, "PostgreSQL: the connection was lost " + std::string{why}};
}

cm::expected<Result, Error> Connection::exchange(
    std::string const& sql, std::vector<Parameter> const* parameters, milliseconds limit, bool& sent)
{
    auto* const link = m_link.get();
    auto const deadline = Clock::now() + limit;
    int queued = 0;
    if (parameters == nullptr)
        queued = PQsendQuery(link, sql.c_str());
    else
    {
        std::vector<Oid> types;
        std::vector<char const*> values;
        std::vector<int> lengths;
        std::vector<int> formats;
        for (auto const& parameter : *parameters)
        {
            // A text ends at its NUL in this protocol: refused, never cut.
            if (parameter.type == type_text && parameter.value.find('\0') != std::string::npos)
                return cm::unexpected(Error{ErrorKind::constraint, packed("22021"), "PostgreSQL: a NUL in a text (" +
                                                                                       sql.substr(0, 200) + ")"});
            types.push_back(parameter.type);
            values.push_back(parameter.type != 0 ? parameter.value.c_str() : nullptr);
            lengths.push_back(static_cast<int>(parameter.value.size()));
            formats.push_back(parameter.type == type_bytea ? 1 : 0);
        }
        queued = PQsendQueryParams(link, sql.c_str(), static_cast<int>(values.size()), types.data(), values.data(),
            lengths.data(), formats.data(), 0);
    }
    if (queued == 0)
        return cm::unexpected(error_of(nullptr, sql));
    sent = true;
    auto const too_late = [&] {
        drop(); // its answer would come in place of the next one's
        return cm::unexpected(Error{ErrorKind::io, 0, "PostgreSQL: no answer in time (" + sql.substr(0, 200) + ")"});
    };
    while (true)
    {
        int const left = PQflush(link);
        if (left <= 0) // all sent, or a broken connection: its error is read below
            break;
        if (!wait_socket(PQsocket(link), true, deadline))
            return too_late();
        if (PQconsumeInput(link) == 0)
            break;
    }
    // Every result until the end, or the connection could not be used again: the last one, or the first error.
    Result out;
    std::optional<Error> failed;
    while (true)
    {
        while (PQisBusy(link) != 0)
        {
            if (!wait_socket(PQsocket(link), false, deadline))
                return too_late();
            if (PQconsumeInput(link) == 0)
                break;
        }
        Result result{PQgetResult(link)};
        if (!result)
            break;
        switch (PQresultStatus(result.get()))
        {
        case PGRES_COMMAND_OK:
        case PGRES_TUPLES_OK:
        case PGRES_EMPTY_QUERY: out = std::move(result); break;
        case PGRES_COPY_IN:
        case PGRES_COPY_OUT:
        case PGRES_COPY_BOTH:
            drop();
            return cm::unexpected(Error{ErrorKind::sql, 0, "PostgreSQL: COPY is not for this driver"});
        default:
            if (!failed)
                failed = error_of(result.get(), sql);
        }
    }
    m_last_use = Clock::now();
    if (!failed && (PQstatus(link) == CONNECTION_BAD || !out))
        failed = error_of(nullptr, sql);
    if (!failed)
        return out;
    if (PQstatus(link) == CONNECTION_BAD)
    {
        failed->kind = ErrorKind::io;
        drop();
    }
    return cm::unexpected(std::move(*failed));
}

cm::expected<void, Error> Connection::open(std::string const& database)
{
    drop();
    auto const port = std::to_string(m_options.port);
    auto const seconds = std::to_string(std::max<long long>(2, (m_options.timeout.count() + 999) / 1000));
    // By name: nothing in the values is read as an option. TLS when the server has it (sslmode, libpq's default).
    std::array const names{"host", "port", "user", "password", "dbname", "connect_timeout", "application_name",
        "client_encoding", "gssencmode", "keepalives_idle", "keepalives_interval", "keepalives_count",
        static_cast<char const*>(nullptr)};
    std::array const values{m_options.host.c_str(), port.c_str(), m_options.user.c_str(), m_options.password.c_str(),
        database.c_str(), seconds.c_str(), "cm_store", "UTF8", "disable", "60", "10", "3",
        static_cast<char const*>(nullptr)};
    m_link.reset(PQconnectdbParams(names.data(), values.data(), 0));
    auto const failed = [&](std::string message) {
        m_link.reset();
        return cm::unexpected(Error{ErrorKind::cannot_open, 0, "PostgreSQL: " + std::move(message)});
    };
    if (PQstatus(m_link.get()) != CONNECTION_OK)
        return failed(m_link ? std::string{trimmed(PQerrorMessage(m_link.get()))} : "out of memory");
    // A database in another encoding counts the bytes of a text, or refuses some.
    if (char const* const encoding = PQparameterStatus(m_link.get(), "server_encoding");
        encoding == nullptr || std::string_view{encoding} != "UTF8")
        return failed("the database '" + database + "' is not in UTF8 (CREATE DATABASE ... ENCODING 'UTF8' TEMPLATE template0)");
    PQsetNoticeReceiver(m_link.get(), [](void*, PGresult const*) {}, nullptr); // not on stderr
    PQsetnonblocking(m_link.get(), 1);
    auto const setup = "SET standard_conforming_strings = on; SET bytea_output = 'hex'; SET TimeZone = 'UTC'; "
                       "SET default_transaction_isolation = 'read committed'; SET idle_in_transaction_session_timeout = 0; " +
                       timeout_sql();
    if (auto const done = exchange(setup, m_options.timeout + answer_margin); !done)
        return failed("session setup: " + done.error().message);
    return {};
}

cm::expected<void, Error> Connection::connect()
{
    auto const connected = open(m_options.database);
    if (connected || !m_options.create_database)
        return connected;
    // libpq does not say why it was refused but in words, translated ones: the server is asked whether the database is
    // there. It is made here when it is not, and the account may.
    if (!open("postgres"))
        return connected;
    auto const known = run("SELECT 1 FROM pg_database WHERE datname = $1", {Parameter{type_text, m_options.database}});
    if (!known || PQntuples(known->get()) != 0)
        return connected;
    std::string quoted;
    for (char const c : m_options.database)
        quoted += c == '"' ? std::string{"\"\""} : std::string{c};
    (void)exchange("SET statement_timeout = 0", m_options.timeout);
    auto const made = exchange("CREATE DATABASE \"" + quoted + "\" ENCODING 'UTF8' TEMPLATE template0",
        std::max(milliseconds{std::chrono::minutes{1}}, m_options.timeout));
    auto const opened = open(m_options.database);
    // Refused, but there: another program made it meanwhile.
    if (!opened && !made)
        return cm::unexpected(Error{ErrorKind::cannot_open, made.error().sqlite_code, made.error().message});
    return opened;
}

cm::expected<void, Error> Connection::ensure()
{
    if (m_in_transaction)
        return m_link ? cm::expected<void, Error>{} : cm::unexpected(lost("inside a transaction"));
    if (m_link && closed_by_server())
        drop();
    if (m_link && Clock::now() - m_last_use > idle_before_ping && !exchange("", m_options.timeout))
        drop();
    if (m_lost_in_long_work)
        return cm::unexpected(lost("during a long work (migration)"));
    return m_link ? cm::expected<void, Error>{} : open(m_options.database);
}

cm::expected<Result, Error> Connection::run(std::string const& sql, std::vector<Parameter> const& parameters)
{
    bool const read = sql.starts_with("SELECT");
    for (int attempt = 0;; ++attempt)
    {
        if (auto const ready = ensure(); !ready)
            return cm::unexpected(ready.error());
        bool const guarded = m_in_transaction && !read;
        if (guarded)
        {
            // One savepoint, moved before each write.
            auto const placed = exchange(m_savepoint ? "RELEASE SAVEPOINT cm_statement; SAVEPOINT cm_statement"
                                                     : "SAVEPOINT cm_statement",
                limit());
            if (!placed)
                return cm::unexpected(placed.error());
            m_savepoint = true;
        }
        bool sent = false;
        auto done = exchange(sql, &parameters, limit(), sent);
        if (done)
            return done;
        auto failure = std::move(done).error();
        if (guarded && m_link)
            (void)exchange("ROLLBACK TO SAVEPOINT cm_statement", limit());
        if (failure.kind == ErrorKind::io && !m_link)
        {
            if (m_long_work)
                failure.message = lost("during a long work (migration): ").message + failure.message;
            // Again on a new connection: a read, or a write that never left.
            if (attempt == 0 && !m_in_transaction && !m_long_work && (read || !sent))
                continue;
        }
        return cm::unexpected(std::move(failure));
    }
}

cm::expected<std::unique_ptr<RemoteStatement>, Error> Connection::prepare(std::string_view sql)
{
    return std::unique_ptr<RemoteStatement>{std::make_unique<Prepared>(shared_from_this(), translate(sql))};
}

cm::expected<void, Error> Connection::execute(std::string_view sql)
{
    if (auto const ready = ensure(); !ready)
        return ready;
    auto done = exchange(std::string{sql}, limit());
    if (done)
        return {};
    if (!m_link && m_long_work)
        done.error().message = lost("during a long work (migration): ").message + done.error().message;
    return cm::unexpected(done.error());
}

cm::expected<void, Error> Connection::begin()
{
    for (int attempt = 0;; ++attempt)
    {
        auto const begun = execute("BEGIN");
        if (begun)
        {
            m_in_transaction = true;
            m_savepoint = false;
            return begun;
        }
        if (attempt > 0 || begun.error().kind != ErrorKind::io)
            return begun;
    }
}

cm::expected<void, Error> Connection::commit()
{
    if (!m_link)
    {
        m_in_transaction = false;
        return cm::unexpected(lost("inside a transaction"));
    }
    auto const done = exchange("COMMIT", limit());
    m_in_transaction = m_link && PQtransactionStatus(m_link.get()) != PQTRANS_IDLE;
    m_savepoint = false;
    if (!done)
        return cm::unexpected(done.error());
    if (std::string_view{PQcmdStatus(done->get())} != "COMMIT")
        return cm::unexpected(Error{ErrorKind::sql, 0,
            "PostgreSQL: the transaction was rolled back: one of its statements had failed"});
    return {};
}

void Connection::rollback() noexcept
{
    if (m_link)
        (void)exchange("ROLLBACK", limit());
    m_in_transaction = false; // a lost connection rolls back by itself
    m_savepoint = false;
}

std::int64_t Connection::last_insert_id() noexcept
{
    // Asked for when it is wanted only: an error (no id given yet in this session) would spoil a transaction. The session
    // keeps it; a new connection has none.
    if (!m_link)
        return 0;
    bool sent = false;
    std::vector<Parameter> const none;
    auto const found = exchange("SELECT lastval()", &none, limit(), sent);
    if (!found || PQntuples(found->get()) != 1)
        return 0;
    std::string_view const text = PQgetvalue(found->get(), 0, 0);
    std::int64_t id = 0;
    std::from_chars(text.data(), text.data() + text.size(), id);
    return id;
}

void Connection::set_long_work(bool on) noexcept
{
    m_long_work = on;
    m_lost_in_long_work = false;
    if (m_link)
        (void)exchange(timeout_sql(), m_options.timeout + answer_margin); // a new connection sets it too (open)
}

} // namespace

cm::expected<std::shared_ptr<RemoteDatabase>, Error> connect_postgresql(ServerOptions const& options)
{
    auto connection = std::make_shared<Connection>(options);
    if (auto const connected = connection->connect(); !connected)
        return cm::unexpected(connected.error());
    return std::shared_ptr<RemoteDatabase>{std::move(connection)};
}

} // namespace cm::store::detail
