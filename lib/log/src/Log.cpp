// SPDX-License-Identifier: MIT
#include <cm/log/Log.h>

#include "Output.h"
#include "Prompt.h"

#include <spdlog/details/os.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <future>
#include <map>
#include <mutex>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <ctime>
#include <unistd.h>
#endif

namespace cm::log
{

namespace
{

constexpr std::size_t screen_queue = std::size_t{4} << 20U; // some 15 000 lines: nobody reads more
constexpr std::size_t file_queue = std::size_t{64} << 20U;  // a disk that stalls for a while loses nothing
constexpr std::array level_names{std::string_view{"error"}, std::string_view{"warning"}, std::string_view{"info"},
    std::string_view{"basic"}, std::string_view{"detail"}, std::string_view{"debug"}};

detail::ChannelData const main_channel;

} // namespace

std::string_view to_string(Level level) noexcept
{
    auto const index = static_cast<std::size_t>(level);
    return index < level_names.size() ? level_names[index] : "?";
}

std::optional<Level> parse_level(std::string_view text) noexcept
{
    for (std::size_t i = 0; i < level_names.size(); ++i)
        if (level_names[i] == text)
            return static_cast<Level>(i);
    return std::nullopt;
}

// --- Output -----------------------------------------------------------------------------------------------------

void Output::set_level(Level level) noexcept
{
    if (auto const output = m_output.lock())
        output->level = level;
}

Level Output::level() const noexcept
{
    auto const output = m_output.lock();
    return output ? output->level.load() : Level::error;
}

bool Output::set_pattern(std::string const& pattern) noexcept
{
    try
    {
        auto const output = m_output.lock();
        if (output)
            output->change([&](detail::Writer& writer) { writer.set_pattern(pattern); });
        return output != nullptr;
    }
    catch (...)
    {
        return false;
    }
}

void Output::set_colors(Colors const& colors) noexcept
{
    if (auto const output = m_output.lock())
        output->change([&](detail::Writer& writer) { writer.set_colors(colors); });
}

std::uint64_t Output::lost() const noexcept
{
    auto const output = m_output.lock();
    return output ? output->lost() : 0;
}

// --- Log --------------------------------------------------------------------------------------------------------

namespace detail
{

struct State
{
    mutable std::mutex mutex; // the lists; and two lines are in the same order in every output
    std::map<std::string, std::unique_ptr<ChannelData>, std::less<>> channels; // before the outputs, whose last lines use them
    std::vector<std::shared_ptr<Output>> outputs;
    std::shared_ptr<Prompt> prompt;
    std::weak_ptr<Output> prompt_screen;

