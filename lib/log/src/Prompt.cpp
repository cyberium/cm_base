// SPDX-License-Identifier: MIT
#include "Prompt.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace cm::log::detail
{

using namespace std::chrono_literals;

// --- What the systems share -------------------------------------------------------------------------------------

std::unique_lock<std::timed_mutex> Prompt::hold(std::atomic<bool> const& given_up)
{
    for (int turn = 0; m_keys_wait && turn < 100; ++turn)
        std::this_thread::sleep_for(50us);
    std::unique_lock lock{m_mutex, std::defer_lock};
    while (!lock.try_lock_for(100ms))
        if (given_up)
            break;
    return lock;
}

std::unique_lock<std::timed_mutex> Prompt::hold_for_keys()
{
    m_keys_wait = true;
    std::unique_lock lock{m_mutex, std::defer_lock};
    while (!lock.try_lock_for(100ms))
        if (m_stopping)
            break;
    m_keys_wait = false;
    return lock;
}

namespace
{

thread_local Prompt* t_prompt = nullptr;

} // namespace

Prompt* Prompt::of_this_thread() noexcept
{
    return t_prompt;
}

bool Prompt::ask(std::string_view question, std::function<void(std::optional<std::string> const&)> answer)
{
    auto const lock = hold_for_keys();
    if (!lock || m_question)
        return false;
    m_question.emplace(Question{LineEditor{question, true}, std::move(answer)});
    set_mode();
    write_above({});
    return true;
}

// The terminal is gone: who waits for an answer has it.
void Prompt::give_up()
{
    if (m_question && !m_stopping)
        take_secret({Key::cancel});
}

void Prompt::take_secret(KeyPress const& key)
{
    std::optional<std::string> secret;
    std::function<void(std::optional<std::string> const&)> answer;
    {
        auto const lock = hold_for_keys();
        if (!lock || key.key == Key::tab)
            return;
        if (key.key != Key::enter && key.key != Key::cancel)
        {
            m_question->editor.press(key);
            write_above({});
            return;
        }
        if (key.key == Key::enter)
            secret = m_question->editor.take();
        auto const shown = m_question->editor.prompt() + "\n";
        answer = std::move(m_question->answer);
        m_question.reset();
        write_above(shown);
    }
    if (answer)
        answer(secret);
    // Not before: between two questions, Ctrl-C still leaves the question only.
    if (!m_question)
        set_mode();
}

void Prompt::take(KeyPress const& key)
{
    if (m_question)
        return take_secret(key);
    if (key.key == Key::cancel)
        return;
    std::string line;
    std::vector<std::string> choices;
    if (key.key == Key::tab)
    {
        if (!m_options.complete || !m_editor.at_end())
            return;
        choices = m_options.complete(m_editor.line());
    }
    {
        auto const lock = hold_for_keys();
        if (!lock)
            return;
        if (key.key == Key::enter)
        {
            auto const shown = m_editor.prompt() + m_editor.line() + "\n";
            line = m_editor.take();
            write_above(shown);
        }
        else if (key.key == Key::tab)
        {
            std::string shown;
            std::size_t used = 0;
            for (auto const& choice : m_editor.complete(std::move(choices)))
            {
                if (used > 0 && used + 2 + choice.size() >= columns())
                    shown += "\n", used = 0;
                shown += (used > 0 ? "  " : "") + choice;
                used += choice.size() + 2;
            }
            if (!shown.empty())
                shown += "\n";
            write_above(shown);
        }
        else
        {
            m_editor.press(key);
            write_above({});
        }
    }
    if (key.key == Key::enter && m_options.command)
        m_options.command(line);
}

// The line goes away. Not when the log's thread is stuck in the terminal (text selected in its window).
void Prompt::leave()
{
    if (std::unique_lock const lock{m_mutex, 1s}; lock && std::exchange(m_drawn, false) && !m_away)
        write_raw("\r\x1b[J");
    m_away = true;
}

std::string Prompt::around(std::string_view text)
{
    std::string out;
    if (std::exchange(m_drawn, false))
        out = "\r\x1b[J"; // to the end of the screen: a narrower window put the line on several rows
    out += text;
    if (m_away)
        return out;
    auto const row = (m_question ? m_question->editor : m_editor).row(columns());
    out += row.text + "\r";
    if (row.cursor > 0)
        out += "\x1b[" + std::to_string(row.cursor) + "C";
    m_drawn = true;
    return out;
}

void Prompt::write_above(std::string_view text)
{
    write_raw(around(text));
}

#ifdef _WIN32

// --- Windows ----------------------------------------------------------------------------------------------------

namespace
{

std::atomic<bool> g_open = false;
HANDLE g_input = nullptr;
DWORD g_mode = 0;

} // namespace

std::wstring to_wide(std::string_view text)
{
    std::wstring out(text.size(), L'\0');
    auto const size = text.empty() ? 0 : ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), static_cast<int>(out.size()));
    out.resize(static_cast<std::size_t>(std::max(size, 0)));
    return out;
}

