// SPDX-License-Identifier: MIT
#include <cm/store/AsyncDatabase.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace cm::store
{

struct AsyncDatabase::State
{
    State(Database given, AsyncOptions const& wanted) : db(std::move(given)), options(wanted) {}

    void work()
    {
        std::unique_lock lock{mutex};
        while (true)
        {
            wake.wait(lock, [this] { return stopping || !queue.empty(); });
            if (queue.empty())
                return;
            auto const task = std::move(queue.front());
            queue.pop_front();
            bool const too_late = stopping && std::chrono::steady_clock::now() >= give_up_at;
            lock.unlock();
            if (too_late)
                task->refuse(Error{ErrorKind::busy, 0, "stopping: the database did not answer in time"});
            else if (auto allowed = options.guard && task->guarded() ? options.guard(db) : cm::expected<void, Error>{}; !allowed)
                task->refuse(std::move(allowed).error());
            else
                task->run(db);
            lock.lock();
        }
    }

    Database db; // of the thread only
    AsyncOptions const options;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::unique_ptr<detail::Task>> queue;
    bool stopping = false;
    std::chrono::steady_clock::time_point give_up_at;
    std::thread thread;
};

AsyncDatabase::AsyncDatabase(Database db, AsyncOptions const& options)
    : m_engine(db.engine()), m_state(std::make_unique<State>(std::move(db), options))
{
    m_state->thread = std::thread{[state = m_state.get()] { state->work(); }};
}

AsyncDatabase::~AsyncDatabase()
{
    {
        std::lock_guard const lock{m_state->mutex};
        m_state->stopping = true;
        m_state->give_up_at = std::chrono::steady_clock::now() + m_state->options.stop_limit;
    }
    m_state->wake.notify_one();
    m_state->thread.join();
}

std::size_t AsyncDatabase::waiting() const
{
    std::lock_guard const lock{m_state->mutex};
    return m_state->queue.size();
}

namespace
{

class HoldTask final : public detail::Task
{
public:
    HoldTask(std::promise<void> turn, std::future<void> release) : m_turn(std::move(turn)), m_release(std::move(release)) {}
    void run(Database&) noexcept override
    {
        m_turn.set_value();
        m_release.wait();
    }
    void refuse(Error) noexcept override { m_turn.set_value(); }
    [[nodiscard]] bool guarded() const noexcept override { return false; }

private:
    std::promise<void> m_turn;
    std::future<void> m_release;
};

} // namespace

AsyncDatabase::Held AsyncDatabase::hold()
{
    std::promise<void> turn;
    std::promise<void> release;
    auto mine = turn.get_future();
    push(std::make_unique<HoldTask>(std::move(turn), release.get_future()), true);
    mine.wait();
    return Held{m_state->db, std::move(release)};
}

AsyncDatabase::Held::~Held()
{
    if (m_release)
        m_release->set_value();
}

void AsyncDatabase::push(std::unique_ptr<detail::Task> task, bool whatever_waits)
{
    {
        std::lock_guard const lock{m_state->mutex};
        if (whatever_waits || m_state->queue.size() < m_state->options.max_waiting)
            m_state->queue.push_back(std::move(task));
    }
    if (task)
        return task->refuse(Error{ErrorKind::busy, 0,
            "the database does not keep up: " + std::to_string(m_state->options.max_waiting) + " requests wait already"});
    m_state->wake.notify_one();
}

} // namespace cm::store