    std::shared_ptr<Output> add(std::unique_ptr<Writer> writer, Level level, std::vector<std::string> const& names, std::size_t max_bytes)
    {
        auto output = std::make_shared<Output>(std::move(writer), level, names, max_bytes);
        std::lock_guard const lock{mutex};
        return outputs.emplace_back(std::move(output));
    }
};

} // namespace detail

// The outputs to save when the program crashes: a fixed place, which a signal handler may read.
namespace
{

constexpr std::size_t max_saved = 64;
std::array<std::atomic<detail::Output*>, max_saved> saved{};

void remember(detail::Output* output) noexcept
{
    for (auto& place : saved)
    {
        detail::Output* none = nullptr;
        if (place.compare_exchange_strong(none, output))
            return;
    }
}

void forget(detail::Output const* output) noexcept
{
    for (auto& place : saved)
        if (place.load() == output)
            place = nullptr;
}

void wait_a_little() noexcept
{
#ifdef _WIN32
    ::Sleep(5);
#else
    timespec const time{0, 5'000'000};
    ::nanosleep(&time, nullptr);
#endif
}

// The outputs' threads still run, and write: this one only waits, which a signal handler may do.
void wait_for_all() noexcept
{
    for (int turn = 0; turn < 200; ++turn)
    {
        bool idle = true;
        for (auto const& place : saved)
            if (auto const* const output = place.load(); output != nullptr && !output->is_own_thread() && !output->idle())
                idle = false;
        if (idle)
            return;
        wait_a_little();
    }
}

#ifdef _WIN32

LPTOP_LEVEL_EXCEPTION_FILTER previous_filter = nullptr;

LONG WINAPI on_crash(EXCEPTION_POINTERS* what)
{
    wait_for_all();
    detail::restore_terminal();
    return previous_filter != nullptr ? previous_filter(what) : EXCEPTION_CONTINUE_SEARCH;
}

void(__cdecl* previous_abort)(int) = SIG_DFL;

// abort() and std::terminate() do not go through the filter.
void __cdecl on_abort(int signal)
{
    wait_for_all();
    detail::restore_terminal();
    std::signal(SIGABRT, previous_abort);
    if (previous_abort != SIG_DFL && previous_abort != SIG_IGN)
        previous_abort(signal);
    // abort() goes on when this returns
}

void catch_crashes() noexcept
{
    // Never their own previous ones.
    if (auto const filter = ::SetUnhandledExceptionFilter(&on_crash); filter != &on_crash)
        previous_filter = filter;
    if (auto const handler = std::signal(SIGABRT, &on_abort); handler != &on_abort)
        previous_abort = handler;
}

#else

constexpr std::array crash_signals{SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL};
std::array<struct sigaction, crash_signals.size()> previous{};

void on_crash(int signal)
{
    auto const error = errno;
    wait_for_all(); // each thread that crashes: the first one to go on ends the program
    detail::restore_terminal();
    // As before us: raised again, blocked until this handler returns.
    for (std::size_t i = 0; i < crash_signals.size(); ++i)
        if (crash_signals[i] == signal)
            ::sigaction(signal, &previous[i], nullptr);
    errno = error;
    ::raise(signal);
}

void catch_crashes() noexcept
{
    struct sigaction action{};
    action.sa_handler = &on_crash;
    action.sa_flags = SA_ONSTACK;
    sigemptyset(&action.sa_mask); // a macro on macOS: no :: before it
    for (std::size_t i = 0; i < crash_signals.size(); ++i)
    {
        struct sigaction now{};
        ::sigaction(crash_signals[i], nullptr, &now);
        if (now.sa_handler == &on_crash) // never its own previous one
            continue;
        previous[i] = now;
        ::sigaction(crash_signals[i], &action, nullptr);
    }
}

#endif

} // namespace

Log::Log() : m_state(std::make_unique<detail::State>()) {}

Log::~Log()
{
    close_console();
    for (auto const& output : m_state->outputs)
        forget(output.get());
}

Output Log::add_screen(ScreenOptions const& options)
{
    auto const output = m_state->add(detail::make_screen(options), options.level, options.channels,
        detail::screen_is_terminal() ? screen_queue : file_queue); // redirected, it is a file or somebody's journal
    remember(output.get());
    return Output{output};
}

std::optional<Output> Log::add_file(FileOptions const& options, std::string* why)
{
    try
    {
        auto const output = m_state->add(detail::make_file(options), options.level, options.channels, file_queue);
        remember(output.get());
        return Output{output};
    }
    catch (std::exception const& e)
    {
        if (why != nullptr)
            *why = e.what();
        return std::nullopt;
    }
}

Output Log::add_function(FunctionOptions options)
{
    auto const level = options.level;
    auto const channels = options.channels;
    auto const output = m_state->add(detail::make_function(std::move(options)), level, channels, screen_queue);
    remember(output.get());
    return Output{output};
}

void Log::remove(Output const& output)
{
    auto gone = output.m_output.lock();
    if (!gone)
        return;
    forget(gone.get());
    std::lock_guard const lock{m_state->mutex};
    std::erase(m_state->outputs, gone);
}

bool Log::open_console(Output const& screen, ConsoleOptions options)
{
    auto const output = screen.m_output.lock();
    if (!output || m_state->prompt)
        return false;
    auto prompt = detail::Prompt::open(std::move(options));
    if (!prompt)
        return false;
    output->change([&](detail::Writer& writer) { writer.set_prompt(prompt); });
    m_state->prompt = std::move(prompt);
    m_state->prompt_screen = output;
    return true;
}

bool ask_secret(std::string_view question, std::function<void(std::optional<std::string> const& secret)> answer)
{
    auto* const prompt = detail::Prompt::of_this_thread();
    return prompt != nullptr && prompt->ask(question, std::move(answer));
}

std::optional<std::string> read_secret(std::string_view question)
{
    std::promise<std::optional<std::string>> given;
    bool answered = false; // of the prompt's thread
    detail::Prompt::Question asked{detail::LineEditor{question, true}, [&](std::optional<std::string> const& secret) {
                                       if (!std::exchange(answered, true))
                                           given.set_value(secret);
                                   }};
    ConsoleOptions options;
    options.prompt.clear();
    auto const prompt = detail::Prompt::open(std::move(options), std::move(asked));
    if (!prompt)
        return std::nullopt;
    auto secret = given.get_future().get();
    prompt->close();
    return secret;
}

bool input_is_typed() noexcept
{
#ifdef _WIN32
    DWORD mode = 0;
    return ::GetConsoleMode(::GetStdHandle(STD_INPUT_HANDLE), &mode) != 0;
#else
    return ::isatty(STDIN_FILENO) != 0;
#endif
}

void Log::close_console() noexcept
{
    auto const prompt = std::exchange(m_state->prompt, nullptr);
    if (!prompt)
        return;
    // The last lines come above the line; the screen keeps its share of the prompt, closed, which changes nothing any more.
    if (auto const output = m_state->prompt_screen.lock())
        static_cast<void>(output->flush(std::chrono::steady_clock::now() + std::chrono::seconds{1}));
    prompt->close();
}

void Log::print(Output const& output, std::string_view text) noexcept
{
    if (text.ends_with('\n')) // the writers add it
        text.remove_suffix(1);
    try
    {
        std::lock_guard const lock{m_state->mutex};
        if (auto const to = output.m_output.lock())
            to->push(std::make_shared<detail::Line const>(detail::Line{
                Level::info, &detail::plain_text, std::chrono::system_clock::now(), 0, std::string{text}}));
    }
    catch (...) // NOLINT(bugprone-empty-catch): out of memory; the text is lost
    {
    }
}

Channel Log::channel(std::string_view name, std::string_view tag, bool private_channel)
{
    std::lock_guard const lock{m_state->mutex};
    auto found = m_state->channels.find(name);
    if (found == m_state->channels.end())
        found = m_state->channels
                    .emplace(std::string{name},
                        std::make_unique<detail::ChannelData>(
                            detail::ChannelData{std::string{name}, std::string{tag}, private_channel}))
                    .first;
    return Channel{found->second.get()};
}

bool Log::enabled(Level level) const noexcept
{
    return enabled(Channel{}, level);
}

bool Log::enabled(Channel channel, Level level) const noexcept
{
    auto const& data = channel.m_data != nullptr ? *channel.m_data : main_channel;
    std::lock_guard const lock{m_state->mutex};
    return std::ranges::any_of(m_state->outputs, [&](auto const& output) { return output->wants(data, level); });
}

void Log::write(Channel channel, Level level, std::string_view text) noexcept
{
    auto const& data = channel.m_data != nullptr ? *channel.m_data : main_channel;
    try
    {
        std::lock_guard const lock{m_state->mutex};
        std::shared_ptr<detail::Line const> line;
        for (auto const& output : m_state->outputs)
        {
            if (!output->wants(data, level))
                continue;
            if (!line)
                line = std::make_shared<detail::Line const>(detail::Line{
                    level, &data, std::chrono::system_clock::now(), spdlog::details::os::thread_id(), std::string{text}});
            output->push(line);
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch): out of memory; the line is lost
    {
    }
}

bool Log::flush(std::chrono::milliseconds limit) noexcept
{
    auto const until = std::chrono::steady_clock::now() + limit;
    try
    {
        std::vector<std::shared_ptr<detail::Output>> outputs;
        {
            std::lock_guard const lock{m_state->mutex};
            outputs = m_state->outputs;
        }
        bool all = true; // the others write meanwhile
        for (auto const& output : outputs)
            all = output->flush(until) && all;
        return all;
    }
    catch (...) // out of memory
    {
        return false;
    }
}

void Log::save_on_crash() noexcept
{
    static std::mutex one;
    std::lock_guard const lock{one};
    catch_crashes();
}

} // namespace cm::log