void restore_terminal() noexcept
{
    if (g_open.exchange(false))
        ::SetConsoleMode(g_input, g_mode);
}

struct Prompt::System
{
    HANDLE input = nullptr;
    HANDLE output = nullptr;
    HANDLE wake = nullptr;
    wchar_t half = 0; // of a character in two pieces
    std::thread thread;

    // Each key at once; Ctrl-C stays that of the program, and the mouse selects text as before.
    static bool set_mode(bool asking) noexcept
    {
        constexpr DWORD by_line = ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | 0x0200U /* ENABLE_VIRTUAL_TERMINAL_INPUT */;
        DWORD const mode = (g_mode & ~(by_line | ENABLE_PROCESSED_INPUT)) | ENABLE_WINDOW_INPUT;
        return ::SetConsoleMode(g_input, mode | (asking ? 0U : ENABLE_PROCESSED_INPUT)) != 0;
    }
    void write(std::string_view text) const
    {
        auto const wide = to_wide(text);
        DWORD done = 0;
        ::WriteConsoleW(output, wide.data(), static_cast<DWORD>(wide.size()), &done, nullptr);
    }
};

Prompt::Prompt(ConsoleOptions options, std::optional<Question> question)
    : m_options(std::move(options)), m_editor(m_options.prompt), m_question(std::move(question)), m_system(std::make_unique<System>())
{
}

