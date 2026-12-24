// SPDX-License-Identifier: MIT
// What writes the lines: the screen, files, a function. The files and the Windows console are spdlog's sinks.
#include "Output.h"

#include <spdlog/details/file_helper.h>
#include <spdlog/details/os.h>
#include <spdlog/sinks/rotating_file_sink.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <type_traits>
#include <utility>

#ifdef _WIN32
#include <io.h>
#include <spdlog/sinks/wincolor_sink.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace cm::log::detail
{

namespace
{

using spdlog::memory_buf_t;

class LevelFlag final : public spdlog::custom_flag_formatter
{
public:
    explicit LevelFlag(Line const* const* current) noexcept : m_current(current) {}
    void format(spdlog::details::log_msg const& /*msg*/, std::tm const& /*time*/, memory_buf_t& out) override
    {
        auto const name = to_string((*m_current)->level);
        auto const width = padinfo_.enabled() ? padinfo_.width_ : 0;
        std::size_t const missing = width > name.size() ? width - name.size() : 0;
        bool const before = padinfo_.side_ == spdlog::details::padding_info::pad_side::left;
        if (before)
            out.append(std::string(missing, ' '));
        out.append(name);
        if (!before)
            out.append(std::string(missing, ' '));
    }
    [[nodiscard]] std::unique_ptr<custom_flag_formatter> clone() const override { return std::make_unique<LevelFlag>(m_current); }

private:
    Line const* const* m_current;
};

class TagFlag final : public spdlog::custom_flag_formatter
{
public:
    explicit TagFlag(Line const* const* current) noexcept : m_current(current) {}
    void format(spdlog::details::log_msg const& /*msg*/, std::tm const& /*time*/, memory_buf_t& out) override
    {
        out.append((*m_current)->channel->tag);
    }
    [[nodiscard]] std::unique_ptr<custom_flag_formatter> clone() const override { return std::make_unique<TagFlag>(m_current); }

private:
    Line const* const* m_current;
};

Color color_of(Colors const& colors, Level level) noexcept
{
    switch (level)
    {
    case Level::error:
        return colors.error;
    case Level::warning:
        return colors.warning;
    case Level::info:
        return colors.info;
    case Level::basic:
        return colors.basic;
    case Level::detail:
        return colors.detail;
    case Level::debug:
        return colors.debug;
    }
    return Color::none;
}

bool wants_color(UseColor use, bool terminal) noexcept
{
    if (use != UseColor::automatic)
        return use == UseColor::always;
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read when the output is made
    auto const* const refused = std::getenv("NO_COLOR");
    return terminal && (refused == nullptr || *refused == '\0');
}

// Lines through a sink of spdlog, whose own lock has nobody to wait for (the _st ones have none).
template <class Sink>
class SinkWriter final : public Writer
{
public:
    template <class... Args>
    explicit SinkWriter(std::string const& pattern, Args&&... args) : m_sink(std::forward<Args>(args)...)
    {
        SinkWriter::set_pattern(pattern);
    }
    void write(Line const& line) override
    {
        m_current = &line;
        m_sink.log(Formatter::message(line));
    }
    void flush() override { m_sink.flush(); }
    void set_pattern(std::string const& pattern) override
    {
        m_sink.set_formatter(Formatter::make(pattern, &m_current, spdlog::details::os::default_eol)); // files
    }

private:
    Line const* m_current = nullptr;
    Sink m_sink;
};

// "2026-12-24", local time; `days` before it.
std::string day_of(std::chrono::system_clock::time_point time, int days = 0)
{
    auto parts = spdlog::details::os::localtime(std::chrono::system_clock::to_time_t(time));
    if (days != 0)
    {
        parts.tm_mday -= days;
        parts.tm_hour = 12; // whatever the clocks do in spring and autumn
        parts.tm_isdst = -1;
        static_cast<void>(std::mktime(&parts));
    }
    std::array<char, 16> text{};
    return {text.data(), std::strftime(text.data(), text.size(), "%Y-%m-%d", &parts)};
}

// One file, or one per day, the current one keeping its name; under a size or not. (spdlog's daily one has the date in the
// name of the current one, and forgets the old ones after a day without a server.)
class FileSink final : public spdlog::sinks::base_sink<spdlog::details::null_mutex>
{
public:
    FileSink(FileOptions const& options, spdlog::file_event_handlers const& events)
        : m_path(options.path), m_daily(std::holds_alternative<Daily>(options.rotation)),
          m_keep(m_daily ? std::get<Daily>(options.rotation).keep : std::uint16_t{0}),
          m_max_bytes(options.max_bytes == 0 ? 0 : std::max(options.max_bytes, smallest_max)),
          m_day(day_of(std::chrono::system_clock::now())), m_file(events)
    {
        if (!m_daily)
        {
            open(!options.append);
            return;
        }
        std::error_code ec;
        if (auto const size = std::filesystem::file_size(m_path, ec); !ec && size > 0)
            if (auto const day = day_of(last_write()); day < m_day)
                archive(day);
        open(!options.append);
        remove_old();
    }

protected:
    void sink_it_(spdlog::details::log_msg const& message) override
    {
        if (auto const day = m_daily ? day_of(message.time) : std::string{}; day > m_day)
        {
            m_file.close();
            archive(std::exchange(m_day, day));
            open(false); // goes on in the same file when it could not be archived
            remove_old();
        }
        memory_buf_t line;
        formatter_->format(message, line);
        if (m_max_bytes != 0 && m_size > 0 && m_size + line.size() > m_max_bytes)
            remove_oldest();
        m_file.write(line);
        m_size += line.size();
    }
    void flush_() override { m_file.flush(); }

private:
    static constexpr std::size_t smallest_max = 4096;

    void open(bool truncate)
    {
        m_file.open(m_path.string(), truncate);
        m_size = m_file.size();
    }

    // First in, first out, a tenth of the file at a time: the rest moves to the beginning, in the file itself. Nothing more on
    // the disk, which may be full, and the file stays the same one for who reads it.
    void remove_oldest()
    {
        m_file.close();
        bool const moved = move_newest();
        open(!moved); // the limit holds, whatever happens
    }
    [[nodiscard]] bool move_newest() const
    {
        std::error_code ec;
        auto const size = std::filesystem::file_size(m_path, ec);
        std::fstream file{m_path, std::ios::in | std::ios::out | std::ios::binary};
        if (ec || !file)
            return false;
        std::string const notice = "[older lines removed: this file is limited to " + size_text(m_max_bytes) + "]" +
                                   spdlog::details::os::default_eol;
        auto const kept = m_max_bytes - m_max_bytes / 10;
        auto from = static_cast<std::streamoff>(std::max<std::uintmax_t>(size > kept ? size - kept : 0, notice.size()));
        std::vector<char> piece(std::size_t{1} << 16U);
        auto const read = [&] {
            file.clear();
            file.seekg(from);
            file.read(piece.data(), static_cast<std::streamsize>(piece.size()));
            return std::string_view{piece.data(), static_cast<std::size_t>(file.gcount())};
        };
        // What is kept begins with a whole line.
        for (auto text = read(); !text.empty(); text = read())
        {
            auto const end = text.find('\n');
            from += static_cast<std::streamoff>(end == std::string_view::npos ? text.size() : end + 1);
            if (end != std::string_view::npos)
                break;
        }
        file.clear();
        file.seekp(0);
        file.write(notice.data(), static_cast<std::streamsize>(notice.size()));
        auto to = static_cast<std::streamoff>(notice.size());
        for (auto text = read(); !text.empty(); text = read())
        {
            file.clear();
            file.seekp(to);
            file.write(text.data(), static_cast<std::streamsize>(text.size()));
            if (!file)
                return false;
            from += static_cast<std::streamoff>(text.size());
            to += static_cast<std::streamoff>(text.size());
        }
        file.clear(); // the last piece ended at the end of the file
        file.close();
        if (!file)
            return false;
        std::filesystem::resize_file(m_path, static_cast<std::uintmax_t>(to), ec);
        return !ec;
    }
    static std::string size_text(std::size_t bytes)
    {
        constexpr std::size_t mega = std::size_t{1} << 20U;
        return bytes % mega == 0 ? std::to_string(bytes / mega) + " MB" : std::to_string(bytes) + " bytes";
    }

    [[nodiscard]] std::chrono::system_clock::time_point last_write() const
    {
        std::error_code ec;
        auto const time = std::filesystem::last_write_time(m_path, ec);
        auto const now = std::chrono::system_clock::now();
        if (ec)
            return now;
        // The clock of the files is another one: by the distance to now.
        return now + std::chrono::duration_cast<std::chrono::system_clock::duration>(
                         time - std::filesystem::file_time_type::clock::now());
    }

    void archive(std::string const& day) const
    {
        auto const prefix = m_path.stem().string() + "_" + day;
        auto target = m_path.parent_path() / (prefix + m_path.extension().string());
        std::error_code ec;
        for (int i = 2; std::filesystem::exists(target, ec) && i < 1000; ++i)
            target = m_path.parent_path() / (prefix + "_" + std::to_string(i) + m_path.extension().string());
        std::filesystem::rename(m_path, target, ec);
    }

    // Those that archive() made, and no other file.
    void remove_old() const
    {
        if (m_keep == 0)
            return;
        auto const oldest = day_of(std::chrono::system_clock::now(), m_keep);
        auto const prefix = m_path.stem().string() + "_";
        std::error_code ec;
        std::filesystem::directory_iterator files{m_path.has_parent_path() ? m_path.parent_path() : ".", ec};
        std::vector<std::filesystem::path> old;
        for (; !ec && files != std::filesystem::directory_iterator{}; files.increment(ec))
        {
            auto const& file = files->path();
            auto const name = file.stem().string();
            if (file.extension() != m_path.extension() || !name.starts_with(prefix))
                continue;
            auto const rest = std::string_view{name}.substr(prefix.size());
            if (is_archive(rest) && rest.substr(0, 10) < oldest)
                old.push_back(file);
        }
        for (auto const& file : old)
            std::filesystem::remove(file, ec);
    }
    // "2026-12-24" or "2026-12-24_2"
    static bool is_archive(std::string_view text) noexcept
    {
        constexpr std::string_view shape = "dddd-dd-dd";
        auto const digit = [](char c) { return c >= '0' && c <= '9'; };
        if (text.size() < shape.size())
            return false;
        for (std::size_t i = 0; i < shape.size(); ++i)
            if (shape[i] == 'd' ? !digit(text[i]) : text[i] != shape[i])
                return false;
        auto const number = text.substr(shape.size());
        return number.empty() || (number.size() >= 2 && number.size() <= 4 && number[0] == '_' &&
                                     std::all_of(number.begin() + 1, number.end(), digit));
    }

    std::filesystem::path const m_path;
    bool const m_daily;
    std::uint16_t const m_keep;
    std::size_t const m_max_bytes; // 0: no limit
    std::size_t m_size = 0;
    std::string m_day;
    spdlog::details::file_helper m_file;
};

class FunctionWriter final : public Writer
{
public:
    explicit FunctionWriter(FunctionOptions options)
        : m_call(std::move(options.call)), m_formatter(Formatter::make(options.pattern, &m_current))
    {
    }
    void write(Line const& line) override
    {
        m_current = &line;
        m_buffer.clear();
        m_formatter->format(Formatter::message(line), m_buffer);
        m_call(line.level, std::string_view{m_buffer.data(), m_buffer.size()});
    }
    void set_pattern(std::string const& pattern) override { m_formatter = Formatter::make(pattern, &m_current); }

private:
    std::function<void(Level, std::string_view)> m_call;
    Line const* m_current = nullptr;
    std::unique_ptr<spdlog::pattern_formatter> m_formatter;
    memory_buf_t m_buffer;
};

#ifdef _WIN32

// spdlog's sinks for the Windows console, which has its own colours.
class ScreenWriter final : public Writer
{
public:
    explicit ScreenWriter(ScreenOptions const& options)
        : m_errors_apart(options.errors_to_stderr), m_colored(wants_color(options.use_color, screen_is_terminal())),
          // On a console, always its own functions: the others do not know UTF-8. Without colours, all levels have the same.
          m_out(spdlog::color_mode::automatic), m_err(spdlog::color_mode::automatic)
    {
        set_pattern(options.pattern);
        set_colors(options.colors);
    }
    void write(Line const& line) override
    {
        m_current = &line;
        auto message = Formatter::message(line);
        // One of spdlog's levels for each of ours: it chooses the colour.
        message.level = static_cast<spdlog::level::level_enum>(line.level);
        if (m_errors_apart && line.level == Level::error)
            m_err.log(message);
        else
            m_out.log(message);
    }
    void flush() override
    {
        m_out.flush();
        m_err.flush();
    }
    void set_pattern(std::string const& pattern) override
    {
        m_out.set_formatter(Formatter::make(pattern, &m_current));
        m_err.set_formatter(Formatter::make(pattern, &m_current));
    }
    [[nodiscard]] std::chrono::seconds patience() const noexcept override { return std::chrono::seconds{screen_is_terminal() ? 2 : 10}; }
    void set_colors(Colors const& colors) override
    {
        for (auto level = 0; level <= static_cast<int>(Level::debug); ++level)
        {
            auto const attribute = to_attribute(m_colored ? color_of(colors, static_cast<Level>(level)) : Color::none);
            m_out.set_color(static_cast<spdlog::level::level_enum>(level), attribute);
            m_err.set_color(static_cast<spdlog::level::level_enum>(level), attribute);
        }
    }

private:
    static std::uint16_t to_attribute(Color color) noexcept
    {
        // Red, green and blue are the bits 4, 2 and 1 there; 1, 2 and 4 in the order of the terminals. 8: bright.
        if (color == Color::none)
            return 7;
        auto const index = static_cast<unsigned>(color) - 1;
        return static_cast<std::uint16_t>(((index & 1U) << 2U) | (index & 2U) | ((index & 4U) >> 2U) | (index & 8U));
    }
    bool m_errors_apart;
    bool m_colored;
    Line const* m_current = nullptr;
    spdlog::sinks::wincolor_stdout_sink_st m_out;
    spdlog::sinks::wincolor_stderr_sink_st m_err;
};

#else

// A terminal or a pipe, written without ever being stuck in it. (spdlog's sinks wait inside fwrite: a terminal that takes
// nothing would then hold the end of the program.)
class ScreenWriter final : public Writer
{
public:
    explicit ScreenWriter(ScreenOptions const& options)
        : m_errors_apart(options.errors_to_stderr), m_out(STDOUT_FILENO, options.use_color),
          m_err(STDERR_FILENO, options.use_color), m_colors(options.colors),
          m_formatter(Formatter::make(options.pattern, &m_current))
    {
    }
    void write(Line const& line) override
    {
        auto& screen = m_errors_apart && line.level == Level::error ? m_err : m_out;
        // In the order of the lines, when both are the same terminal.
        if (m_last != &screen && m_last != nullptr)
            send(*m_last);
        m_last = &screen;
        m_current = &line;
        m_line.clear();
        auto const message = Formatter::message(line);
        m_formatter->format(message, m_line);
        std::string_view const text{m_line.data(), m_line.size()};
        auto const color = color_of(m_colors, line.level);
        if (screen.color && color != Color::none && message.color_range_end > message.color_range_start)
        {
            auto const index = static_cast<int>(color) - 1;
            screen.waiting += text.substr(0, message.color_range_start);
            screen.waiting += "\x1b[" + std::to_string(index < 8 ? 30 + index : 90 + index - 8) + "m";
            screen.waiting += text.substr(message.color_range_start, message.color_range_end - message.color_range_start);
            screen.waiting += "\x1b[0m";
            screen.waiting += text.substr(message.color_range_end);
        }
        else
            screen.waiting += text;
        if (screen.waiting.size() >= 4096)
            send(screen);
    }
    void flush() override
    {
        send(m_out);
        send(m_err);
    }
    void set_pattern(std::string const& pattern) override { m_formatter = Formatter::make(pattern, &m_current); }
    void set_colors(Colors const& colors) override { m_colors = colors; }
    [[nodiscard]] std::chrono::seconds patience() const noexcept override { return std::chrono::seconds{screen_is_terminal() ? 2 : 10}; }
    void give_up() noexcept override { m_given_up = true; }

private:
    struct Screen
    {
        Screen(int standard, UseColor use) : fd(standard)
        {
            bool const terminal = ::isatty(standard) != 0;
            color = wants_color(use, terminal);
            // A terminal is opened again for ourselves, never blocking; the shell's own access to it is not changed.
            std::array<char, 256> name{};
            if (terminal && ::ttyname_r(standard, name.data(), name.size()) == 0)
                if (int const own = ::open(name.data(), O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC); own >= 0)
                    fd = own;
            is_own = fd != standard;
        }
        Screen(Screen const&) = delete;
        Screen& operator=(Screen const&) = delete;
        ~Screen()
        {
            if (is_own)
                ::close(fd);
        }
        int fd;
        bool is_own = false;
        bool color = false;
        std::string waiting;
    };

    void send(Screen& screen)
    {
        std::string_view text = screen.waiting;
        while (!text.empty() && !m_given_up)
        {
            pollfd entry{screen.fd, POLLOUT, 0};
            int const ready = ::poll(&entry, 1, 100);
            if (ready == 0 || (ready < 0 && errno == EINTR))
                continue; // it takes nothing: see whether we stop
            // Small pieces: a terminal that stops taking text is seen before the next one.
            auto const written = ::write(screen.fd, text.data(), std::min<std::size_t>(text.size(), 1024));
            if (written < 0 && errno != EINTR && errno != EAGAIN)
                break; // it is gone
            if (written > 0)
                text.remove_prefix(static_cast<std::size_t>(written));
        }
        screen.waiting.clear();
    }

    bool m_errors_apart;
    Screen m_out;
    Screen m_err;
    Screen* m_last = nullptr;
    Colors m_colors;
    Line const* m_current = nullptr;
    std::unique_ptr<spdlog::pattern_formatter> m_formatter;
    memory_buf_t m_line;
    std::atomic<bool> m_given_up = false;
};

#endif

} // namespace

spdlog::details::log_msg Formatter::message(Line const& line)
{
    spdlog::details::log_msg out{line.time, spdlog::source_loc{}, line.channel->name, spdlog::level::info, line.text};
    out.thread_id = line.thread;
    return out;
}

std::unique_ptr<spdlog::pattern_formatter> Formatter::make(
    std::string const& pattern, Line const* const* current, char const* eol)
{
    spdlog::pattern_formatter::custom_flags flags;
    flags['l'] = std::make_unique<LevelFlag>(current);
    flags['K'] = std::make_unique<TagFlag>(current);
    return std::make_unique<spdlog::pattern_formatter>(pattern, spdlog::pattern_time_type::local, eol, std::move(flags));
}

bool screen_is_terminal() noexcept
{
#ifdef _WIN32
    return ::_isatty(::_fileno(stdout)) != 0 && ::_isatty(::_fileno(stderr)) != 0;
#else
    return ::isatty(STDOUT_FILENO) != 0 && ::isatty(STDERR_FILENO) != 0;
#endif
}

std::unique_ptr<Writer> make_screen(ScreenOptions const& options)
{
    return std::make_unique<ScreenWriter>(options);
}

std::unique_ptr<Writer> make_file(FileOptions const& options)
{
    spdlog::file_event_handlers events;
#ifndef _WIN32
    if (options.private_file)
        events.after_open = [](spdlog::filename_t const&, std::FILE* file) {
            static_cast<void>(::fchmod(::fileno(file), S_IRUSR | S_IWUSR));
        };
#endif
    auto const name = options.path.string();
    if (auto const* size = std::get_if<BySize>(&options.rotation))
        return std::make_unique<SinkWriter<spdlog::sinks::rotating_file_sink_st>>(
            options.pattern, name, size->max_bytes, size->keep, false, events);
    return std::make_unique<SinkWriter<FileSink>>(options.pattern, options, events);
}

std::unique_ptr<Writer> make_function(FunctionOptions options)
{
    return std::make_unique<FunctionWriter>(std::move(options));
}

} // namespace cm::log::detail
