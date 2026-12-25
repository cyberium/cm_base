// SPDX-License-Identifier: MIT
// A Database on a thread of its own: who asks does not wait, whatever the engine and however slow it is.
//
//     AsyncDatabase db{std::move(opened)};
//     auto const name = co_await db.run([id](Database& base) { return read_name(base, id); });
//     if (!name)
//         ... // name.error(), as from the Database itself
//
// - The work is a function that takes the Database and returns a cm::expected<T, Error>. It runs on the database's thread,
//   from its start to its end alone: a transaction is one work. The coroutine goes on where it was (its executor).
// - In order: works run one by one, as they were asked. What a work wrote, every later one sees.
// - Who asks waits as long as it takes. Only a flood is refused (ErrorKind::busy), past `max_waiting` works: it guards the
//   memory, no normal load comes near it.
// - A guard may be given (AsyncOptions::guard): asked before each work, on the database's thread. When it returns an error,
//   the work does not run and who asked gets that error.
// - At the end: the destructor runs what waits (writes that were asked are not lost), for `stop_limit` at most, then
//   refuses the rest.
//
// Rules for the work: it returns values, never a Statement or a Transaction (they stay on their thread). What it captures by
// reference must live until the answer: the coroutine's own variables do, as long as the AsyncDatabase is destroyed before
// the io_context (declare it after).
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/store/Database.h>
#include <cm/store/Error.h>

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/associated_executor.hpp>
#include <boost/asio/async_result.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/use_awaitable.hpp>

#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace cm::store
{

struct AsyncOptions
{
    std::size_t max_waiting = 100'000;
    std::chrono::milliseconds stop_limit = std::chrono::seconds{10};
    std::function<cm::expected<void, Error>(Database&)> guard = {}; // none: every work runs. Must not throw
};

namespace detail
{

// A work and who waits for it.
class Task
{
public:
    Task() = default;
    Task(Task const&) = delete;
    Task& operator=(Task const&) = delete;
    virtual ~Task() = default;
    virtual void run(Database& db) noexcept = 0;
    virtual void refuse(Error error) noexcept = 0;
    [[nodiscard]] virtual bool guarded() const noexcept { return true; }
};

template <class T>
inline constexpr bool stays_on_its_thread = std::is_same_v<T, Statement> || std::is_same_v<T, Transaction>;

template <class R>
struct WorkResult
{
    static constexpr bool ok = false;
};
template <class T>
struct WorkResult<cm::expected<T, Error>>
{
    static constexpr bool ok = !stays_on_its_thread<T>;
};

template <class Work, class Handler, class Result>
class WorkTask final : public Task
{
public:
    WorkTask(Work work, Handler handler)
        : m_work(std::move(work)), m_handler(std::move(handler)),
          m_guard(boost::asio::make_work_guard(boost::asio::get_associated_executor(m_handler)))
    {
    }

    void run(Database& db) noexcept override
    {
        std::optional<Result> result;
        std::exception_ptr thrown;
        try
        {
            result.emplace(std::invoke(m_work, db));
        }
        catch (...)
        {
            thrown = std::current_exception(); // for the coroutine
        }
        answer(std::move(thrown), std::move(result));
    }
    void refuse(Error error) noexcept override { answer(nullptr, Result{cm::unexpected(std::move(error))}); }

private:
    void answer(std::exception_ptr thrown, std::optional<Result> result) noexcept
    {
        auto const executor = m_guard.get_executor();
        boost::asio::post(executor,
            [handler = std::move(m_handler), thrown = std::move(thrown), result = std::move(result)]() mutable {
                std::move(handler)(std::move(thrown), std::move(result));
            });
        m_guard.reset();
    }

    Work m_work;
    Handler m_handler;
    // The io_context does not run out of work while the answer is awaited.
    boost::asio::executor_work_guard<boost::asio::associated_executor_t<Handler>> m_guard;
};

} // namespace detail

class AsyncDatabase
{
public:
    explicit AsyncDatabase(Database db, AsyncOptions const& options = {});
    AsyncDatabase(AsyncDatabase const&) = delete;
    AsyncDatabase& operator=(AsyncDatabase const&) = delete;
    ~AsyncDatabase();

    // An exception thrown by the work comes out of the co_await.
    template <class Work, class Result = std::invoke_result_t<Work&, Database&>>
    [[nodiscard]] boost::asio::awaitable<Result> run(Work work)
    {
        static_assert(detail::WorkResult<Result>::ok,
            "the work returns a cm::expected<T, Error>, T being neither a Statement nor a Transaction");
        auto result = co_await boost::asio::async_initiate<boost::asio::use_awaitable_t<> const,
            void(std::exception_ptr, std::optional<Result>)>(
            [this](auto handler, Work given) {
                push(std::make_unique<detail::WorkTask<Work, decltype(handler), Result>>(
                    std::move(given), std::move(handler)));
            },
            boost::asio::use_awaitable, std::move(work));
        co_return std::move(*result);
    }

    // The Database itself, for the thread that asks: waits for its turn in the same queue (however long), then keeps the
    // database's thread still until the Held goes. The guard is not asked. For what is not asynchronous: a start, an end, code not converted yet.
    // Never twice at once in a thread: it would wait for itself.
    class Held
    {
    public:
        Held(Held&& other) noexcept : m_database(other.m_database), m_release(std::exchange(other.m_release, std::nullopt)) {}
        Held& operator=(Held&&) = delete;
        Held(Held const&) = delete;
        Held& operator=(Held const&) = delete;
        ~Held();
        // The same object at every turn: a reference to it may be kept, but used during a turn only.
        [[nodiscard]] Database& database() const noexcept { return *m_database; }

    private:
        friend class AsyncDatabase;
        Held(Database& db, std::promise<void> release) noexcept : m_database(&db), m_release(std::move(release)) {}
        Database* m_database;
        std::optional<std::promise<void>> m_release;
    };
    [[nodiscard]] Held hold();

    [[nodiscard]] Engine engine() const noexcept { return m_engine; }
    // Works that wait, besides the one that runs.
    [[nodiscard]] std::size_t waiting() const;

private:
    void push(std::unique_ptr<detail::Task> task, bool whatever_waits = false);

    struct State;
    Engine m_engine;
    std::unique_ptr<State> m_state;
};

} // namespace cm::store
