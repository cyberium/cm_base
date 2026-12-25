// SPDX-License-Identifier: MIT
// The console: what is typed (any system), and what the terminal shows (a pseudo-terminal).
#include <boost/test/unit_test.hpp>

#include <cm/log/Log.h>

#include "LineEditor.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#endif

using namespace cm::log;
using namespace std::chrono_literals;
using detail::Key;
using detail::KeyPress;
using detail::KeyReader;
using detail::LineEditor;

namespace
{

void type(LineEditor& editor, std::string_view bytes)
{
    KeyReader reader;
    for (auto const& key : reader.feed(bytes))
        editor.press(key);
}

} // namespace

BOOST_AUTO_TEST_SUITE(console)

BOOST_AUTO_TEST_CASE(keys_edit_the_line)
{
    LineEditor editor{"> "};
    type(editor, "server inf");
    type(editor, "\x1b[D\x1b[D\x1b[DX\x1b[3~\x7f"); // left x3, X, delete, backspace
    BOOST_TEST(editor.line() == "server nf");
    type(editor, "\x1b[Hé\x1b[Fo\x01\x1bOC\x05!");
    BOOST_TEST(editor.line() == "éserver nfo!");
    type(editor, "\x17");
    BOOST_TEST(editor.line() == "éserver ");
    type(editor, "a b\x1b[D\x0b");
    BOOST_TEST(editor.line() == "éserver a ");
    type(editor, "\x15");
    BOOST_TEST(editor.line().empty());
    type(editor, "\x7f\x1b[3~\x1b[D\x1b[C\x17\x15\x0b"); // nothing to do
    BOOST_TEST(editor.line().empty());
    type(editor, "a\x1b[200~\x1b[1;5D\x02\x1bxb"); // keys we do not use leave nothing in the line
    BOOST_TEST(editor.line().size() == 2u);
}

