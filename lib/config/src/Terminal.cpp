// SPDX-License-Identifier: MIT
#include <cm/config/Settings.h>

#include <cstdio>
#include <iostream>

#ifdef _WIN32
#include <conio.h>
#include <io.h>
#include <thread>
#else
#include <poll.h>
#include <unistd.h>
#endif

namespace cm::config
{

namespace
{

using Clock = std::chrono::steady_clock;

bool has_terminal() noexcept
{
#ifdef _WIN32
    return _isatty(_fileno(stdin)) != 0 && _isatty(_fileno(stdout)) != 0;
#else
    return ::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0;
#endif
}

// The next character that is typed; nothing at `end`, or when the terminal is gone.
std::optional<char> next_character(Clock::time_point end)
{
#ifdef _WIN32
    for (; Clock::now() < end; std::this_thread::sleep_for(std::chrono::milliseconds{50}))
        if (_kbhit() != 0)
            return static_cast<char>(_getch());
    return std::nullopt;
#else
    while (true)
    {
        auto const left = std::chrono::ceil<std::chrono::milliseconds>(end - Clock::now()).count();
        pollfd wait{STDIN_FILENO, POLLIN, 0};
        if (left <= 0 || ::poll(&wait, 1, static_cast<int>(left)) == 0)
            return std::nullopt;
        char c = 0;
        if ((wait.revents & POLLIN) != 0 && ::read(STDIN_FILENO, &c, 1) == 1)
            return c;
        if (wait.revents != 0)
            return std::nullopt;
    }
#endif
}

} // namespace

Ask ask_in_terminal(std::chrono::seconds limit)
{
    return [limit](std::string const& question, std::vector<std::string> const& choices, std::size_t otherwise) -> std::optional<std::size_t> {
        if (!has_terminal())
            return std::nullopt;
        std::string const line(78, '-');
        std::cout << '\n' << line << '\n' << question << "\n\n";
        for (std::size_t i = 0; i < choices.size(); ++i)
            std::cout << "  " << i + 1 << ". " << choices[i] << '\n';
        std::cout << "\nYour choice (" << otherwise + 1 << " if there is no answer in " << limit.count() << " seconds): " << std::flush;
        auto const end = Clock::now() + limit;
        while (auto const c = next_character(end))
            if (*c > '0' && static_cast<std::size_t>(*c - '0') <= choices.size())
            {
#ifndef _WIN32
                // The end of the line is not for the console of the server.
                for (auto rest = c; rest && *rest != '\n';)
                    rest = next_character(end);
                std::cout << std::endl;
#else
                std::cout << *c << std::endl;
#endif
                return static_cast<std::size_t>(*c - '1');
            }
        std::cout << std::endl;
        return std::nullopt;
    };
}

} // namespace cm::config
