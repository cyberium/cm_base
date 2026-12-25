// SPDX-License-Identifier: MIT
// The MySQL and MariaDB driver, on Boost.MySQL.
//
// Every exchange is asynchronous underneath and waited for with a limit, so that a server that stops answering gives an
// error instead of holding the program. A connection lost between two statements is made again by itself; one lost
// inside a transaction fails the transaction. A write whose answer was lost is never sent twice.
#include "Remote.h"

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/mysql.hpp>

#include <charconv>
#include <chrono>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace cm::store::detail
{

namespace
{

namespace mysql = boost::mysql;
namespace asio = boost::asio;

constexpr auto idle_before_ping = std::chrono::seconds{10};
constexpr auto long_work_limit = std::chrono::hours{24}; // a statement of long work: only a dead connection stops it
constexpr std::size_t max_cached_statements = 256;

// Two engines, one SQL: "quoted" names and || as in SQLite, a backslash that is an ordinary character, errors instead of
// values silently cut.
constexpr std::string_view session_setup =
    "SET SESSION sql_mode = 'STRICT_ALL_TABLES,ANSI_QUOTES,PIPES_AS_CONCAT,NO_BACKSLASH_ESCAPES,NO_ZERO_DATE,"
    "NO_ZERO_IN_DATE,ERROR_FOR_DIVISION_BY_ZERO,NO_AUTO_VALUE_ON_ZERO,NO_ENGINE_SUBSTITUTION', time_zone = '+00:00', "
    "transaction_isolation = 'READ-COMMITTED'";

ErrorKind kind_of(mysql::error_code const& code)
{
    if (code.category() != mysql::get_common_server_category() && code.category() != mysql::get_mysql_server_category() &&
        code.category() != mysql::get_mariadb_server_category())
        return ErrorKind::io; // the connection
    switch (code.value())
    {
    case 1048: // null in a NOT NULL column
    case 1062: // duplicate key
    case 1264: // out of range
    case 1265: // data truncated
    case 1366: // incorrect value
    case 1406: // data too long
    case 1451: // referenced row
    case 1452: // no referenced row
    case 3819: // CHECK, MySQL
    case 4025: // CHECK, MariaDB
        return ErrorKind::constraint;
    case 1205: // lock wait timeout
    case 1213: // deadlock
        return ErrorKind::busy;
    case 1044: // access denied to the database
    case 1045: // access denied
    case 1049: // unknown database
    case 1698:
        return ErrorKind::cannot_open;
    default:
        return ErrorKind::sql;
    }
}

struct Translated
{
    std::string sql;
    std::vector<std::size_t> order; // for each `?` of sql, the parameter it takes (from 0)
};

// `?1`, `?2`... may be used several times and in any order; the protocol knows `?` only.
Translated translate(std::string_view sql)
{
    Translated out;
    char quote = 0;
    std::size_t next = 0;
    for (std::size_t i = 0; i < sql.size(); ++i)
    {
        char const c = sql[i];
        out.sql.push_back(c);
        if (quote != 0)
        {
            if (c == quote)
                quote = 0; // a doubled quote opens again at once
            continue;
        }
        if (c == '\'' || c == '"')
            quote = c;
        else if (c == '?')
        {
            std::size_t number = 0;
            auto const* const begin = sql.data() + i + 1;
            auto const parsed = std::from_chars(begin, sql.data() + sql.size(), number);
            if (parsed.ec == std::errc{} && number > 0)
            {
                out.order.push_back(number - 1);
                i += static_cast<std::size_t>(parsed.ptr - begin);
            }
            else
                out.order.push_back(next++);
        }
    }
    return out;
}

class Connection final : public RemoteDatabase, public std::enable_shared_from_this<Connection>
{
public:
    explicit Connection(ServerOptions options) : m_options(std::move(options)) {}

    ~Connection() override
    {
        if (!m_link)
            return;
        mysql::error_code ignored;
        (void)wait([&](auto done) { m_link->async_close(m_diagnostics, done); }, ignored, std::chrono::seconds{1});
    }

    cm::expected<void, Error> connect();
    [[nodiscard]] Engine engine() const noexcept override { return Engine::mysql; }
    cm::expected<std::unique_ptr<RemoteStatement>, Error> prepare(std::string_view sql) override;
    cm::expected<void, Error> execute(std::string_view sql) override;
    cm::expected<void, Error> begin() override;
    cm::expected<void, Error> commit() override;
    void rollback() noexcept override;
    [[nodiscard]] bool in_transaction() const noexcept override { return m_in_transaction; }
    [[nodiscard]] std::int64_t last_insert_id() noexcept override { return m_last_insert_id; }
    void set_long_work(bool on) noexcept override
    {
        m_long_work = on;
        m_lost_in_long_work = false;
    }

    cm::expected<void, Error> run(
        std::string const& sql, std::vector<mysql::field_view> const& parameters, mysql::results& results);

private:
    using Link = mysql::tcp_ssl_connection;

    // Runs one asynchronous operation to its end, or drops the connection when it takes too long.
    template <class Start>
    bool wait(Start start, mysql::error_code& error, std::chrono::milliseconds limit)
    {
        bool finished = false;
        m_context.restart();
        start([&](mysql::error_code code) {
            error = code;
            finished = true;
        });
        m_context.run_for(limit);
        if (finished)
            return true;
        boost::system::error_code ignored;
        m_link->stream().lowest_layer().close(ignored);
        m_context.restart();
        m_context.run_for(std::chrono::seconds{1}); // the handler refers to our variables: it must have run
        error = asio::error::timed_out;
        return false;
    }

    [[nodiscard]] Error error_of(mysql::error_code const& code, std::string_view context) const
    {
        Error out;
        out.kind = kind_of(code);
        out.sqlite_code = code.value();
        out.message = "MySQL: " + code.message();
        if (auto const details = m_diagnostics.server_message(); !details.empty())
            out.message += ": " + std::string{details};
        if (!context.empty())
            out.message += " (" + std::string{context.substr(0, 200)} + ")";
        return out;
    }

    void drop()
    {
        if (m_link && m_long_work)
            m_lost_in_long_work = true;
        m_statements.clear();
        m_link.reset();
    }

    cm::expected<void, Error> open(std::string const& database);
    // A connection that works, or an error. Not inside a transaction: what it did would be lost.
    cm::expected<void, Error> ensure();

    ServerOptions m_options;
    asio::io_context m_context{1};
    asio::ssl::context m_tls{asio::ssl::context::tls_client};
    std::optional<Link> m_link;
    mysql::diagnostics m_diagnostics;
    std::map<std::string, mysql::statement, std::less<>> m_statements;
    std::chrono::steady_clock::time_point m_last_use;
    std::int64_t m_last_insert_id = 0;
    bool m_in_transaction = false;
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

    void bind(int index, std::int64_t value) override { slot(index) = value; }
    void bind(int index, double value) override { slot(index) = value; }
    void bind(int index, std::string_view value) override { slot(index) = std::string{value}; }
    void bind(int index, std::span<const std::uint8_t> value) override
    {
        slot(index) = mysql::blob(value.begin(), value.end());
    }
    void bind_null(int index) override { slot(index) = nullptr; }

    cm::expected<bool, Error> next() override
    {
        if (!m_executed)
        {
            if (auto const done = execute(); !done)
                return cm::unexpected(done.error());
            m_row = 0;
        }
        else
            ++m_row;
        return m_results.has_value() && m_row < m_results.rows().size();
    }
    cm::expected<int, Error> run() override
    {
        if (auto const done = execute(); !done)
            return cm::unexpected(done.error());
        return static_cast<int>(m_results.affected_rows());
    }
    void reset() noexcept override
    {
        m_executed = false;
        m_parameters.clear();
        m_results = mysql::results{};
    }

    [[nodiscard]] int column_count() const noexcept override
    {
        return m_results.has_value() ? static_cast<int>(m_results.meta().size()) : 0;
    }
    [[nodiscard]] ColumnKind kind(int column) const noexcept override
    {
        switch (field(column).kind())
        {
        case mysql::field_kind::null: return ColumnKind::null;
        case mysql::field_kind::int64:
        case mysql::field_kind::uint64: return ColumnKind::integer;
        case mysql::field_kind::float_:
        case mysql::field_kind::double_: return ColumnKind::real;
        case mysql::field_kind::blob: return ColumnKind::blob;
        default: return ColumnKind::text;
        }
    }
    [[nodiscard]] std::int64_t int64(int column) const noexcept override
    {
        auto const value = field(column);
        switch (value.kind())
        {
        case mysql::field_kind::int64: return value.get_int64();
        case mysql::field_kind::uint64: return static_cast<std::int64_t>(value.get_uint64());
        case mysql::field_kind::float_: return static_cast<std::int64_t>(value.get_float());
        case mysql::field_kind::double_: return static_cast<std::int64_t>(value.get_double());
        case mysql::field_kind::string: // a sum is a DECIMAL, sent as text
        {
            auto const text = value.get_string();
            std::int64_t number = 0;
            std::from_chars(text.data(), text.data() + text.size(), number);
            return number;
        }
        default: return 0;
        }
    }
    [[nodiscard]] double real(int column) const noexcept override
    {
        auto const value = field(column);
        if (value.is_double())
            return value.get_double();
        if (value.is_float())
            return static_cast<double>(value.get_float());
        return static_cast<double>(int64(column));
    }
    [[nodiscard]] std::string_view text(int column) const noexcept override
    {
        auto const value = field(column);
        if (value.is_string())
            return {value.get_string().data(), value.get_string().size()};
        if (value.is_blob())
            return {reinterpret_cast<char const*>(value.get_blob().data()), value.get_blob().size()};
        if (kind(column) == ColumnKind::integer) // as SQLite, which gives the text of a number
            return m_texts[column] = std::to_string(int64(column));
        return {};
    }
    [[nodiscard]] std::span<const std::uint8_t> blob(int column) const noexcept override
    {
        auto const bytes = text(column);
        return {reinterpret_cast<std::uint8_t const*>(bytes.data()), bytes.size()};
    }

private:
    mysql::field& slot(int index)
    {
        auto const at = static_cast<std::size_t>(index - 1);
        if (m_parameters.size() <= at)
            m_parameters.resize(at + 1);
        return m_parameters[at];
    }
    [[nodiscard]] mysql::field_view field(int column) const noexcept
    {
        auto const at = static_cast<std::size_t>(column);
        if (!m_results.has_value() || m_row >= m_results.rows().size() || at >= m_results.meta().size())
            return {};
        return m_results.rows()[m_row][at];
    }
    cm::expected<void, Error> execute()
    {
        std::vector<mysql::field_view> parameters;
        parameters.reserve(m_query.order.size());
        for (auto const index : m_query.order)
            parameters.push_back(index < m_parameters.size() ? mysql::field_view{m_parameters[index]} : mysql::field_view{});
        m_texts.clear();
        m_executed = true;
        return m_connection->run(m_query.sql, parameters, m_results);
    }

    std::shared_ptr<Connection> m_connection;
    Translated m_query;
    std::vector<mysql::field> m_parameters;
    mysql::results m_results;
    mutable std::map<int, std::string> m_texts;
    std::size_t m_row = 0;
    bool m_executed = false;
};

cm::expected<void, Error> Connection::open(std::string const& database)
{
    drop();
    m_link.emplace(m_context, m_tls);
    mysql::error_code error;
    boost::system::error_code resolving;
    asio::ip::tcp::resolver resolver{m_context};
    auto const endpoints = resolver.resolve(m_options.host, std::to_string(m_options.port), resolving);
    if (resolving || endpoints.empty())
    {
        drop();
        return cm::unexpected(Error{ErrorKind::cannot_open, 0, "MySQL: unknown host " + m_options.host});
    }
    mysql::handshake_params const params{
        m_options.user, m_options.password, database, mysql::handshake_params::default_collation, mysql::ssl_mode::enable};
    for (auto const& entry : endpoints)
    {
        m_diagnostics.clear();
        error = {};
        (void)wait([&](auto done) { m_link->async_connect(entry.endpoint(), params, m_diagnostics, done); }, error,
            m_options.timeout);
        if (!error || kind_of(error) != ErrorKind::io)
            break;
        m_link.emplace(m_context, m_tls); // localhost: ::1 first, then 127.0.0.1
    }
    if (error)
    {
        auto failure = error_of(error, m_options.host + ":" + std::to_string(m_options.port));
        if (failure.kind == ErrorKind::io)
            failure.kind = ErrorKind::cannot_open;
        drop();
        return cm::unexpected(std::move(failure));
    }
    mysql::results results;
    (void)wait([&](auto done) { m_link->async_execute(session_setup, results, m_diagnostics, done); }, error,
        m_options.timeout);
    if (error)
    {
        auto failure = error_of(error, "session setup");
        drop();
        return cm::unexpected(std::move(failure));
    }
    m_last_use = std::chrono::steady_clock::now();
    return {};
}

cm::expected<void, Error> Connection::connect()
{
    auto const connected = open(m_options.database);
    if (connected || connected.error().sqlite_code != 1049)
        return connected;
    if (!m_options.create_database)
        return cm::unexpected(Error{ErrorKind::cannot_open, 1049,
            "MySQL: no database '" + m_options.database + "' on " + m_options.host + ":" + std::to_string(m_options.port)});
    // The database does not exist yet: made here when the account may.
    if (auto const server = open(""); !server)
        return server;
    std::string quoted;
    for (char const c : m_options.database)
        quoted += c == '"' ? std::string{"\"\""} : std::string{c};
    if (auto const made = execute("CREATE DATABASE \"" + quoted + "\" CHARACTER SET utf8mb4 COLLATE utf8mb4_bin"); !made)
        return made;
    return open(m_options.database);
}

cm::expected<void, Error> Connection::ensure()
{
    if (m_in_transaction)
        return m_link ? cm::expected<void, Error>{}
                      : cm::unexpected(Error{ErrorKind::io, 0, "MySQL: the connection was lost inside a transaction"});
    if (m_lost_in_long_work)
        return cm::unexpected(Error{ErrorKind::io, 0, "MySQL: the connection was lost during a long work (migration)"});
    if (m_link && std::chrono::steady_clock::now() - m_last_use > idle_before_ping)
    {
        mysql::error_code error;
        (void)wait([&](auto done) { m_link->async_ping(m_diagnostics, done); }, error, m_options.timeout);
        if (error)
            drop();
        else
            m_last_use = std::chrono::steady_clock::now();
    }
    if (m_lost_in_long_work)
        return cm::unexpected(Error{ErrorKind::io, 0, "MySQL: the connection was lost during a long work (migration)"});
    return m_link ? cm::expected<void, Error>{} : open(m_options.database);
}

cm::expected<void, Error> Connection::run(
    std::string const& sql, std::vector<mysql::field_view> const& parameters, mysql::results& results)
{
    bool const read = sql.starts_with("SELECT");
    for (int attempt = 0;; ++attempt)
    {
        if (auto const ready = ensure(); !ready)
            return ready;
        mysql::error_code error;
        m_diagnostics.clear();
        auto known = m_statements.find(sql);
        bool sent = false;
        if (known == m_statements.end())
        {
            if (m_statements.size() >= max_cached_statements)
            {
                for (auto const& [text, statement] : m_statements)
                    (void)wait([&](auto done) { m_link->async_close_statement(statement, m_diagnostics, done); }, error,
                        m_options.timeout);
                m_statements.clear();
                error = {};
            }
            mysql::statement statement;
            (void)wait(
                [&](auto done) {
                    m_link->async_prepare_statement(sql, m_diagnostics, [&, done](mysql::error_code code, mysql::statement made) {
                        statement = made;
                        done(code);
                    });
                },
                error, m_options.timeout);
            if (!error)
                known = m_statements.emplace(sql, statement).first;
        }
        if (!error)
        {
            if (known->second.num_params() != parameters.size())
                return cm::unexpected(Error{ErrorKind::sql, 0, "MySQL: wrong number of parameters: " + sql});
            sent = true;
            (void)wait(
                [&](auto done) {
                    m_link->async_execute(
                        known->second.bind(parameters.begin(), parameters.end()), results, m_diagnostics, done);
                },
                error, m_long_work ? std::chrono::milliseconds{long_work_limit} : m_options.timeout);
        }
        m_last_use = std::chrono::steady_clock::now();
        if (!error)
        {
            if (results.last_insert_id() != 0)
                m_last_insert_id = static_cast<std::int64_t>(results.last_insert_id());
            return {};
        }
        auto failure = error_of(error, sql);
        if (failure.kind == ErrorKind::io)
        {
            drop();
            if (m_long_work)
                failure.message = "MySQL: the connection was lost during a long work (migration): " + failure.message;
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
    if (auto const ready = m_link ? cm::expected<void, Error>{} : ensure(); !ready)
        return ready;
    mysql::error_code error;
    mysql::results results;
    m_diagnostics.clear();
    // A change of structure may be long: no limit but a dead connection's.
    (void)wait([&](auto done) { m_link->async_execute(sql, results, m_diagnostics, done); }, error,
        m_long_work ? std::chrono::milliseconds{long_work_limit} : std::chrono::milliseconds{std::chrono::hours{1}});
    m_last_use = std::chrono::steady_clock::now();
    if (!error)
        return {};
    auto failure = error_of(error, sql);
    if (failure.kind == ErrorKind::io)
        drop();
    if (failure.kind == ErrorKind::io && m_long_work)
        failure.message = "MySQL: the connection was lost during a long work (migration): " + failure.message;
    return cm::unexpected(std::move(failure));
}

cm::expected<void, Error> Connection::begin()
{
    for (int attempt = 0;; ++attempt)
    {
        if (auto const ready = ensure(); !ready)
            return ready;
        auto const begun = execute("START TRANSACTION");
        if (begun)
        {
            m_in_transaction = true;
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
        return cm::unexpected(Error{ErrorKind::io, 0, "MySQL: the connection was lost inside a transaction"});
    }
    auto const done = execute("COMMIT");
    if (done || !m_link)
        m_in_transaction = false;
    return done;
}

void Connection::rollback() noexcept
{
    if (m_link)
        (void)execute("ROLLBACK");
    m_in_transaction = false; // a lost connection rolls back by itself
}

} // namespace

cm::expected<std::shared_ptr<RemoteDatabase>, Error> connect_mysql(ServerOptions const& options)
{
    auto connection = std::make_shared<Connection>(options);
    if (auto const connected = connection->connect(); !connected)
        return cm::unexpected(connected.error());
    return std::shared_ptr<RemoteDatabase>{std::move(connection)};
}

} // namespace cm::store::detail