BOOST_AUTO_TEST_CASE(keys_in_pieces_and_odd_bytes)
{
    KeyReader reader;
    BOOST_TEST(reader.feed("\xc3").empty());
    auto keys = reader.feed("\xa9\x1b");
    BOOST_REQUIRE(keys.size() == 1u);
    BOOST_TEST((keys[0].character == U'é'));
    BOOST_TEST(reader.feed("[").empty());
    keys = reader.feed("A");
    BOOST_REQUIRE(keys.size() == 1u);
    BOOST_TEST((keys[0].key == Key::up));
    BOOST_TEST(reader.feed("\x1b").empty()); // the Escape key alone
    reader.reset();
    BOOST_TEST(reader.feed("a").size() == 1u);
    BOOST_TEST(detail::to_utf8(detail::from_utf8("a\xff\xc3(\xe2\x82\xac\xf0\x9f\x98\x80\xc0\x80z")) == "a(€😀z");
    // Any bytes: no crash, and always UTF-8 that comes back the same.
    unsigned seed = 1;
    LineEditor editor{"> "};
    for (int i = 0; i < 200'000; ++i)
    {
        seed = seed * 1103515245 + 12345;
        char const byte = static_cast<char>(seed >> 16U);
        for (auto const& key : reader.feed({&byte, 1}))
            key.key == Key::enter ? static_cast<void>(editor.take()) : editor.press(key);
        if (i % 100 == 0)
        {
            auto const line = editor.line();
            BOOST_REQUIRE(detail::to_utf8(detail::from_utf8(line)) == line);
            BOOST_REQUIRE(editor.row(20).cursor < 20u);
        }
    }
}

BOOST_AUTO_TEST_CASE(the_history)
{
    LineEditor editor{"> "};
    for (auto const* line : {"one", "two", "two", "  ", ""})
    {
        type(editor, line);
        BOOST_TEST(editor.take() == line);
    }
    type(editor, "thr");
    type(editor, "\x1b[A");
    BOOST_TEST(editor.line() == "two");
    type(editor, "\x1b[A\x1b[A\x1b[A");
    BOOST_TEST(editor.line() == "one");
    type(editor, "\x1b[B\x1b[B\x1b[B");
    BOOST_TEST(editor.line() == "thr"); // what was being typed is not lost
    for (int i = 0; i < 300; ++i)
    {
        type(editor, "\x15" + std::to_string(i));
        editor.take();
    }
    for (int i = 0; i < 500; ++i)
        type(editor, "\x1b[A");
    BOOST_TEST(editor.line() == "100");
}

BOOST_AUTO_TEST_CASE(completion)
{
    std::vector<std::string> const commands{"server info", "server shutdown", "server set motd"};
    LineEditor editor{"> "};
    type(editor, "s");
    BOOST_TEST(editor.complete(commands).empty());
    BOOST_TEST(editor.line() == "server ");
    auto const choices = editor.complete(commands);
    BOOST_TEST((choices == std::vector<std::string>{"info", "set motd", "shutdown"}));
    BOOST_TEST(editor.line() == "server ");
    type(editor, "i");
    BOOST_TEST(editor.complete({"server info"}).empty());
    BOOST_TEST(editor.line() == "server info ");
    BOOST_TEST(editor.complete({}).empty());
}

BOOST_AUTO_TEST_CASE(a_secret_shows_stars)
{
    LineEditor editor{"password: ", true};
    type(editor, "p\xc3\xa9" "ss\x1b[D");
    BOOST_TEST(editor.row(80).text == "password: ****");
    BOOST_TEST(editor.row(80).cursor == 13u);
    BOOST_TEST(editor.take() == "p\xc3\xa9" "ss");
    type(editor, "\x1b[A"); // no history
    BOOST_TEST(editor.line().empty());
    KeyReader reader;
    BOOST_REQUIRE(reader.feed("\x03").size() == 1u);
    BOOST_TEST((reader.feed("\x03")[0].key == Key::cancel));
}

BOOST_AUTO_TEST_CASE(a_row_never_wraps)
{
    LineEditor editor{"mangos>"};
    BOOST_TEST(editor.row(80).text == "mangos>");
    BOOST_TEST(editor.row(80).cursor == 7u);
    for (int i = 0; i < 100; ++i)
        type(editor, i % 3 == 0 ? "漢" : i % 3 == 1 ? "é" : "x");
    for (std::size_t const columns : {1U, 2U, 5U, 15U, 16U, 17U, 40U, 79U, 80U, 300U})
        for (auto const* move : {"\x05", "\x1b[D\x1b[D\x1b[D\x1b[D\x1b[D", "\x01"})
        {
            type(editor, move);
            auto const row = editor.row(columns);
            std::size_t used = 0;
            for (auto const c : detail::from_utf8(row.text))
                used += detail::width(c);
            BOOST_TEST(used < std::max<std::size_t>(columns, 2));
            BOOST_TEST(row.cursor < std::max<std::size_t>(columns, 2));
        }
    BOOST_TEST(detail::width(0x301) == 0u);
}

BOOST_AUTO_TEST_CASE(no_terminal_no_console)
{
    Log log;
    auto const file = log.add_function({.call = [](Level, std::string_view) {}});
    BOOST_TEST(!log.open_console(Output{}, {}));
    log.close_console();
    BOOST_TEST(!ask_secret("password: ", [](std::optional<std::string> const&) {})); // no console's callback
    std::string seen;
    auto const output = log.add_function({.pattern = "[%v]", .call = [&](Level, std::string_view line) { seen += line; }});
    log.print(output, "to it alone\n");
    log.print(Output{}, "to nobody");
    BOOST_TEST(log.flush());
    BOOST_TEST(seen == "[to it alone]\n");
}

#ifndef _WIN32

namespace
{

// What a terminal shows, for the little that we send.
class Screen
{
public:
    void feed(std::string_view text)
    {
        for (char const c : text)
        {
            if (!m_escape.empty())
            {
                m_escape.push_back(c);
                if (m_escape.size() < 3 || (c >= '0' && c <= '9') || c == ';')
                    continue;
                if (c == 'J' || c == 'K')
                    m_rows.back().resize(std::min(m_rows.back().size(), m_column));
                else if (c == 'C')
                    m_column += static_cast<std::size_t>(std::stoi(m_escape.substr(2)));
                else if (c != 'm')
                    m_odd = true;
                m_escape.clear();
            }
            else if (c == '\x1b')
                m_escape = "\x1b";
            else if (c == '\r')
                m_column = 0;
            else if (c == '\n')
                m_rows.emplace_back();
            else
            {
                auto& row = m_rows.back();
                if (row.size() <= m_column)
                    row.resize(m_column + 1, ' ');
                row[m_column++] = c;
            }
        }
    }
    [[nodiscard]] std::string const& last() const { return m_rows.back(); }
    [[nodiscard]] std::size_t column() const { return m_column; }
    [[nodiscard]] std::vector<std::string> const& rows() const { return m_rows; }
    [[nodiscard]] bool odd() const { return m_odd; }

private:
    std::vector<std::string> m_rows{1};
    std::size_t m_column = 0;
    std::string m_escape;
    bool m_odd = false;
};

// A program (a function) in a terminal of its own.
class Terminal
{
public:
    template <class F>
    explicit Terminal(F const& program, char const* kind = "xterm")
    {
        m_master = ::posix_openpt(O_RDWR | O_NOCTTY);
        BOOST_REQUIRE(m_master >= 0);
        BOOST_REQUIRE((::grantpt(m_master) == 0 && ::unlockpt(m_master) == 0));
        std::string const name = ::ptsname(m_master);
        winsize const size{24, 60, 0, 0};
        ::ioctl(m_master, TIOCSWINSZ, &size);
        m_slave = ::open(name.c_str(), O_RDWR | O_NOCTTY);
        ::tcgetattr(m_slave, &m_before);
        BOOST_REQUIRE(::pipe(m_report) == 0);
        std::fflush(nullptr);
        m_pid = ::fork();
        if (m_pid != 0)
            return;
        // The shell: it stays there after the program, whose terminal macOS would take away otherwise.
        ::setsid();
        ::ioctl(m_slave, TIOCSCTTY, 0);
        for (int fd = 0; fd < 3; ++fd)
            ::dup2(m_slave, fd);
        ::close(m_master);
        std::signal(SIGINT, SIG_IGN);
        auto const pid = ::fork();
        if (pid == 0)
        {
            std::signal(SIGINT, SIG_DFL);
            std::signal(SIGSEGV, SIG_DFL); // not that of the tests
            ::setenv("TERM", kind, 1);
            ::unsetenv("NO_COLOR");
            ::_exit(program());
        }
        int status = 0;
        ::waitpid(pid, &status, 0);
        if (::write(m_report[1], &status, sizeof status) == sizeof status)
            ::pause();
        ::_exit(1);
    }
    ~Terminal()
    {
        ::close(m_master); // first: on macOS, a program does not end before its terminal is read, or gone
        ::close(m_slave);
        ::kill(m_pid, SIGKILL);
        ::waitpid(m_pid, nullptr, 0);
        ::close(m_report[0]);
        ::close(m_report[1]);
    }
    Terminal(Terminal const&) = delete;
    Terminal& operator=(Terminal const&) = delete;

    void type(std::string_view keys) const { BOOST_REQUIRE(::write(m_master, keys.data(), keys.size()) == std::ssize(keys)); }
    template <class F>
    bool wait(F const& until, std::chrono::milliseconds limit = 10s)
    {
        auto const end = std::chrono::steady_clock::now() + limit;
        while (!until())
        {
            if (std::chrono::steady_clock::now() > end)
                return false;
            read(20);
        }
        return true;
    }
    bool wait_last(std::string const& row)
    {
        bool const seen = wait([&] { return screen.last() == row; });
        BOOST_TEST(seen, "last row: '" << screen.last() << "', wanted '" << row << "'");
        return seen;
    }
    [[nodiscard]] bool has(std::string const& row) const
    {
        return std::ranges::find(screen.rows(), row) != screen.rows().end();
    }
    int end()
    {
        int status = 0;
        pollfd entry{m_report[0], POLLIN, 0};
        BOOST_REQUIRE(wait([&] { return ::poll(&entry, 1, 0) == 1; }));
        BOOST_REQUIRE(::read(m_report[0], &status, sizeof status) == sizeof status);
        while (read(20))
        {
        }
        return WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
    }
    [[nodiscard]] bool as_before() const
    {
        termios now{};
        ::tcgetattr(m_slave, &now);
        // PENDIN: macOS sets it itself when lines are read whole again.
        auto const changed = (now.c_lflag ^ m_before.c_lflag) & ~static_cast<tcflag_t>(PENDIN);
        BOOST_TEST_MESSAGE("terminal: local flags changed 0x" << std::hex << changed << ", input 0x" << (now.c_iflag ^ m_before.c_iflag) << std::dec);
        return changed == 0 && now.c_iflag == m_before.c_iflag;
    }
    void resize(unsigned short columns) const
    {
        winsize const size{24, columns, 0, 0};
        ::ioctl(m_master, TIOCSWINSZ, &size);
    }

    Screen screen;

private:
    bool read(int wait_ms)
    {
        pollfd entry{m_master, POLLIN, 0};
        if (::poll(&entry, 1, wait_ms) <= 0 || (entry.revents & POLLIN) == 0)
            return false;
        char part[4096];
        auto const size = ::read(m_master, part, sizeof part);
        if (size <= 0)
            return false;
        screen.feed({part, static_cast<std::size_t>(size)});
        return true;
    }

    int m_master = -1;
    int m_slave = -1;
    int m_report[2] = {-1, -1}; // how the program ended
    pid_t m_pid = -1;
    termios m_before{};
};

// A server: `end` ends it, the other commands are answered.
template <class F>
int serve(F meanwhile)
{
    std::atomic<bool> over{false};
    Log log;
    log.save_on_crash();
    auto const screen = log.add_screen({.pattern = "%v", .use_color = UseColor::never});
    if (!log.open_console(screen, {.prompt = "mangos>",
                              .command =
                                  [&](std::string const& line) {
                                      if (line == "end")
                                          over = true;
                                      else if (line == "crash")
                                          std::raise(SIGSEGV);
                                      else if (line == "exit")
                                          std::exit(5);
                                      else if (line == "ask")
                                          ask_secret("password: ", [&](std::optional<std::string> const& first) {
                                              if (!first)
                                                  return log.print(screen, "gave up\n");
                                              ask_secret("again: ", [&, first](std::optional<std::string> const& again) {
                                                  log.print(screen, again == first ? "same\n" : "not the same\n");
                                              });
                                          });
                                      else if (!line.empty())
                                          log.print(screen, "answer: " + line);
                                  },
                              .complete =
                                  [](std::string const& line) {
                                      std::vector<std::string> out;
                                      for (std::string const command : {"server info", "server motd"})
                                          if (command.starts_with(line))
                                              out.push_back(command);
                                      return out;
                                  }}))
        return 9;
    while (!over)
        meanwhile(log);
    log.write(Level::info, "bye");
    log.close_console();
    log.write(Level::info, "after");
    return 3;
}

} // namespace

BOOST_AUTO_TEST_CASE(the_line_stays_under_the_log)
{
    Terminal terminal{[] {
        int n = 0;
        return serve([&](Log& log) {
            log.write(Level::info, "tick " + std::to_string(n++));
            std::this_thread::sleep_for(30ms);
        });
    }};
    terminal.wait_last("mangos>");
    terminal.type("helo\x1b[Dl"); // hel|o → hell|o
    terminal.wait_last("mangos>hello");
    BOOST_TEST(terminal.screen.column() == 11u);
    auto const rows = terminal.screen.rows().size();
    BOOST_TEST(terminal.wait([&] { return terminal.screen.rows().size() > rows + 5; }));
    terminal.wait_last("mangos>hello"); // under the new lines, the cursor where it was
    BOOST_TEST(terminal.screen.column() == 11u);
    terminal.type("\r");
    terminal.wait_last("mangos>");
    BOOST_TEST(terminal.wait([&] { return terminal.has("answer: hello"); }));
    BOOST_TEST(terminal.has("mangos>hello"));
    terminal.type("s\t");
    terminal.wait_last("mangos>server ");
    terminal.type("\t");
    BOOST_TEST(terminal.wait([&] { return terminal.has("info  motd"); }));
    terminal.type("i\t");
    terminal.wait_last("mangos>server info ");
    terminal.type("\x15\x1b[A");
    terminal.wait_last("mangos>hello");
    terminal.type("\x15" "end\r");
    BOOST_TEST(terminal.end() == 3);
    BOOST_TEST(terminal.as_before());
    BOOST_TEST(!terminal.screen.odd());
    // Nothing of the line is left among the others, and none is missing.
    auto const& all = terminal.screen.rows();
    int next = 0;
    for (auto const& row : all)
        if (row.starts_with("tick"))
            BOOST_TEST(row == "tick " + std::to_string(next++));
        else
            BOOST_TEST((row.empty() || row == "mangos>hello" || row == "answer: hello" || row == "mangos>server " ||
                           row == "info  motd" || row == "mangos>end" || row == "bye" || row == "after"),
                row);
    BOOST_REQUIRE(all.size() > 3u);
    BOOST_TEST(all[all.size() - 3] == "bye");
    BOOST_TEST(all[all.size() - 2] == "after");
}

// Everything logged at debug level: the keys still go through at once.
BOOST_AUTO_TEST_CASE(typing_under_a_flood)
{
    Terminal terminal{[] {
        return serve([n = 0](Log& log) mutable {
            for (int i = 0; i < 50; ++i, ++n)
                log.write(Level::info, "line " + std::to_string(n) + std::string(30, '.'));
            std::this_thread::sleep_for(1ms);
        });
    }};
    BOOST_REQUIRE(terminal.wait([&] { return terminal.screen.rows().size() > 5'000; }));
    auto worst = 0ms;
    auto const rows = terminal.screen.rows().size();
    auto const start = std::chrono::steady_clock::now();
    for (int i = 0; i < 40; ++i)
    {
        std::string const word = "word" + std::to_string(i);
        auto const begin = std::chrono::steady_clock::now();
        terminal.type(word);
        BOOST_REQUIRE(terminal.wait([&] { return terminal.screen.last() == "mangos>" + word; }));
        worst = std::max(worst, std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin));
        terminal.type("\x15");
        BOOST_REQUIRE(terminal.wait([&] { return terminal.screen.last() == "mangos>"; }));
        terminal.wait([] { return false; }, 25ms);
    }
    auto const seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    auto const speed = static_cast<double>(terminal.screen.rows().size() - rows) / seconds;
    BOOST_TEST_MESSAGE("a word is seen after " << worst.count() << " ms at worst, under " << speed << " lines per second");
    BOOST_TEST(speed > 2'000);
    BOOST_TEST(worst.count() < 1'000);
    terminal.type("end\r");
    BOOST_TEST(terminal.end() == 3);
    for (auto const& row : terminal.screen.rows())
        if (row.starts_with("line "))
            BOOST_REQUIRE(row.ends_with(std::string(30, '.')));
        else if (row.starts_with("mangos>"))
            BOOST_REQUIRE(row == "mangos>end");
}

BOOST_AUTO_TEST_CASE(the_terminal_comes_back)
{
    auto const quiet = [] { return serve([](Log&) { std::this_thread::sleep_for(5ms); }); };
    for (auto const& [keys, code] : {std::pair{"crash\r", -SIGSEGV}, {"exit\r", 5}, {"\x03", -SIGINT}, {"end\r", 3}})
    {
        Terminal terminal{quiet};
        terminal.wait_last("mangos>");
        BOOST_TEST(!terminal.as_before());
        terminal.type(keys);
        BOOST_TEST(terminal.end() == code);
        if (code != -SIGINT) // nobody handles it here: a server does, and closes the console
            BOOST_TEST(terminal.as_before(), keys);
    }
}

BOOST_AUTO_TEST_CASE(a_password_does_not_show)
{
    Terminal terminal{[] { return serve([](Log& log) { log.write(Level::info, "tick"); std::this_thread::sleep_for(10ms); }); }};
    terminal.wait_last("mangos>");
    terminal.type("ask\r");
    terminal.wait_last("password: ");
    terminal.type("Hidden\t");
    terminal.wait_last("password: ******"); // under the lines of the log, too
    terminal.type("\r");
    terminal.wait_last("again: ");
    terminal.type("Hidden\r");
    BOOST_TEST(terminal.wait([&] { return terminal.has("same"); }));
    terminal.wait_last("mangos>");
    // Ctrl-C leaves the question, not the program; the line is that of the commands again, with their history.
    terminal.type("ask\rHid\x04");
    BOOST_TEST(terminal.wait([&] { return terminal.has("gave up"); }));
    terminal.type("ask\r"); // once the first question is over: between the two, Ctrl-C stops the program
    terminal.wait_last("password: ");
    terminal.type("Hid\x03");
    terminal.wait_last("mangos>");
    BOOST_TEST(terminal.wait([&] { return std::ranges::count(terminal.screen.rows(), "gave up") == 2; }));
    terminal.type("\x1b[A");
    terminal.wait_last("mangos>ask");
    terminal.type("\x15" "end\r");
    BOOST_TEST(terminal.end() == 3);
    BOOST_TEST(terminal.as_before());
    for (auto const& row : terminal.screen.rows())
        BOOST_TEST(row.find("Hid") == std::string::npos, row);
    // Then it stops the program again.
    Terminal other{[] { return serve([](Log&) { std::this_thread::sleep_for(5ms); }); }};
    other.wait_last("mangos>");
    other.type("ask\r");
    other.wait_last("password: ");
    other.type("\x03");
    other.wait_last("mangos>");
    other.type("a");
    other.wait_last("mangos>a");
    other.type("\x03");
    BOOST_TEST(other.end() == -SIGINT);
}

BOOST_AUTO_TEST_CASE(a_password_for_a_command)
{
    for (auto const& [keys, code] : {std::pair{"Hidden\r", 3}, {"other\r", 4}, {"Hid\x03", 5}, {"\x04", 5}})
    {
        Terminal terminal{[] {
            auto const secret = read_secret("password: ");
            return !input_is_typed() ? 6 : !secret ? 5 : *secret == "Hidden" ? 3 : 4;
        }};
        terminal.wait_last("password: ");
        terminal.type(keys);
        BOOST_TEST(terminal.end() == code, keys);
        BOOST_TEST(terminal.as_before());
        for (auto const& row : terminal.screen.rows())
            BOOST_TEST(row.find("Hid") == std::string::npos, row);
    }
    // Nobody to ask: it says so at once.
    Terminal piped{[] {
        ::dup2(::open("/dev/null", O_RDONLY), 0);
        return input_is_typed() || read_secret("password: ") ? 1 : 2;
    }};
    BOOST_TEST(piped.end() == 2);
    // What the program writes goes to a file: the question is still seen.
    Terminal written{[] {
        ::dup2(::open("/dev/null", O_WRONLY), 1);
        return read_secret("password: ") == "yes" ? 3 : 4;
    }};
    written.wait_last("password: ");
    written.type("yes\r");
    BOOST_TEST(written.end() == 3);
}

BOOST_AUTO_TEST_CASE(no_console_on_a_dumb_terminal)
{
    Terminal terminal{[] { return serve([](Log&) {}); }, "dumb"};
    BOOST_TEST(terminal.end() == 9);
    BOOST_TEST(terminal.as_before());
}

BOOST_AUTO_TEST_CASE(a_narrower_window)
{
    Terminal terminal{[] { return serve([](Log& log) { log.write(Level::info, "tick"); std::this_thread::sleep_for(20ms); }); }};
    terminal.wait_last("mangos>");
    terminal.type("0123456789012345678901234567890123456789");
    terminal.wait_last("mangos>0123456789012345678901234567890123456789");
    terminal.resize(30);
    terminal.wait_last("mangos>901234567890123456789"); // the end, where the cursor is
}

// Nobody reads the terminal: neither the program nor its end is held.
BOOST_AUTO_TEST_CASE(a_stuck_terminal_with_a_console)
{
    int back[2];
    BOOST_REQUIRE(::pipe(back) == 0);
    auto const begin = std::chrono::steady_clock::now();
    Terminal terminal{[&] {
        {
            Log log;
            auto const screen = log.add_screen({.pattern = "%v"});
            if (!log.open_console(screen, {}))
                return 9;
            for (int i = 0; i < 50'000; ++i)
                log.write(Level::info, "a line that nobody reads");
            std::this_thread::sleep_for(500ms);
        }
        return ::write(back[1], "x", 1) == 1 ? 3 : 8;
    }};
    std::this_thread::sleep_for(200ms);
    terminal.type(std::string(500, 'k')); // nor the keys that wait
    pollfd entry{back[0], POLLIN, 0};
    BOOST_TEST(::poll(&entry, 1, 20'000) == 1);
    BOOST_TEST((std::chrono::steady_clock::now() - begin < 10s));
    ::close(back[0]);
    ::close(back[1]);
}

#else

namespace
{

// A console of our own, which nobody sees: its keys, and what it shows.
class Window
{
public:
    Window()
    {
        ::FreeConsole();
        BOOST_REQUIRE(::AllocConsole());
        ::ShowWindow(::GetConsoleWindow(), SW_HIDE);
        input = ::CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        output = ::CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        BOOST_REQUIRE((input != INVALID_HANDLE_VALUE && output != INVALID_HANDLE_VALUE));
        for (std::size_t i = 0; i < 3; ++i)
            m_before[i] = ::GetStdHandle(which[i]);
        ::SetStdHandle(STD_INPUT_HANDLE, input);
        ::SetStdHandle(STD_OUTPUT_HANDLE, output);
        ::SetStdHandle(STD_ERROR_HANDLE, output);
        ::SetConsoleScreenBufferSize(output, COORD{60, 2000});
    }
    ~Window()
    {
        for (std::size_t i = 0; i < 3; ++i)
            ::SetStdHandle(which[i], m_before[i]);
        ::CloseHandle(input);
        ::CloseHandle(output);
        ::FreeConsole();
    }
    Window(Window const&) = delete;
    Window& operator=(Window const&) = delete;

    void type(std::wstring_view text) const
    {
        for (auto const c : text)
            press(c == L'\r' ? VK_RETURN : c == L'\t' ? VK_TAB : 0, c);
    }
    void press(int key, wchar_t c = 0) const
    {
        for (BOOL const down : {TRUE, FALSE})
        {
            INPUT_RECORD record{};
            record.EventType = KEY_EVENT;
            record.Event.KeyEvent.bKeyDown = down;
            record.Event.KeyEvent.wRepeatCount = 1;
            record.Event.KeyEvent.wVirtualKeyCode = static_cast<WORD>(key);
            record.Event.KeyEvent.uChar.UnicodeChar = c;
            DWORD done = 0;
            BOOST_REQUIRE(::WriteConsoleInputW(input, &record, 1, &done));
        }
    }
    [[nodiscard]] CONSOLE_SCREEN_BUFFER_INFO info() const
    {
        CONSOLE_SCREEN_BUFFER_INFO out{};
        ::GetConsoleScreenBufferInfo(output, &out);
        return out;
    }
    [[nodiscard]] std::wstring row(int y) const
    {
        std::wstring out(static_cast<std::size_t>(info().dwSize.X), L' ');
        DWORD done = 0;
        ::ReadConsoleOutputCharacterW(output, out.data(), static_cast<DWORD>(out.size()), COORD{0, static_cast<SHORT>(y)}, &done);
        out.resize(done);
        out.erase(out.find_last_not_of(L" \0", std::wstring::npos, 2) + 1);
        return out;
    }
    [[nodiscard]] bool wait_last(std::wstring const& text) const
    {
        for (int i = 0; i < 1000; ++i, std::this_thread::sleep_for(5ms))
            if (row(info().dwCursorPosition.Y) == text)
                return true;
        auto const seen = row(info().dwCursorPosition.Y);
        std::string shown;
        for (auto const c : seen)
            shown.push_back(c < 0x80 ? static_cast<char>(c) : '?');
        BOOST_TEST_MESSAGE("last row: '" << shown << "'");
        return false;
    }
    [[nodiscard]] bool has(std::wstring const& text) const
    {
        for (int y = info().dwCursorPosition.Y; y >= 0; --y)
            if (row(y) == text)
                return true;
        return false;
    }
    [[nodiscard]] DWORD mode() const
    {
        DWORD out = 0;
        ::GetConsoleMode(input, &out);
        return out;
    }

    HANDLE input = nullptr;
    HANDLE output = nullptr;

private:
    static constexpr std::array<DWORD, 3> which{STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    std::array<HANDLE, 3> m_before{};
};

struct Typed
{
    std::mutex mutex;
    std::vector<std::string> lines;
    [[nodiscard]] std::size_t size()
    {
        std::lock_guard const lock{mutex};
        return lines.size();
    }
};

} // namespace

BOOST_AUTO_TEST_CASE(the_line_in_a_windows_console)
{
    Window window;
    auto const before = window.mode();
    Typed typed;
    {
        Log log;
        auto const screen = log.add_screen({.pattern = "%^%v%$"});
        BOOST_REQUIRE(log.open_console(screen, {.prompt = "mangos>",
                                                   .command =
                                                       [&](std::string const& line) {
                                                           if (line == "ask")
                                                               ask_secret("password: ", [&](std::optional<std::string> const& secret) {
                                                                   log.print(screen, secret ? "given: " + *secret : "gave up");
                                                               });
                                                           std::lock_guard const lock{typed.mutex};
                                                           typed.lines.push_back(line);
                                                           log.print(screen, "answer: " + line);
                                                       },
                                                   .complete = [](std::string const&) { return std::vector<std::string>{"server info"}; }}));
        BOOST_TEST(!log.open_console(screen, {})); // one is enough
        BOOST_TEST(window.wait_last(L"mangos>"));
        BOOST_TEST(window.mode() != before);
        window.type(L"helo");
        window.press(VK_LEFT);
        window.type(L"l");
        BOOST_TEST(window.wait_last(L"mangos>hello"));
        BOOST_TEST(window.info().dwCursorPosition.X == 11);
        for (int i = 0; i < 300; ++i)
            log.write(i % 2 == 0 ? Level::info : Level::error, "tick " + std::to_string(i));
        BOOST_TEST(log.flush());
        BOOST_TEST(window.wait_last(L"mangos>hello"));
        BOOST_TEST(window.info().dwCursorPosition.X == 11);
        auto const y = window.info().dwCursorPosition.Y;
        for (int i = 0; i < 300; ++i)
            BOOST_TEST((window.row(y - 300 + i) == L"tick " + std::to_wstring(i)));
        window.type(L"\r");
        BOOST_TEST(window.wait_last(L"mangos>"));
        window.type(L"s\t");
        BOOST_TEST(window.wait_last(L"mangos>server info"));
        window.press(VK_ESCAPE);
        window.press(VK_UP);
        BOOST_TEST(window.wait_last(L"mangos>hello"));
        window.press(VK_HOME);
        window.press(VK_DELETE);
        window.press(VK_END);
        window.type(L"\xE9\x44F\r");
        for (int i = 0; i < 400 && typed.size() < 2; ++i)
            std::this_thread::sleep_for(5ms);
        BOOST_REQUIRE(typed.size() == 2u);
        BOOST_TEST(typed.lines[0] == "hello");
        BOOST_TEST(typed.lines[1] == "ello\xC3\xA9\xD1\x8F");
        BOOST_TEST(log.flush());
        BOOST_TEST(window.has(L"answer: hello"));
        BOOST_TEST(window.has(L"mangos>hello"));
        auto const mode = window.mode();
        window.type(L"ask\r");
        BOOST_TEST(window.wait_last(L"password:"));
        window.type(L"abc");
        BOOST_TEST(window.wait_last(L"password: ***"));
        BOOST_TEST((window.mode() & ENABLE_PROCESSED_INPUT) == 0u); // Ctrl-C is a key
        window.type(L"\r");
        BOOST_TEST(window.wait_last(L"mangos>"));
        window.type(L"ask\r");
        BOOST_TEST(window.wait_last(L"password:"));
        window.press('C', L'\x03');
        BOOST_TEST(window.wait_last(L"mangos>"));
        for (int i = 0; i < 400 && window.mode() != mode; ++i) // just after the line is drawn
            std::this_thread::sleep_for(5ms);
        BOOST_TEST(window.mode() == mode);
        BOOST_TEST(log.flush());
        BOOST_TEST(window.has(L"given: abc"));
        BOOST_TEST(window.has(L"gave up"));
        log.write(Level::info, "bye");
    }
    auto const y = window.info().dwCursorPosition.Y;
    BOOST_TEST(window.row(y).empty());
    BOOST_TEST((window.row(y - 1) == L"bye"));
    BOOST_TEST(window.mode() == before);
}

BOOST_AUTO_TEST_CASE(typing_under_a_flood_on_windows)
{
    Window window;
    Log log;
    auto const screen = log.add_screen({.pattern = "%v"});
    BOOST_REQUIRE(log.open_console(screen, {.prompt = "mangos>", .command = {}}));
    std::atomic<bool> over{false};
    std::atomic<int> count{0};
    std::thread flood{[&] {
        while (!over)
        {
            for (int i = 0; i < 20; ++i, ++count)
                log.write(Level::info, "line " + std::to_string(count) + std::string(30, '.'));
            static_cast<void>(log.flush());
        }
    }};
    auto worst = 0ms;
    auto const start = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i)
    {
        auto const word = L"word" + std::to_wstring(i);
        auto const begin = std::chrono::steady_clock::now();
        window.type(word);
        BOOST_TEST(window.wait_last(L"mangos>" + word));
        worst = std::max(worst, std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin));
        window.press(VK_ESCAPE);
        std::this_thread::sleep_for(100ms);
    }
    auto const seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    over = true;
    flood.join();
    BOOST_TEST_MESSAGE("a word is seen after " << worst.count() << " ms at worst, under " << count / seconds << " lines per second");
    BOOST_TEST(worst.count() < 1'000);
}

#endif

BOOST_AUTO_TEST_SUITE_END()
