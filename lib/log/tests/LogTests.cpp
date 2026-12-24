// SPDX-License-Identifier: MIT
#define BOOST_TEST_MODULE cm_log
#include <boost/test/included/unit_test.hpp>

#include <cm/log/Log.h>

#include "Output.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef CM_COVERAGE
extern "C" void __gcov_dump();
#else
#define __gcov_dump() static_cast<void>(0)
#endif

#ifndef _WIN32
#include <csignal>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace cm::log;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace
{

struct TempDir
{
    TempDir()
    {
        static std::atomic<int> count{0};
        path = fs::temp_directory_path() / ("cm_log_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                                               "_" + std::to_string(count++));
        fs::create_directories(path);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    fs::path path;
};

std::string read(fs::path const& path)
{
    std::ifstream in{path, std::ios::binary};
    std::stringstream out;
    out << in.rdbuf();
    auto text = out.str();
#ifdef _WIN32 // the lines of a file end as they do there
    for (std::size_t at = 0; (at = text.find("\r\n", at)) != std::string::npos;)
        text.erase(at, 1);
#endif
    return text;
}

std::size_t count_lines(std::string const& text)
{
    return static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
}

} // namespace

BOOST_AUTO_TEST_CASE(levels_and_patterns)
{
    TempDir dir;
    Log log;
    BOOST_TEST(!log.enabled(Level::error)); // nobody to write to
    auto file = log.add_file({.path = dir.path / "a.log", .level = Level::basic, .pattern = "[%l] %v"});
    BOOST_REQUIRE(file.has_value());
    BOOST_TEST(log.enabled(Level::basic));
    BOOST_TEST(!log.enabled(Level::detail));
    log.write(Level::error, "one");
    log.write(Level::basic, "two é");
    log.write(Level::detail, "not this one");
    BOOST_TEST(log.flush());
    file->set_level(Level::debug);
    BOOST_TEST(file->set_pattern("%-7l|%7l|%v"));
    log.write(Level::debug, "three");
    BOOST_TEST(log.flush());
    BOOST_TEST(read(dir.path / "a.log") == "[error] one\n[basic] two é\ndebug  |  debug|three\n");
    BOOST_TEST((parse_level("detail") == Level::detail));
    BOOST_TEST(!parse_level("loud").has_value());

    // The time, as the logs of the cores have it.
    TempDir other;
    log.add_file({.path = other.path / "b.log", .pattern = "%Y-%m-%d %H:%M:%S %v"});
    log.write(Level::info, "x");
    BOOST_TEST(log.flush());
    auto const text = read(other.path / "b.log");
    BOOST_TEST(text.size() == std::string{"2026-12-24 10:17:26 x\n"}.size(), text);
}

BOOST_AUTO_TEST_CASE(any_text_goes_through_as_it_is)
{
    TempDir dir;
    std::string const zero{"a\0b", 3};
    std::vector<std::string> const lines{"", "%s %d %n %v {} {0} %%", "two\nlines", "\xff\xfe not UTF-8 \xc3", zero,
        std::string(300'000, 'x'), "\t\x1b[31mred"};
    std::string expected;
    Log log;
    log.add_file({.path = dir.path / "a.log", .pattern = "%v"});
    auto const odd = log.channel("%v {}", "%s{}% ");
    log.add_file({.path = dir.path / "b.log", .pattern = "%n|%K|%v", .channels = {"%v {}"}});
    for (auto const& line : lines)
    {
        log.write(Level::info, line);
        expected += line + "\n";
    }
    log.write(odd, Level::info, "x");
    BOOST_TEST(log.flush());
    BOOST_TEST((read(dir.path / "a.log") == expected + "x\n"));
    BOOST_TEST(read(dir.path / "b.log") == "%v {}|%s{}% |x\n");
}

// A pattern comes from people: a wrong one gives a poor line, never a crash.
BOOST_AUTO_TEST_CASE(odd_patterns)
{
    TempDir dir;
    Log log;
    auto file = log.add_file({.path = dir.path / "a.log"});
    for (auto const* pattern : {"", "%", "%%", "%5", "%-", "%=20l", "%20l|%-20l", "%99999l", "%q %Q %w", "%$%^", "%^%^%v%$%$", "{} %v {"})
    {
        file->set_pattern(pattern);
        log.write(Level::info, "text");
    }
    BOOST_TEST(log.flush());
    BOOST_TEST(count_lines(read(dir.path / "a.log")) == 12u);
    BOOST_TEST(file->lost() == 0u);
}

BOOST_AUTO_TEST_CASE(what_an_output_says_of_itself)
{
    TempDir dir;
    Log log;
    auto file = log.add_file({.path = dir.path / "a.log", .level = Level::detail});
    BOOST_REQUIRE(file.has_value());
    BOOST_TEST((file->level() == Level::detail));
    file->set_level(Level::warning);
    BOOST_TEST((file->level() == Level::warning));
    BOOST_TEST(!log.enabled(Level::info));
    file->set_colors({}); // a file has none
    log.remove(*file);
    log.remove(*file); // twice: nothing
    BOOST_TEST(!log.enabled(Level::error));
    BOOST_TEST(!file->set_pattern("%v"));
    BOOST_TEST((Output{}.level() == Level::error));
    log.write(Level::error, "to nobody");
    BOOST_TEST(log.flush());
    BOOST_TEST(to_string(static_cast<Level>(200)) == "?");
    for (auto const level : {Level::error, Level::warning, Level::info, Level::basic, Level::detail, Level::debug})
        BOOST_TEST((parse_level(to_string(level)) == level));
}

// More outputs than a crash can save (64): they work all the same.
BOOST_AUTO_TEST_CASE(many_outputs)
{
    Log log;
    log.save_on_crash();
    std::atomic<int> count = 0;
    for (int i = 0; i < 80; ++i)
        log.add_function({.call = [&count](Level, std::string_view) { ++count; }});
    for (int i = 0; i < 100; ++i)
        log.write(Level::info, "x");
    BOOST_TEST(log.flush());
    BOOST_TEST(count == 8000);
}

// A function that throws loses its line, and nothing else.
BOOST_AUTO_TEST_CASE(a_function_that_throws)
{
    Log log;
    std::atomic<int> count = 0;
    auto const output = log.add_function({.pattern = "%v", .channels = {}, .call = [&count](Level, std::string_view line) {
                                              if (line == "bad\n")
                                                  throw std::runtime_error("no");
                                              ++count;
                                          }});
    for (auto const* line : {"good", "bad", "good"})
    {
        log.write(Level::info, line);
        log.flush();
    }
    BOOST_TEST(output.lost() == 1u);
    BOOST_TEST(count == 3); // the two, and the notice
}

BOOST_AUTO_TEST_CASE(channels_go_where_they_are_named)
{
    TempDir dir;
    Log log;
    log.add_file({.path = dir.path / "all.log", .pattern = "%K%v"});
    log.add_file({.path = dir.path / "db.log", .pattern = "%n %v", .channels = {"db"}});
    log.add_file({.path = dir.path / "gm.log", .level = Level::debug, .pattern = "%v", .channels = {"gm", "db"}});
    auto const db = log.channel("db", "DB: ");
    auto const gm = log.channel("gm", {}, true);
    log.write(Level::info, "main");
    log.write(db, Level::error, "no spell");
    log.write(gm, Level::debug, ".tele");
    log.write(log.channel("db"), Level::info, "again"); // the same one
    BOOST_TEST(log.enabled(gm, Level::debug));
    BOOST_TEST(!log.enabled(Level::debug));
    BOOST_TEST(log.flush());
    BOOST_TEST(read(dir.path / "all.log") == "main\nDB: no spell\nDB: again\n");
    BOOST_TEST(read(dir.path / "db.log") == "db no spell\ndb again\n");
    BOOST_TEST(read(dir.path / "gm.log") == "no spell\n.tele\nagain\n");
}

// The end writes what waits, and the lines still need their channel.
BOOST_AUTO_TEST_CASE(the_end_writes_what_waits)
{
    std::string seen;
    {
        Log log;
        log.add_function({.pattern = "%n %K%v", .channels = {}, .call = [&](Level, std::string_view line) {
                              std::this_thread::sleep_for(20ms); // the end comes first
                              seen = line;
                          }});
        auto const db = log.channel("a name longer than what a string holds itself", "and a tag longer than that too: ");
        for (int i = 0; i < 10; ++i)
            log.write(db, Level::info, std::to_string(i));
    }
    BOOST_TEST(seen == "a name longer than what a string holds itself and a tag longer than that too: 9\n");
}

BOOST_AUTO_TEST_CASE(files_append_start_again_and_rotate)
{
    TempDir dir;
    auto const path = dir.path / "s.log";
    for (int i = 0; i < 2; ++i)
    {
        Log log;
        log.add_file({.path = path, .pattern = "%v"});
        log.write(Level::info, "line");
    }
    BOOST_TEST(read(path) == "line\nline\n");
    {
        Log log;
        log.add_file({.path = path, .pattern = "%v", .append = false});
        log.write(Level::info, "alone");
        log.add_file({.path = dir.path / "big.log", .pattern = "%v", .rotation = BySize{.max_bytes = 1000, .keep = 2}});
        for (int i = 0; i < 100; ++i)
            log.write(Level::info, std::string(99, 'x'));
    }
    BOOST_TEST(read(path).starts_with("alone\n"));
    for (auto const* name : {"big.log", "big.1.log", "big.2.log"})
        BOOST_TEST(fs::file_size(dir.path / name) <= 1000u, name);
    BOOST_TEST(!fs::exists(dir.path / "big.3.log"));

    Log log;
    std::string why;
    BOOST_TEST(!log.add_file({.path = path / "not a directory" / "x.log"}, &why).has_value());
    BOOST_TEST(!why.empty());
}

namespace
{

std::string day_before(int days)
{
    auto const time = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm parts = *std::localtime(&time);
    parts.tm_mday -= days;
    parts.tm_hour = 12;
    parts.tm_isdst = -1;
    std::mktime(&parts);
    char text[16];
    return {text, std::strftime(text, sizeof text, "%Y-%m-%d", &parts)};
}

void make(fs::path const& path, std::string const& text)
{
    std::ofstream{path} << text;
}

} // namespace

BOOST_AUTO_TEST_CASE(a_file_per_day_for_a_week)
{
    TempDir dir;
    auto const name = [&](std::string const& day, char const* more = "") { return dir.path / ("Server_" + day + more + ".log"); };
    // A server that comes back after two days: the old log is put away under its own day.
    make(dir.path / "Server.log", "old\n");
    fs::last_write_time(dir.path / "Server.log", fs::file_time_type::clock::now() - 48h);
    make(name(day_before(2)), "already there\n");
    // Those too old go, whatever days are missing; what we did not make stays.
    make(name(day_before(7)), "x");
    make(name(day_before(8)), "x");
    make(name(day_before(30), "_3"), "x");
    std::vector<fs::path> const others{name("2020-01-01", "_10-20-30"), dir.path / "Server_old.log", dir.path / "Server2_2020-01-01.log",
        dir.path / "Server_2020-01-01.txt"};
    for (auto const& other : others)
        make(other, "x");
    {
        Log log;
        log.add_file({.path = dir.path / "Server.log", .pattern = "%v", .rotation = Daily{}});
        log.write(Level::info, "today");
    }
    BOOST_TEST(read(dir.path / "Server.log") == "today\n");
    BOOST_TEST(read(name(day_before(2))) == "already there\n");
    BOOST_TEST(read(name(day_before(2), "_2")) == "old\n");
    BOOST_TEST(fs::exists(name(day_before(7))));
    BOOST_TEST(!fs::exists(name(day_before(8))));
    BOOST_TEST(!fs::exists(name(day_before(30), "_3")));
    for (auto const& other : others)
        BOOST_TEST(fs::exists(other), other.string());
    {
        Log log; // the same day: it goes on
        log.add_file({.path = dir.path / "Server.log", .pattern = "%v", .rotation = Daily{}});
        log.write(Level::info, "again");
    }
    BOOST_TEST(read(dir.path / "Server.log") == "today\nagain\n");
}

// Midnight, with lines of tomorrow.
BOOST_AUTO_TEST_CASE(a_new_file_at_midnight)
{
    TempDir dir;
    detail::ChannelData const channel;
    auto const now = std::chrono::system_clock::now();
    auto const writer = detail::make_file({.path = dir.path / "s.log", .pattern = "%v", .rotation = Daily{}});
    writer->write({Level::info, &channel, now, 0, "today"});
    writer->write({Level::info, &channel, now + 24h, 0, "tomorrow"});
    writer->write({Level::info, &channel, now, 0, "the clock went back"});
    writer->write({Level::info, &channel, now + 48h, 0, "after"});
    writer->flush();
    BOOST_TEST(read(dir.path / ("s_" + day_before(0) + ".log")) == "today\n");
    BOOST_TEST(read(dir.path / ("s_" + day_before(-1) + ".log")) == "tomorrow\nthe clock went back\n");
    BOOST_TEST(read(dir.path / "s.log") == "after\n");
}

// The reason of all this: an output that takes nothing holds nobody, and says what it missed.
// The newest lines stay, whole and in order, under the size; the files of the other days are not touched.
BOOST_AUTO_TEST_CASE(a_file_under_a_size)
{
    std::string const notice = "[older lines removed: this file is limited to 200000 bytes]\n";
    for (bool const daily : {false, true})
    {
        TempDir dir;
        auto const path = dir.path / "s.log";
        auto const yesterday = dir.path / ("s_" + day_before(1) + ".log");
        make(yesterday, std::string(300'000, 'y'));
        FileOptions options{.path = path, .pattern = "%v", .max_bytes = 200'000};
        if (daily)
            options.rotation = Daily{};
        int next = 0;
        for (int start = 0; start < 3; ++start) // the size counts from one start to the next
        {
            Log log;
            auto const file = log.add_file(options);
            BOOST_REQUIRE(file.has_value());
            for (int i = 0; i < 40; ++i)
            {
                for (int j = 0; j < 100; ++j, ++next)
                    log.write(Level::info, std::to_string(next) + std::string(static_cast<std::size_t>(next % 90), '.'));
                BOOST_TEST(log.flush());
                BOOST_REQUIRE(fs::file_size(path) <= 200'000u);
            }
            BOOST_TEST(file->lost() == 0u);
        }
        auto const text = read(path);
        BOOST_TEST(text.size() >= 180'000u - 100u);
        BOOST_REQUIRE(text.starts_with(notice));
        std::istringstream lines{text.substr(notice.size())};
        std::string line;
        std::getline(lines, line);
        int expected = std::stoi(line);
        BOOST_TEST(expected > 0);
        for (bool more = true; more; more = static_cast<bool>(std::getline(lines, line)), ++expected)
            BOOST_REQUIRE(line == std::to_string(expected) + std::string(static_cast<std::size_t>(expected % 90), '.'));
        BOOST_TEST(expected == next);
        BOOST_TEST(fs::file_size(yesterday) == 300'000u);
    }
}

BOOST_AUTO_TEST_CASE(a_size_and_odd_files)
{
    TempDir dir;
    auto const path = dir.path / "s.log";
    auto const start = [&](std::string const& text, std::size_t max) {
        Log log;
        log.add_file({.path = path, .pattern = "%v", .max_bytes = max});
        log.write(Level::info, text);
    };
    // Without a limit, nothing is removed.
    make(path, std::string(9'000, 'x') + "\n");
    start("a", 0);
    BOOST_TEST(read(path).size() == 9'003u);
    // A file far too big already, of an older version: at the first line. Its only line is too long to be kept.
    start("b", 5'000);
    BOOST_TEST(read(path) == "[older lines removed: this file is limited to 5000 bytes]\na\nb\n");
    // A line longer than the limit is written; it goes with the next one.
    start(std::string(8'000, 'z'), 5'000);
    BOOST_TEST(read(path).ends_with(std::string(8'000, 'z') + "\n"));
    start("c", 5'000);
    BOOST_TEST(read(path) == "[older lines removed: this file is limited to 5000 bytes]\nc\n");
    // Short lines, and one that pushes them all out.
    make(path, "1\n2\n3\n" + std::string(100, 'n') + "\nlast\n");
    start(std::string(8'000, 'z'), 5'000);
    BOOST_TEST(read(path).starts_with("[older lines removed: this file is limited to 5000 bytes]\nlast\nzzz"));
    // Whole megabytes read better, and a limit too small for a log is raised.
    make(path, std::string(std::size_t{3} << 20U, 'x'));
    start("d", std::size_t{2} << 20U);
    BOOST_TEST(read(path) == "[older lines removed: this file is limited to 2 MB]\nd\n");
    make(path, std::string(4'000, 'x') + "\n");
    start("e", 1);
    BOOST_TEST(read(path).ends_with("x\ne\n"));
}

BOOST_AUTO_TEST_CASE(a_stuck_output_holds_nobody)
{
    TempDir dir;
    Log log;
    std::mutex mutex;
    std::condition_variable changed;
    bool open = false;
    std::string seen;
    auto stuck = log.add_function({.pattern = "%v", .channels = {}, .call = [&](Level, std::string_view line) {
                                       std::unique_lock lock{mutex};
                                       changed.wait(lock, [&] { return open; });
                                       seen += line;
                                   }});
    log.add_file({.path = dir.path / "all.log", .pattern = "%v"});
    auto const begin = std::chrono::steady_clock::now();
    constexpr int count = 60'000;
    for (int i = 0; i < count; ++i)
        log.write(Level::info, "a line of some size, as those one finds in the log of a server, number " + std::to_string(i));
    BOOST_TEST((std::chrono::steady_clock::now() - begin < 5s));
    BOOST_TEST(!log.flush(50ms));
    BOOST_TEST(stuck.lost() > 0u);
    {
        std::lock_guard const lock{mutex};
        open = true;
    }
    changed.notify_all();
    BOOST_TEST(log.flush());
    log.write(Level::info, "after");
    BOOST_TEST(log.flush());
    BOOST_TEST(count_lines(read(dir.path / "all.log")) == static_cast<std::size_t>(count) + 1); // all of them there
    auto const notice = "... " + std::to_string(stuck.lost()) + " lines are missing here";
    BOOST_TEST(seen.find(notice) != std::string::npos);
    BOOST_TEST(seen.ends_with("after\n"));
    BOOST_TEST(count_lines(seen) == count + 2 - stuck.lost());
}

BOOST_AUTO_TEST_CASE(many_threads_whole_lines_same_order)
{
    TempDir dir;
    Log log;
    log.add_file({.path = dir.path / "1.log", .pattern = "%v"});
    log.add_file({.path = dir.path / "2.log", .pattern = "%v"});
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t)
        threads.emplace_back([&log, t] {
            for (int i = 0; i < 2000; ++i)
                log.write(Level::info, std::to_string(t) + ":" + std::to_string(i) + ".");
        });
    // Outputs come and go meanwhile.
    for (int i = 0; i < 20; ++i)
    {
        auto passing = log.add_function({.call = [](Level, std::string_view) {}});
        passing.set_level(Level::debug);
        passing.set_pattern("%l %v");
        log.remove(passing);
        passing.set_level(Level::error); // nothing any more
    }
    for (auto& thread : threads)
        thread.join();
    BOOST_TEST(log.flush());
    auto const text = read(dir.path / "1.log");
    BOOST_TEST(count_lines(text) == 16'000u);
    BOOST_TEST((text == read(dir.path / "2.log")));
    std::vector<int> next(8, 0);
    std::istringstream lines{text};
    for (std::string line; std::getline(lines, line);)
    {
        auto const thread = static_cast<std::size_t>(line[0] - '0');
        BOOST_REQUIRE(line == std::to_string(thread) + ":" + std::to_string(next[thread]++) + ".");
    }
}

#ifndef _WIN32

BOOST_AUTO_TEST_CASE(a_private_file_is_its_owners)
{
    TempDir dir;
    Log log;
    log.add_file({.path = dir.path / "p.log", .private_file = true});
    struct stat info{};
    BOOST_REQUIRE(::stat((dir.path / "p.log").c_str(), &info) == 0);
    BOOST_TEST((info.st_mode & 0777) == 0600u);
}

namespace
{

// Runs `body` in a child whose stdout and stderr are files; its exit code, or minus its signal.
template <class Body>
int in_child(fs::path const& out, fs::path const& err, Body body)
{
    std::fflush(nullptr); // what waits in stdio would be written twice
    auto const pid = ::fork();
    if (pid == 0)
    {
        ::dup2(::open(out.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600), 1);
        ::dup2(::open(err.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600), 2);
        for (int const signal : {SIGSEGV, SIGABRT}) // not the ones of Boost.Test, nor of the sanitizers
            ::signal(signal, SIG_DFL);
        body();
        __gcov_dump();
        ::_exit(0);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    return WIFSIGNALED(status) ? -WTERMSIG(status) : WEXITSTATUS(status);
}

} // namespace

BOOST_AUTO_TEST_CASE(the_screen_has_colours_and_two_streams)
{
    TempDir dir;
    auto const code = in_child(dir.path / "out", dir.path / "err", [] {
        Log log;
        Colors colors;
        colors.basic = Color::green;
        log.add_screen({.level = Level::basic, .pattern = "%^%l%$ %v", .use_color = UseColor::always, .colors = colors,
            .errors_to_stderr = true});
        log.write(Level::info, "plain");
        log.write(Level::basic, "green");
        log.write(Level::warning, "yellow");
        log.write(Level::error, "red");
    });
    BOOST_TEST(code == 0);
    BOOST_TEST(read(dir.path / "out") == "info plain\n\x1b[32mbasic\x1b[0m green\n\x1b[93mwarning\x1b[0m yellow\n");
    BOOST_TEST(read(dir.path / "err") == "\x1b[91merror\x1b[0m red\n");
}

// What a terminal shows, read from its other side.
BOOST_AUTO_TEST_CASE(a_terminal_has_colours_unless_refused)
{
    for (bool const refused : {false, true})
    {
        int const master = ::posix_openpt(O_RDWR | O_NOCTTY);
        BOOST_REQUIRE((master >= 0 && ::grantpt(master) == 0 && ::unlockpt(master) == 0));
        int const slave = ::open(::ptsname(master), O_RDWR | O_NOCTTY);
        std::fflush(nullptr);
        auto const pid = ::fork();
        if (pid == 0)
        {
            ::setenv("NO_COLOR", refused ? "1" : "", 1);
            ::dup2(slave, 1);
            ::dup2(slave, 2);
            {
                Log log;
                auto screen = log.add_screen({.pattern = "%^%v%$", .errors_to_stderr = true});
                log.write(Level::error, "1");
                log.write(Level::info, "2");
                log.write(Level::error, "3"); // both streams are this terminal: the lines stay in order
                log.flush();
                Colors colors;
                colors.info = Color::blue;
                screen.set_colors(colors);
                log.write(Level::info, "4");
            }
            __gcov_dump();
            ::_exit(0);
        }
        ::close(slave);
        std::string seen;
        std::array<char, 256> part{};
        for (::ssize_t size = 0; (size = ::read(master, part.data(), part.size())) > 0;)
            seen.append(part.data(), static_cast<std::size_t>(size));
        ::waitpid(pid, nullptr, 0);
        ::close(master);
        BOOST_TEST(seen == (refused ? "1\r\n2\r\n3\r\n4\r\n"
                                    : "\x1b[91m1\x1b[0m\r\n2\r\n\x1b[91m3\x1b[0m\r\n\x1b[34m4\x1b[0m\r\n"));
    }
}

// Yesterday's file cannot be put away: the log goes on in it, and loses nothing.
BOOST_AUTO_TEST_CASE(a_folder_that_refuses_the_archive)
{
    if (::geteuid() == 0)
        return; // root is refused nothing
    TempDir dir;
    make(dir.path / "s.log", "old\n");
    fs::last_write_time(dir.path / "s.log", fs::file_time_type::clock::now() - 48h);
    fs::permissions(dir.path, fs::perms::owner_read | fs::perms::owner_exec);
    {
        Log log;
        BOOST_TEST(log.add_file({.path = dir.path / "s.log", .pattern = "%v", .rotation = Daily{}}).has_value());
        log.write(Level::info, "new");
    }
    fs::permissions(dir.path, fs::perms::owner_all);
    BOOST_TEST(read(dir.path / "s.log") == "old\nnew\n");
}

// What waits when the program crashes is written, and the program dies of the same signal. The output is slow: without the
// wait, most of it would be missing.
BOOST_AUTO_TEST_CASE(a_crash_loses_nothing)
{
    for (int const signal : {SIGSEGV, SIGABRT})
        for (bool const twice : {false, true})
        {
            TempDir dir;
            auto const code = in_child(dir.path / "out", dir.path / "err", [&] {
                auto* log = new Log; // never destroyed, as in a crash
                log->add_function({.pattern = "%v", .channels = {}, .call = [](Level, std::string_view line) {
                                       std::this_thread::sleep_for(1ms);
                                       static_cast<void>(!::write(1, line.data(), line.size()));
                                   }});
                log->save_on_crash();
                log->save_on_crash(); // twice is once
                for (int i = 0; i < 200; ++i)
                    log->write(Level::info, "line " + std::to_string(i));
                if (twice) // another thread crashes while the first one waits
                    std::thread{[&] {
                        std::this_thread::sleep_for(20ms);
                        ::raise(SIGABRT);
                    }}.detach();
                ::raise(signal);
            });
            BOOST_TEST((code == -signal || (twice && code == -SIGABRT)));
            auto const text = read(dir.path / "out");
            BOOST_TEST(count_lines(text) == 200u);
            BOOST_TEST(text.ends_with("line 199\n"));
        }
}

// A program that ends while its terminal takes nothing ends all the same: a terminal of its own, or one of somebody else's
// (sudo -u) that it cannot open again and where a write() does not come back.
BOOST_AUTO_TEST_CASE(a_stuck_terminal_does_not_hold_the_end)
{
    for (bool const of_somebody_else : {false, true})
    {
        int const master = ::posix_openpt(O_RDWR | O_NOCTTY);
        BOOST_REQUIRE((master >= 0 && ::grantpt(master) == 0 && ::unlockpt(master) == 0));
        std::string const name = ::ptsname(master);
        int const slave = ::open(name.c_str(), O_RDWR | O_NOCTTY);
        BOOST_REQUIRE(slave >= 0);
        if (of_somebody_else)
            BOOST_REQUIRE(::chmod(name.c_str(), 0) == 0);
        std::fflush(nullptr);
        auto const pid = ::fork();
        if (pid == 0)
        {
            ::dup2(slave, 1);
            ::dup2(slave, 2);
            {
                Log log;
                log.add_screen({});
                for (int i = 0; i < 10'000; ++i)
                    log.write(Level::info, "nobody reads this line, and the terminal is soon full");
            }
            __gcov_dump();
            ::_exit(7);
        }
        int status = -1;
        auto const end = std::chrono::steady_clock::now() + 8s;
        while (::waitpid(pid, &status, WNOHANG) == 0 && std::chrono::steady_clock::now() < end)
            std::this_thread::sleep_for(20ms);
        BOOST_TEST((WIFEXITED(status) && WEXITSTATUS(status) == 7));
        if (status == -1)
        {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0);
        }
        ::close(slave);
        ::close(master);
    }
}

#ifdef __linux__

BOOST_AUTO_TEST_CASE(a_full_disk_is_counted)
{
    Log log;
    auto file = log.add_file({.path = "/dev/full", .pattern = "%v"});
    BOOST_REQUIRE(file.has_value());
    for (int i = 0; i < 1000; ++i)
        log.write(Level::info, "no space left");
    log.flush();
    BOOST_TEST(file->lost() >= 1000u);
}

#endif
#endif

// Threads that go on logging do not hold the end of the log.
BOOST_AUTO_TEST_CASE(an_output_ends_under_fire)
{
    Log log;
    std::atomic<bool> stop = false;
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t)
        threads.emplace_back([&] {
            while (!stop)
                log.write(Level::info, "again and again");
        });
    auto const begin = std::chrono::steady_clock::now();
    for (int i = 0; i < 10; ++i)
    {
        auto const output = log.add_function({.call = [](Level, std::string_view) {}});
        std::this_thread::sleep_for(5ms);
        log.remove(output);
    }
    BOOST_TEST((std::chrono::steady_clock::now() - begin < 5s));
    stop = true;
    for (auto& thread : threads)
        thread.join();
}
