// SPDX-License-Identifier: MIT
#include "Output.h"

#include <algorithm>
#include <utility>

namespace cm::log::detail
{

namespace
{

constexpr std::size_t line_cost = sizeof(Line) + 64; // besides its text

ChannelData const the_log{"log", {}, false}; // what an output says of itself

} // namespace

Output::Output(std::unique_ptr<Writer> writer, Level wanted, std::vector<std::string> channels, std::size_t max_bytes)
    : level(wanted), m_channels(std::move(channels)), m_shared(std::make_shared<Shared>())
{
    m_shared->writer = std::move(writer);
    m_shared->max_bytes = max_bytes;
    m_thread = std::thread{[shared = m_shared] { shared->run(); }};
}

Output::~Output()
{
    auto& shared = *m_shared;
    std::unique_lock lock{shared.mutex};
    shared.stopping = true; // no line comes in any more
    shared.wake.notify_one();
    if (shared.done.wait_for(lock, shared.writer->patience(), [&] { return shared.ended; }))
    {
        lock.unlock();
        m_thread.join();
        return;
    }
    shared.abandoned = true;
    shared.writer->give_up();
    bool const ended = shared.done.wait_for(lock, std::chrono::milliseconds{500}, [&] { return shared.ended; });
    lock.unlock();
    if (ended)
        m_thread.join();
    else
        m_thread.detach(); // inside a write() that does not come back
}

bool Output::wants(ChannelData const& channel, Level wanted) const noexcept
{
    if (wanted > level.load(std::memory_order_relaxed))
        return false;
    return m_channels.empty() ? !channel.is_private : std::ranges::find(m_channels, channel.name) != m_channels.end();
}

void Output::push(std::shared_ptr<Line const> const& line) noexcept
{
    auto& shared = *m_shared;
    bool wake = false;
    try
    {
        std::lock_guard const lock{shared.mutex};
        auto const cost = line_cost + line->text.size();
        // Once a line is lost, all are until the thread takes the queue: the notice then stands at the right place.
        if (shared.stopping || shared.missing > 0 || (!shared.queue.empty() && shared.bytes + cost > shared.max_bytes))
        {
            ++shared.missing;
            ++shared.lost;
            return;
        }
        shared.queue.push_back(line);
        shared.bytes += cost;
        wake = shared.queue.size() == 1;
        ++shared.pushed;
    }
    catch (...) // out of memory
    {
        ++shared.lost;
        return;
    }
    if (wake)
        shared.wake.notify_one();
}

bool Output::flush(std::chrono::steady_clock::time_point until) noexcept
{
    auto& shared = *m_shared;
    std::unique_lock lock{shared.mutex};
    auto const wanted = shared.pushed.load();
    return shared.done.wait_until(lock, until, [&] { return shared.written.load() >= wanted; });
}

// Writes the lines, then says how many are missing after them. How many were lost on the way: a full disk, no memory.
std::size_t Output::Shared::write(std::vector<std::shared_ptr<Line const>> const& batch, std::uint64_t after) noexcept
{
    std::size_t failed = 0;
    std::lock_guard const writing{writer_mutex};
    for (auto const& line : batch)
    {
        if (abandoned)
            return batch.size();
        try
        {
            writer->write(*line);
        }
        catch (...)
        {
            ++failed;
        }
    }
    try
    {
        if (after > 0 && !abandoned)
            writer->write(Line{Level::warning, &the_log, std::chrono::system_clock::now(), 0,
                "... " + std::to_string(after) + " lines are missing here: this output did not keep up"});
        writer->flush();
    }
    catch (...) // what the file kept to write at once is gone with it
    {
        failed = std::max<std::size_t>(batch.size(), 1);
    }
    return failed;
}

void Output::Shared::run() noexcept
{
    std::vector<std::shared_ptr<Line const>> batch;
    std::uint64_t unsaid = 0; // lines that are missing, and that no notice told yet
    std::unique_lock lock{mutex};
    while (true)
    {
        wake.wait(lock, [this] { return stopping || !queue.empty(); });
        if (queue.empty() || abandoned)
            break; // stopping, and nothing waits
        batch.swap(queue);
        bytes = 0;
        unsaid += std::exchange(missing, 0);
        lock.unlock();
        if (auto const failed = write(batch, unsaid); failed == 0)
            unsaid = 0;
        else
        {
            unsaid += failed;
            lost += failed;
        }
        auto const count = batch.size();
        batch.clear();
        lock.lock();
        written += count;
        done.notify_all();
    }
    ended = true;
    done.notify_all();
}

} // namespace cm::log::detail
