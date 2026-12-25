// SPDX-License-Identifier: MIT
// The database on its thread: nobody waits for it, works in order, a full queue, the end. On every engine given.
#include <boost/test/unit_test.hpp>

#include <cm/store/AsyncDatabase.h>
#include <cm/store/Tables.h>
#include <cm/test/Server.h>

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/detached.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>

#include <chrono>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace cm::store;
using namespace std::chrono_literals;
namespace asio = boost::asio;
using asio::awaitable;

namespace
{

using Done = cm::expected<int, Error>;

// Each engine this run has: SQLite, and the servers given.
struct Place
{
    explicit Place(Engine wanted) : engine(wanted)
    {
        if (engine != Engine::sqlite)
            server.emplace(engine);
    }
    [[nodiscard]] Database open() const
    {
        auto db = server ? Database::connect(server->options()) : Database::open_in_memory();
        if (!db)
            BOOST_FAIL(describe(db.error()));
        auto const made = db->execute_script(
            create_table_sql(engine, table("t", {integer("id").auto_increment(), integer("n").at_least(0)})));
        BOOST_REQUIRE_MESSAGE(made.has_value(), (made ? "" : describe(made.error())));
        return std::move(*db);
    }
    Engine engine;
    std::optional<cm::test::ServerDatabase> server;
};

template <class Test>
void on_each_engine(Test test)
{
    for (auto const engine : {Engine::sqlite, Engine::mysql, Engine::postgresql})
        if (engine == Engine::sqlite || !cm::test::server_url(engine).empty())
            BOOST_TEST_CONTEXT(to_string(engine))
            {
                Place const place{engine};
                test(place);
            }
}

// Runs a coroutine to its end; its exceptions come out.
void run(asio::io_context& io, awaitable<void> body)
{
    std::exception_ptr thrown;
    asio::co_spawn(io, std::move(body), [&](std::exception_ptr const& e) { thrown = e; });
    io.run();
    io.restart();
    if (thrown)
        std::rethrow_exception(thrown);
}

auto insert(int n)
{
    return [n](Database& db) { return db.exec("INSERT INTO t (n) VALUES (?)", n); };
}

auto count()
{
    return [](Database& db) { return db.scalar_int64("SELECT count(*) FROM t"); };
}

} // namespace

BOOST_AUTO_TEST_SUITE(async_database)

BOOST_AUTO_TEST_CASE(values_and_errors_come_back)
{
    on_each_engine([](Place const& place) {
        asio::io_context io;
        AsyncDatabase db{place.open()};
        BOOST_TEST((db.engine() == place.engine));
        run(io, [&]() -> awaitable<void> {
            auto const here = std::this_thread::get_id();
            BOOST_TEST((co_await db.run(insert(5))).value() == 1);
            BOOST_TEST((co_await db.run(count())).value().value_or(0) == 1);
            // A transaction is one work: its id comes back with it.
            auto const id = co_await db.run([](Database& base) {
                return base.transaction([&]() -> cm::expected<std::int64_t, Error> {
                    if (auto const done = base.exec("INSERT INTO t (n) VALUES (6)"); !done)
                        return cm::unexpected(done.error());
                    return base.last_insert_id();
                });
            });
            BOOST_TEST(id.value() == 2);
            auto const refused = co_await db.run(insert(-1));
            BOOST_TEST((!refused && refused.error().kind == ErrorKind::constraint));
            BOOST_TEST((std::this_thread::get_id() == here)); // back where it was
        }());
    });
}

// The point of it all: a database that takes long holds nobody.
BOOST_AUTO_TEST_CASE(a_slow_database_holds_nobody)
{
    asio::io_context io;
    AsyncDatabase db{Database::open_in_memory().value()};
    int ticks = 0;
    bool answered = false;
    asio::co_spawn(
        io,
        [&]() -> awaitable<void> {
            auto const done = co_await db.run([](Database&) -> Done {
                std::this_thread::sleep_for(300ms);
                return 1;
            });
            answered = done.has_value();
        },
        asio::detached);
    asio::co_spawn(
        io,
        [&]() -> awaitable<void> {
            asio::steady_timer timer{io};
            while (!answered)
            {
                ++ticks;
                timer.expires_after(10ms);
                co_await timer.async_wait(asio::use_awaitable);
            }
        },
        asio::detached);
    io.run();
    BOOST_TEST(answered);
    BOOST_TEST(ticks >= 10);
}

BOOST_AUTO_TEST_CASE(works_run_in_the_order_they_were_asked)
{
    on_each_engine([](Place const& place) {
        asio::io_context io;
        AsyncDatabase db{place.open()};
        std::vector<std::int64_t> seen;
        for (int i = 0; i < 200; ++i)
            asio::co_spawn(
                io,
                [&, i]() -> awaitable<void> {
                    auto const total = co_await db.run([i](Database& base) -> cm::expected<std::optional<std::int64_t>, Error> {
                        if (auto const done = insert(i)(base); !done)
                            return cm::unexpected(done.error());
                        return count()(base);
                    });
                    seen.push_back(total.value().value_or(-1));
                },
                asio::detached);
        io.run();
        BOOST_REQUIRE(seen.size() == 200u);
        for (std::size_t i = 0; i < seen.size(); ++i)
            BOOST_TEST(seen[i] == static_cast<std::int64_t>(i) + 1);
    });
}

