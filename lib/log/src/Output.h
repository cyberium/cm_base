// SPDX-License-Identifier: MIT
// One output: its queue, its thread, and what writes its lines (a Writer).
#pragma once

#include <cm/log/Log.h>

#include <spdlog/pattern_formatter.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace cm::log::detail
{

struct ChannelData
{
    std::string name;
    std::string tag;
    bool is_private = false;
};

struct Line
{
    Level level = Level::info;
    ChannelData const* channel = nullptr;
    std::chrono::system_clock::time_point time;
    std::size_t thread = 0;
    std::string text;
};

class Prompt;

// The channel of Log::print(): the text as it is, without a pattern.
inline ChannelData const plain_text{"text", {}, false};

// Writes lines; used by the output's thread only. May throw: the line is lost.
class Writer
{
public:
    Writer() = default;
    Writer(Writer const&) = delete;
    Writer& operator=(Writer const&) = delete;
    virtual ~Writer() = default;
    virtual void write(Line const& line) = 0;
    virtual void flush() {}
    virtual void set_pattern(std::string const& pattern) = 0;
    virtual void set_colors(Colors const& /*colors*/) {}
    virtual void set_prompt(std::shared_ptr<Prompt> /*prompt*/) {} // nothing: none
    // How long the end of the program may wait for what is left to write.
    [[nodiscard]] virtual std::chrono::seconds patience() const noexcept { return std::chrono::seconds{10}; }
    // Stop waiting for what takes nothing. From any thread.
    virtual void give_up() noexcept {}
};

// spdlog's message for a line (it points to it), and a formatter that knows our levels and tags.
class Formatter
{
public:
    [[nodiscard]] static spdlog::details::log_msg message(Line const& line);
    // The formatter reads *current while it formats.
    [[nodiscard]] static std::unique_ptr<spdlog::pattern_formatter> make(
        std::string const& pattern, Line const* const* current, char const* eol = "\n");
};

// The thread shares its state (Shared): stuck in a terminal that never answers, it is left behind when the program ends.
class Output
{
public:
    Output(std::unique_ptr<Writer> writer, Level level, std::vector<std::string> channels, std::size_t max_bytes);
    Output(Output const&) = delete;
    Output& operator=(Output const&) = delete;
    ~Output(); // writes what waits, as long as the writer's patience

    [[nodiscard]] bool wants(ChannelData const& channel, Level level) const noexcept;
    void push(std::shared_ptr<Line const> const& line) noexcept;
    [[nodiscard]] bool flush(std::chrono::steady_clock::time_point until) noexcept;

    // Whether all is written. Only reads two atomics: a signal handler may call it.
    [[nodiscard]] bool idle() const noexcept { return m_shared->written.load() >= m_shared->pushed.load(); }
    [[nodiscard]] bool is_own_thread() const noexcept { return std::this_thread::get_id() == m_thread.get_id(); }

    std::atomic<Level> level;
    [[nodiscard]] std::uint64_t lost() const noexcept { return m_shared->lost; }
    // The writer, between two lines.
    template <class F>
    void change(F const& f)
    {
        std::lock_guard const lock{m_shared->writer_mutex};
        f(*m_shared->writer);
    }

private:
    struct Shared
    {
        void run() noexcept;
        std::size_t write(std::vector<std::shared_ptr<Line const>> const& batch, std::uint64_t missing) noexcept;

        std::unique_ptr<Writer> writer;
        std::size_t max_bytes = 0;
        std::mutex writer_mutex;
        std::mutex mutex; // what follows
        std::condition_variable wake;
        std::condition_variable done;
        std::vector<std::shared_ptr<Line const>> queue;
        std::size_t bytes = 0;
        std::uint64_t missing = 0; // lines that found no place, since the last notice
        bool stopping = false;
        bool ended = false;
        std::atomic<bool> abandoned = false; // the channels of the lines are gone
        std::atomic<std::uint64_t> pushed = 0;
        std::atomic<std::uint64_t> written = 0; // of pushed
        std::atomic<std::uint64_t> lost = 0;
    };

    std::vector<std::string> const m_channels;
    std::shared_ptr<Shared> const m_shared;
    std::thread m_thread; // last: it uses the others
};

// Writers.cpp
[[nodiscard]] bool screen_is_terminal() noexcept; // both stdout and stderr
[[nodiscard]] std::unique_ptr<Writer> make_screen(ScreenOptions const& options);
[[nodiscard]] std::unique_ptr<Writer> make_file(FileOptions const& options); // throws when it cannot be opened
[[nodiscard]] std::unique_ptr<Writer> make_function(FunctionOptions options);

} // namespace cm::log::detail
