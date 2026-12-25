// SPDX-License-Identifier: MIT
// The line a user types, without any terminal: keys in, a row of text out. The same on every system.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cm::log::detail
{

enum class Key : std::uint8_t
{
    text, // KeyPress::character
    enter,
    tab,
    backspace,
    remove, // under the cursor
    left,
    right,
    home,
    end,
    up,
    down,
    erase_word,  // Ctrl-W
    erase_start, // Ctrl-U: from the beginning
    erase_end,   // Ctrl-K: to the end
    cancel,      // Ctrl-C when it stops nothing, Ctrl-D
};

struct KeyPress
{
    Key key = Key::text;
    char32_t character = 0;
};

// What a terminal sends → keys. A key may come in several pieces.
class KeyReader
{
public:
    [[nodiscard]] std::vector<KeyPress> feed(std::string_view bytes);
    void reset() noexcept; // nothing more came: the Escape key alone, or half a character

private:
    void byte(unsigned char c, std::vector<KeyPress>& out);
    std::string m_escape;
    char32_t m_character = 0;
    int m_missing = 0; // bytes of the character
};

class LineEditor
{
public:
    explicit LineEditor(std::string_view prompt, bool secret = false); // secret: stars, no history

    // All keys but enter, tab and cancel.
    void press(KeyPress const& key);
    // The line, which goes to the history; an empty one begins.
    std::string take();
    [[nodiscard]] std::string line() const;
    [[nodiscard]] std::string prompt() const;
    [[nodiscard]] bool at_end() const noexcept { return m_cursor == m_line.size(); }
    // Goes on with what all these lines have in common. Back: what to show the user, who has to choose.
    std::vector<std::string> complete(std::vector<std::string> lines);

    struct Row
    {
        std::string text;
        std::size_t cursor = 0; // its column, from 0
    };
    // Never the last column: the terminal would go to the next row. A line too long shows the part around the cursor.
    [[nodiscard]] Row row(std::size_t columns) const;

private:
    void set(std::u32string line);
    void go_to(std::size_t index);

    std::u32string const m_prompt;
    bool const m_secret;
    std::u32string m_line;
    std::size_t m_cursor = 0;
    std::vector<std::u32string> m_history;
    std::size_t m_place = 0;  // in the history; its size: the line being typed
    std::u32string m_typed;   // that line, while the history is shown
};

[[nodiscard]] std::string to_utf8(std::u32string_view text);
[[nodiscard]] std::u32string from_utf8(std::string_view text); // what is not UTF-8 is left out
[[nodiscard]] std::size_t width(char32_t c) noexcept;          // columns: 0, 1 or 2

} // namespace cm::log::detail
