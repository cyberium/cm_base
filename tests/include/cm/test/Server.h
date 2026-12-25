// SPDX-License-Identifier: MIT
// A database of its own on a server for a test, dropped at its end. The servers are those of CM_TEST_MYSQL
// ("mysql://user:password@host:port/") and CM_TEST_POSTGRESQL ("postgresql://user:password@host:port/"), whose accounts
// may create databases; without the variable, server_url() is empty and the tests of that engine do not run.
#pragma once

#include <cm/store/Database.h>
#include <cm/test/Process.h>

#include <atomic>
#include <cstdlib>
#include <format>
#include <string>

namespace cm::test
{

[[nodiscard]] inline std::string server_url(store::Engine engine)
{
    auto const* const url = std::getenv(engine == store::Engine::postgresql ? "CM_TEST_POSTGRESQL" : "CM_TEST_MYSQL");
    return url != nullptr ? url : "";
}

class ServerDatabase
{
public:
    explicit ServerDatabase(store::Engine engine)
    {
        static std::atomic<int> counter{0};
        m_name = std::format("cm_test_{}_{}", process_id(), counter.fetch_add(1));
        m_url = server_url(engine) + m_name;
    }
    ~ServerDatabase()
    {
        if (m_url == m_name)
            return;
        auto where = options();
        bool const postgresql = where.engine == store::Engine::postgresql;
        if (postgresql)
            where.database = "postgres"; // a database is not dropped from inside
        if (auto db = store::Database::connect(where))
            (void)db->execute_script(
                "DROP DATABASE IF EXISTS \"" + m_name + "\"" + (postgresql ? " WITH (FORCE)" : ""));
    }
    ServerDatabase(ServerDatabase const&) = delete;
    ServerDatabase& operator=(ServerDatabase const&) = delete;

    [[nodiscard]] std::string const& url() const noexcept { return m_url; }
    [[nodiscard]] store::ServerOptions options() const { return store::parse_server_url(m_url).value(); }

private:
    std::string m_name;
    std::string m_url;
};

} // namespace cm::test