std::shared_ptr<Prompt> Prompt::open(ConsoleOptions options, std::optional<Question> question)
{
    auto const input = ::GetStdHandle(STD_INPUT_HANDLE);
    auto output = ::GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode = 0;
    DWORD shown = 0;
    if (question)
    {
        if (!::GetConsoleMode(output, &shown))
            output = ::GetStdHandle(STD_ERROR_HANDLE);
        if (::GetConsoleMode(output, &shown)) // no screen of a log asked for it
            ::SetConsoleMode(output, shown | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }
    // The screen of the log asked for that mode: Windows 10 has it.
    if (g_open || !::GetConsoleMode(input, &mode) || !::GetConsoleMode(output, &shown) || (shown & ENABLE_VIRTUAL_TERMINAL_PROCESSING) == 0)
        return nullptr;
    std::shared_ptr<Prompt> prompt{new Prompt{std::move(options), std::move(question)}};
    auto& system = *prompt->m_system;
    system.input = input;
    system.output = output;
    system.wake = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_input = input;
    g_mode = mode;
    if (system.wake == nullptr || !System::set_mode(prompt->m_question.has_value()))
        return nullptr;
    g_open = true;
    static_cast<void>(std::atexit(&restore_terminal));
    system.thread = std::thread{[self = prompt.get()] { self->read_keys(); }};
    return prompt;
}

Prompt::~Prompt()
{
    close();
    if (m_system->wake != nullptr)
        ::CloseHandle(m_system->wake);
}

void Prompt::close() noexcept
{
    if (!m_system->thread.joinable())
        return;
    m_stopping = true;
    ::SetEvent(m_system->wake);
    m_system->thread.join();
    leave();
    restore_terminal();
}

std::size_t Prompt::columns() const noexcept
{
    CONSOLE_SCREEN_BUFFER_INFO info{};
    return ::GetConsoleScreenBufferInfo(m_system->output, &info) ? static_cast<std::size_t>(std::max<SHORT>(info.dwSize.X, 2)) : 80;
}

void Prompt::write_raw(std::string_view text)
{
    m_system->write(text);
}

void Prompt::set_mode() noexcept
{
    static_cast<void>(System::set_mode(m_question.has_value()));
}

void Prompt::read_keys()
{
    t_prompt = this;
    if (auto const lock = hold_for_keys(); lock)
        write_above({});
    std::array<HANDLE, 2> const handles{m_system->wake, m_system->input};
    while (::WaitForMultipleObjects(2, handles.data(), FALSE, INFINITE) == WAIT_OBJECT_0 + 1)
    {
        std::array<INPUT_RECORD, 64> records{};
        DWORD count = 0;
        if (!::ReadConsoleInputW(m_system->input, records.data(), static_cast<DWORD>(records.size()), &count))
            break; // the console is gone: the program goes on without it
        for (DWORD i = 0; i < count; ++i)
        {
            if (records[i].EventType == WINDOW_BUFFER_SIZE_EVENT)
            {
                if (auto const lock = hold_for_keys(); lock)
                    write_above({});
                continue;
            }
            if (records[i].EventType != KEY_EVENT)
                continue;
            auto const& event = records[i].Event.KeyEvent;
            wchar_t const c = event.uChar.UnicodeChar;
            // Released, a key means nothing, but for Alt: a character given by its number.
            if (!event.bKeyDown && !(event.wVirtualKeyCode == VK_MENU && c != 0))
                continue;
            bool const control = (event.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
            KeyPress key;
            switch (event.wVirtualKeyCode)
            {
            case VK_RETURN: key.key = Key::enter; break;
            case VK_TAB: key.key = Key::tab; break;
            case VK_BACK: key.key = control ? Key::erase_word : Key::backspace; break;
            case VK_DELETE: key.key = Key::remove; break;
            case VK_LEFT: key.key = Key::left; break;
            case VK_RIGHT: key.key = Key::right; break;
            case VK_HOME: key.key = Key::home; break;
            case VK_END: key.key = Key::end; break;
            case VK_UP: key.key = Key::up; break;
            case VK_DOWN: key.key = Key::down; break;
            case VK_ESCAPE: key.key = Key::erase_start; break; // as in the consoles of Windows
            default:
                if (c == L'\r' || c == L'\n') // pasted
                    key.key = Key::enter;
                else if (c == L'\t')
                    key.key = Key::tab;
                else if (c == 0x03 || c == 0x04)
                    key.key = Key::cancel;
                else if (c == 0x15)
                    key.key = Key::erase_start;
                else if (c == 0x0B)
                    key.key = Key::erase_end;
                else if (c == 0x17)
                    key.key = Key::erase_word;
                else if (c >= 0xD800 && c < 0xDC00)
                {
                    m_system->half = c;
                    continue;
                }
                else if (c >= 0xDC00 && c < 0xE000)
                {
                    if (m_system->half == 0)
                        continue;
                    key.character = 0x10000 + ((static_cast<char32_t>(m_system->half) - 0xD800) << 10U) + (static_cast<char32_t>(c) - 0xDC00);
                }
                else if (c >= 0x20)
                    key.character = c;
                else
                    continue;
            }
            m_system->half = 0;
            for (WORD turn = 0; turn < std::max<WORD>(event.wRepeatCount, 1) && !m_stopping; ++turn)
                take(key);
        }
    }
    give_up();
}

#else

// --- Linux, macOS -----------------------------------------------------------------------------------------------

namespace
{

std::atomic<bool> g_open = false;
termios g_mode{};

// tcsetattr() stops a program that is in the background.
bool in_foreground() noexcept
{
    return ::tcgetpgrp(STDIN_FILENO) == ::getpgrp();
}

} // namespace

void restore_terminal() noexcept
{
    if (g_open.exchange(false) && in_foreground())
        ::tcsetattr(STDIN_FILENO, TCSANOW, &g_mode);
}

struct Prompt::System
{
    int output = -1;
    std::array<int, 2> wake{-1, -1};
    std::thread thread;

    // Each key at once. Ctrl-C, Ctrl-Z and Ctrl-S do what they did, but for the first two during a question.
    static bool set_mode(bool asking) noexcept
    {
        termios mode = g_mode;
        mode.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | IEXTEN | (asking ? ISIG : 0));
        mode.c_cc[VMIN] = 1;
        mode.c_cc[VTIME] = 0;
        return ::tcsetattr(STDIN_FILENO, TCSANOW, &mode) == 0;
    }
    // What the terminal does not take soon is left out: nobody waits for it.
    void write(std::string_view text) const noexcept
    {
        for (int tries = 0; !text.empty() && tries < 5;)
        {
            auto const written = ::write(output, text.data(), text.size());
            if (written > 0)
                text.remove_prefix(static_cast<std::size_t>(written));
            else if (written < 0 && errno == EAGAIN)
            {
                pollfd entry{output, POLLOUT, 0};
                ::poll(&entry, 1, 20);
                ++tries;
            }
            else if (written < 0 && errno != EINTR)
                return;
        }
    }
};

Prompt::Prompt(ConsoleOptions options, std::optional<Question> question)
    : m_options(std::move(options)), m_editor(m_options.prompt), m_question(std::move(question)), m_system(std::make_unique<System>())
{
}

std::shared_ptr<Prompt> Prompt::open(ConsoleOptions options, std::optional<Question> question)
{
    std::array<char, 256> name{};
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read when the console is opened
    auto const* const kind = std::getenv("TERM");
    int const screen = question && ::isatty(STDOUT_FILENO) == 0 ? STDERR_FILENO : STDOUT_FILENO;
    if (g_open || ::isatty(STDIN_FILENO) == 0 || ::isatty(screen) == 0 || !in_foreground() || kind == nullptr ||
        *kind == '\0' || std::string_view{kind} == "dumb" || ::ttyname_r(screen, name.data(), name.size()) != 0 ||
        ::tcgetattr(STDIN_FILENO, &g_mode) != 0)
        return nullptr;
    std::shared_ptr<Prompt> prompt{new Prompt{std::move(options), std::move(question)}};
    auto& system = *prompt->m_system;
    system.output = ::open(name.data(), O_WRONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (system.output < 0 || ::pipe(system.wake.data()) != 0 || !System::set_mode(prompt->m_question.has_value()))
        return nullptr;
    g_open = true;
    static_cast<void>(std::atexit(&restore_terminal));
    system.thread = std::thread{[self = prompt.get()] { self->read_keys(); }};
    return prompt;
}

Prompt::~Prompt()
{
    close();
    for (int const fd : {m_system->output, m_system->wake[0], m_system->wake[1]})
        if (fd >= 0)
            ::close(fd);
}

void Prompt::close() noexcept
{
    if (!m_system->thread.joinable())
        return;
    m_stopping = true;
    static_cast<void>(::write(m_system->wake[1], "x", 1) == 1);
    m_system->thread.join();
    leave();
    restore_terminal();
}

std::size_t Prompt::columns() const noexcept
{
    winsize size{};
    return ::ioctl(m_system->output, TIOCGWINSZ, &size) == 0 && size.ws_col > 0 ? size.ws_col : 80;
}

void Prompt::write_raw(std::string_view text)
{
    m_system->write(text);
}

void Prompt::set_mode() noexcept
{
    static_cast<void>(System::set_mode(m_question.has_value()));
}

void Prompt::read_keys()
{
    t_prompt = this;
    KeyReader reader;
    auto const redraw = [&](bool away) {
        if (auto const lock = hold_for_keys(); lock)
        {
            m_away = away;
            if (!away)
                write_above({});
        }
    };
    redraw(false);
    bool front = true;
    while (true)
    {
        std::array<pollfd, 2> entries{pollfd{m_system->wake[0], POLLIN, 0}, pollfd{STDIN_FILENO, static_cast<short>(front ? POLLIN : 0), 0}};
        int const ready = ::poll(entries.data(), entries.size(), 500);
        if (entries[0].revents != 0 && ready > 0)
            return;
        // Ctrl-Z, then fg: the shell gave the terminal its own mode. In the background, it is not ours.
        if (bool const now = in_foreground(); !now || !front)
        {
            if (now != front)
                redraw(!now);
            front = now;
        }
        if (termios mode{}; front && ::tcgetattr(STDIN_FILENO, &mode) == 0 && (mode.c_lflag & ICANON) != 0)
        {
            set_mode();
            redraw(false);
        }
        if (ready == 0)
            reader.reset();
        if (ready <= 0 || entries[1].revents == 0 || !front)
            continue;
        std::array<char, 1024> bytes{};
        auto const size = ::read(STDIN_FILENO, bytes.data(), bytes.size());
        if (size < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (size <= 0)
            break; // the terminal is gone: the program goes on without it
        for (auto const& key : reader.feed({bytes.data(), static_cast<std::size_t>(size)}))
        {
            if (m_stopping) // a terminal that takes nothing makes each key slow
                break;
            take(key);
        }
    }
    redraw(true);
    give_up();
}

#endif

} // namespace cm::log::detail