BOOST_AUTO_TEST_CASE(a_full_queue_refuses_at_once)
{
    asio::io_context io;
    AsyncDatabase db{Database::open_in_memory().value(), AsyncOptions{.max_waiting = 3}};
    int done = 0;
    int busy = 0;
    for (int i = 0; i < 20; ++i)
        asio::co_spawn(
            io,
            [&]() -> awaitable<void> {
                auto const answer = co_await db.run([](Database&) -> Done {
                    std::this_thread::sleep_for(50ms);
                    return 1;
                });
                if (answer)
                    ++done;
                else if (answer.error().kind == ErrorKind::busy)
                    ++busy;
            },
            asio::detached);
    auto const begun = std::chrono::steady_clock::now();
    io.run();
    BOOST_TEST(done + busy == 20);
    BOOST_TEST(done >= 3);
    BOOST_TEST(done <= 5); // those that waited, and the first that ran
    BOOST_TEST((std::chrono::steady_clock::now() - begun < 2s));
    // It takes works again.
    run(io, [&]() -> awaitable<void> { BOOST_TEST((co_await db.run([](Database&) -> Done { return 7; })).value() == 7); }());
}

BOOST_AUTO_TEST_CASE(an_exception_goes_to_who_asked)
{
    asio::io_context io;
    AsyncDatabase db{Database::open_in_memory().value()};
    BOOST_CHECK_THROW(run(io, [&]() -> awaitable<void> {
        static_cast<void>(co_await db.run([](Database&) -> Done { throw std::runtime_error{"oops"}; }));
    }()),
        std::runtime_error);
    run(io, [&]() -> awaitable<void> { BOOST_TEST((co_await db.run([](Database&) -> Done { return 1; })).has_value()); }());
}

// The program stops: the writes that were asked are done, even if nobody is there for the answer.
BOOST_AUTO_TEST_CASE(what_waits_is_done_at_the_end)
{
    on_each_engine([](Place const& place) {
        if (place.engine == Engine::sqlite)
            return; // in memory: nothing to look at afterwards
        {
            asio::io_context io;
            AsyncDatabase db{place.open()};
            for (int i = 0; i < 50; ++i)
                asio::co_spawn(
                    io, [&, i]() -> awaitable<void> { static_cast<void>(co_await db.run(insert(i))); }, asio::detached);
            io.poll();
        }
        auto again = Database::connect(place.server->options());
        BOOST_REQUIRE(again.has_value());
        BOOST_TEST(count()(*again).value().value_or(0) == 50);
    });
}

BOOST_AUTO_TEST_CASE(a_database_that_does_not_end_is_given_up)
{
    auto const begun = std::chrono::steady_clock::now();
    int ran = 0;
    {
        asio::io_context io;
        AsyncDatabase db{Database::open_in_memory().value(), AsyncOptions{.stop_limit = 200ms}};
        for (int i = 0; i < 100; ++i)
            asio::co_spawn(
                io,
                [&]() -> awaitable<void> {
                    static_cast<void>(co_await db.run([&](Database&) -> Done {
                        std::this_thread::sleep_for(50ms);
                        return ++ran;
                    }));
                },
                asio::detached);
        io.poll();
    }
    BOOST_TEST((std::chrono::steady_clock::now() - begun < 2s));
    BOOST_TEST(ran >= 1);
    BOOST_TEST(ran < 20);
}

// Code that is not asynchronous takes its turn: after what was asked before it, alone, before what comes next.
BOOST_AUTO_TEST_CASE(a_turn_is_in_the_same_queue)
{
    asio::io_context io;
    AsyncDatabase db{Place{Engine::sqlite}.open()};
    auto const ask = [&](int n) {
        asio::co_spawn(
            io,
            [](AsyncDatabase& base, int value) -> awaitable<void> {
                static_cast<void>(co_await base.run([value](Database& given) {
                    std::this_thread::sleep_for(5ms);
                    return insert(value)(given);
                }));
            }(db, n),
            asio::detached);
        io.poll();
    };
    for (int i = 0; i < 5; ++i)
        ask(i);
    {
        auto held = db.hold();
        auto const mine = std::move(held); // moved: still one turn
        BOOST_TEST(count()(mine.database()).value().value_or(0) == 5);
        ask(5);
        std::this_thread::sleep_for(30ms);
        BOOST_TEST(count()(mine.database()).value().value_or(0) == 5); // nothing runs meanwhile
    }
    BOOST_TEST(count()(db.hold().database()).value().value_or(0) == 6);
    io.run();
}

// What the guard refuses does not run; it is asked each time, and never for a turn.
BOOST_AUTO_TEST_CASE(a_guard_refuses_works)
{
    asio::io_context io;
    bool closed = false; // changed between two works only: the coroutine waits for each
    AsyncOptions options;
    options.guard = [&closed](Database&) -> cm::expected<void, Error> {
        if (closed)
            return cm::unexpected(Error{ErrorKind::busy, 0, "closed"});
        return {};
    };
    AsyncDatabase db{Place{Engine::sqlite}.open(), options};
    run(io, [&]() -> awaitable<void> {
        BOOST_TEST((co_await db.run(insert(1))).has_value());
        closed = true;
        auto const refused = co_await db.run(insert(2));
        BOOST_TEST((!refused && refused.error().message == "closed"));
        BOOST_TEST(count()(db.hold().database()).value().value_or(0) == 1);
        closed = false;
        BOOST_TEST((co_await db.run(insert(3))).has_value());
    }());
    BOOST_TEST(count()(db.hold().database()).value().value_or(0) == 2);
}

BOOST_AUTO_TEST_SUITE_END()
