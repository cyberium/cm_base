// SPDX-License-Identifier: MIT
// The log of a server: lines that go to a screen, to files, or to a function, each with its own level, look and pace.
//
//     cm::log::Log log;
//     auto screen = log.add_screen({});                              // colours when it is a terminal
//     auto file = log.add_file({.path = "Server.log", .rotation = cm::log::Daily{.keep = 14}});
//     log.write(cm::log::Level::info, "World server ready");
//
//     auto const db = log.channel("db", "DB: ");                     // a subject
//     log.add_file({.path = "DBErrors.log", .channels = {"db"}});    // a file for it alone
//     log.write(db, cm::log::Level::error, "No spell 1234");         // in the three
//
// Who writes a line never waits. Each output has a queue and a thread of its own: a terminal that takes nothing (text selected
// in its window, Ctrl-S) or a slow disk holds neither the server nor the other outputs. An output that is too far behind
// loses lines, and says how many at the place where they are missing.
//
// The look of the lines (patterns) is spdlog's, which this header does not show.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace cm::log
{

enum class Level : std::uint8_t
{
    error,
    warning,
    info, // what is always worth a line
    basic,
    detail,
    debug,
};

[[nodiscard]] std::string_view to_string(Level level) noexcept;
[[nodiscard]] std::optional<Level> parse_level(std::string_view text) noexcept;

// The sixteen colours of every terminal; `none` leaves the text as it is.
enum class Color : std::uint8_t
{
    none,
    black,
    red,
    green,
    yellow,
    blue,
    magenta,
    cyan,
    white,
    bright_black,
    bright_red,
    bright_green,
    bright_yellow,
    bright_blue,
    bright_magenta,
    bright_cyan,
    bright_white,
};

struct Colors
{
    Color error = Color::bright_red;
    Color warning = Color::bright_yellow;
    Color info = Color::none;
    Color basic = Color::none;
    Color detail = Color::cyan;
    Color debug = Color::bright_black;
};

// Patterns are spdlog's: %Y-%m-%d %H:%M:%S.%e the time, %l the level, %n the channel's name, %t the thread, %v the text, %^
// and %$ where the colour begins and ends (https://github.com/gabime/spdlog/wiki/Custom-formatting). And one of ours: %K,
// the tag of the channel ("DB: ").
inline constexpr char const* default_pattern = "%Y-%m-%d %H:%M:%S.%e %^%-7l%$ %K%v";

enum class UseColor : std::uint8_t
{
    automatic, // when the screen is a terminal, unless the variable NO_COLOR is set
    always,
    never,
};

// `channels`: those the output shows; empty: all but the private ones.
struct ScreenOptions
{
    Level level = Level::info;
    std::string pattern = default_pattern;
    std::vector<std::string> channels = {};
    UseColor use_color = UseColor::automatic;
    Colors colors = {};
    bool errors_to_stderr = false; // the lines of Level::error; the others go to stdout
};

struct BySize // Server.log, then Server.1.log, Server.2.log...
{
    std::size_t max_bytes = std::size_t{50} << 20U;
    std::size_t keep = 10; // files besides the current one
};
struct Daily // Server.log is today's; at midnight, or at the next start, it becomes Server_2026-12-24.log
{
    std::uint16_t keep = 7; // days; older ones are deleted. 0: never
};

struct FileOptions
{
    std::filesystem::path path;
    Level level = Level::info;
    std::string pattern = default_pattern;
    std::vector<std::string> channels = {};
    std::variant<std::monostate, BySize, Daily> rotation = {};
    // The size of the file, and of each one of Daily: when it is reached, the oldest lines are removed from it, a tenth at a
    // time. 0: no limit. Not with BySize; 4096 at least.
    std::size_t max_bytes = 0;
    bool append = true;        // false: emptied first (not with BySize)
    bool private_file = false; // readable by its owner only (POSIX)
};

// What a program sends elsewhere: a remote console, a page, the system's log... Called by the output's thread.
struct FunctionOptions
{
    Level level = Level::info;
    std::string pattern = default_pattern; // the line ends with a newline
    std::vector<std::string> channels = {};
    std::function<void(Level, std::string_view line)> call;
};

// A line to type commands, always at the bottom of the terminal, under the log. History (up, down), Tab.
struct ConsoleOptions
{
    std::string prompt = "> ";
    // Called by the console's thread with a line that was typed: it gives it to who runs the commands, and comes back.
    std::function<void(std::string const& line)> command;
    // Whole lines that begin with this one, for Tab. The same thread.
    std::function<std::vector<std::string>(std::string const& line)> complete = {};
};

// Asks for a password in place of the prompt: stars are shown, nothing goes to the history. `answer` gets it, or nothing when
// the user gave up with Ctrl-C, which does not stop the program then; the console's thread. To be called from `command` or
// from another answer: false anywhere else. A console that closes forgets its question.
bool ask_secret(std::string_view question, std::function<void(std::optional<std::string> const& secret)> answer);

// The same for a command, which has no Log nor console: asks in the terminal, and waits for the answer. Nothing when the user
// gave up, or without a terminal to type in.
[[nodiscard]] std::optional<std::string> read_secret(std::string_view question);
// Whether what the program reads is typed, and not a file or a pipe.
[[nodiscard]] bool input_is_typed() noexcept;

namespace detail
{
struct ChannelData;
class Output;
struct State;
} // namespace detail

// A subject of the log. Costs nothing to copy; lives as long as the Log.
class Channel
{
public:
    Channel() = default; // the main one: no name, no tag

private:
    friend class Log;
    explicit Channel(detail::ChannelData const* data) noexcept : m_data(data) {}
    detail::ChannelData const* m_data = nullptr;
};

// An output of the log, to change it while the program runs. Does nothing once the output is removed.
class Output
{
public:
    Output() = default;
    void set_level(Level level) noexcept;
    [[nodiscard]] Level level() const noexcept;
    // These two wait for the line being written, however long. False: the pattern stays as it was.
    bool set_pattern(std::string const& pattern) noexcept;
    void set_colors(Colors const& colors) noexcept;
    // Lines that could not be written: the output was too far behind, the disk was full.
    [[nodiscard]] std::uint64_t lost() const noexcept;

private:
    friend class Log;
    explicit Output(std::weak_ptr<detail::Output> output) noexcept : m_output(std::move(output)) {}
    std::weak_ptr<detail::Output> m_output;
};

// Its threads do not follow a fork(): a program that becomes a daemon makes its Log afterwards.
class Log
{
public:
    Log();
    Log(Log const&) = delete;
    Log& operator=(Log const&) = delete;
    // Writes what waits; an output that takes nothing is given up: a terminal after 2 seconds, a file after 10.
    ~Log();

    Output add_screen(ScreenOptions const& options);
    // Nothing when the file cannot be opened: `why` says it.
    std::optional<Output> add_file(FileOptions const& options, std::string* why = nullptr);
    Output add_function(FunctionOptions options);
    // Writes what waits there first.
    void remove(Output const& output);

    // Opens the console on this screen. False when there is no terminal to type in (a service, a pipe, a job in the
    // background, a Windows before 10): nothing changes then. Ctrl-C stays what the program makes of it. One per program.
    bool open_console(Output const& screen, ConsoleOptions options);
    // The terminal is as it was before, also when the program ends or crashes (with save_on_crash). Not from a callback.
    void close_console() noexcept;
    // Text for one output alone, as it is, in its place among the lines of the log: the answer to a command.
    void print(Output const& output, std::string_view text) noexcept;

    // The channel of that name, made at the first call. `private_channel`: only in the outputs that name it (a journal of
    // commands, of characters...).
    Channel channel(std::string_view name, std::string_view tag = {}, bool private_channel = false);

    // Whether a line would be written somewhere: asked before preparing an expensive one.
    [[nodiscard]] bool enabled(Level level) const noexcept;
    [[nodiscard]] bool enabled(Channel channel, Level level) const noexcept;
    void write(Level level, std::string_view text) noexcept { write(Channel{}, level, text); }
    void write(Channel channel, Level level, std::string_view text) noexcept;

    // Waits until what was written before is out. False: it took longer.
    bool flush(std::chrono::milliseconds limit = std::chrono::seconds{10}) noexcept;

    // When the program crashes (SIGSEGV, SIGABRT..., an unhandled exception of Windows), what waits is written first, for a
    // second at most; then the crash goes on as before (core file, handler that was there). Not for a stack overflow: it
    // leaves no room for a handler. Called again, it takes its place back if another handler took it.
    void save_on_crash() noexcept;

private:
    std::unique_ptr<detail::State> m_state;
};

} // namespace cm::log
