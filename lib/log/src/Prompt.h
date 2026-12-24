// SPDX-License-Identifier: MIT
// The line a user types at the bottom of the terminal, under the lines of the log: what depends on the system.
//
// Two threads write to the terminal: that of the screen (the log) and that of the keys, here. Each one holds the prompt while
// it writes; whoever writes text takes the typed line away first and puts it back after.
#pragma once

#include "LineEditor.h"

#include <cm/log/Log.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace cm::log::detail
{

class Prompt
{
public:
    // Nothing when there is no terminal to type in: a service, a pipe, a job in the background.
    [[nodiscard]] static std::shared_ptr<Prompt> open(ConsoleOptions options);
    ~Prompt();
    Prompt(Prompt const&) = delete;
    Prompt& operator=(Prompt const&) = delete;

    // The terminal is as before after this; the callbacks are not called any more. Not from a callback.
    void close() noexcept;

    // --- For who writes to the terminal, holding it ---
    // The keys go first: a log that never stops does not hold who types.
    [[nodiscard]] std::unique_lock<std::timed_mutex> hold(std::atomic<bool> const& given_up);
    // The text to write so that `text` (whole lines) comes above the typed line.
    [[nodiscard]] std::string around(std::string_view text);

private:
    struct System;
    explicit Prompt(ConsoleOptions options);
    void read_keys(); // the thread
    void take(KeyPress const& key);
    [[nodiscard]] std::unique_lock<std::timed_mutex> hold_for_keys();
    void write_above(std::string_view text); // holding it
    void write_raw(std::string_view text);
    void leave();
    [[nodiscard]] std::size_t columns() const noexcept;

    ConsoleOptions const m_options;
    LineEditor m_editor; // changed by the thread of the keys, holding the terminal
    std::timed_mutex m_mutex;
    std::atomic<bool> m_stopping = false;
    std::atomic<bool> m_keys_wait = false;
    bool m_drawn = false; // under m_mutex
    std::atomic<bool> m_away = false; // closed, or in the background: the line is not shown
    std::unique_ptr<System> m_system;
};

#ifdef _WIN32
[[nodiscard]] std::wstring to_wide(std::string_view text);
#endif

// The terminal as it was before the prompt, if there is one. A signal handler may call it.
void restore_terminal() noexcept;

} // namespace cm::log::detail
