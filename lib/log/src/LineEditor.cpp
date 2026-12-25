// SPDX-License-Identifier: MIT
#include "LineEditor.h"

#include <algorithm>
#include <array>
#include <utility>

namespace cm::log::detail
{

namespace
{

constexpr std::size_t max_line = 4096;
constexpr std::size_t max_history = 200;

struct Range
{
    char32_t first;
    char32_t last;
};
// Marks put on the character before, and what takes no place.
constexpr std::array no_width{Range{0x300, 0x36F}, Range{0x483, 0x489}, Range{0x591, 0x5BD}, Range{0x64B, 0x65F},
    Range{0x200B, 0x200F}, Range{0x20D0, 0x20FF}, Range{0xFE00, 0xFE0F}, Range{0xFEFF, 0xFEFF}};
// Chinese, Japanese, Korean, emoji.
constexpr std::array two_columns{Range{0x1100, 0x115F}, Range{0x2E80, 0x303E}, Range{0x3041, 0xA4CF}, Range{0xAC00, 0xD7A3},
    Range{0xF900, 0xFAFF}, Range{0xFE30, 0xFE6F}, Range{0xFF00, 0xFF60}, Range{0xFFE0, 0xFFE6}, Range{0x1F300, 0x1F64F},
    Range{0x1F900, 0x1F9FF}, Range{0x20000, 0x3FFFD}};

template <std::size_t N>
bool within(std::array<Range, N> const& ranges, char32_t c) noexcept
{
    return std::ranges::any_of(ranges, [c](Range const& range) { return c >= range.first && c <= range.last; });
}

bool printable(char32_t c) noexcept
{
    return c >= 0x20 && !(c >= 0x7F && c < 0xA0) && c <= 0x10FFFF && !(c >= 0xD800 && c <= 0xDFFF);
}

std::size_t width_of(std::u32string_view text) noexcept
{
    std::size_t out = 0;
    for (auto const c : text)
        out += width(c);
    return out;
}

} // namespace

std::size_t width(char32_t c) noexcept
{
    if (c < 0x300)
        return 1;
    return within(no_width, c) ? 0 : within(two_columns, c) ? 2 : 1;
}

std::string to_utf8(std::u32string_view text)
{
    std::string out;
    auto const add = [&](char32_t value) { out.push_back(static_cast<char>(static_cast<unsigned char>(value))); };
    for (auto const c : text)
    {
        if (c < 0x80)
            add(c);
        else if (c < 0x800)
        {
            add(0xC0 | (c >> 6U));
            add(0x80 | (c & 0x3FU));
        }
        else if (c < 0x10000)
        {
            add(0xE0 | (c >> 12U));
            add(0x80 | ((c >> 6U) & 0x3FU));
            add(0x80 | (c & 0x3FU));
        }
        else
        {
            add(0xF0 | (c >> 18U));
            add(0x80 | ((c >> 12U) & 0x3FU));
            add(0x80 | ((c >> 6U) & 0x3FU));
            add(0x80 | (c & 0x3FU));
        }
    }
    return out;
}

std::u32string from_utf8(std::string_view text)
{
    std::u32string out;
    KeyReader reader;
    for (auto const& key : reader.feed(text))
        if (key.key == Key::text)
            out.push_back(key.character);
    return out;
}

// --- KeyReader --------------------------------------------------------------------------------------------------

std::vector<KeyPress> KeyReader::feed(std::string_view bytes)
{
    std::vector<KeyPress> out;
    for (char const c : bytes)
        byte(static_cast<unsigned char>(c), out);
    return out;
}

void KeyReader::reset() noexcept
{
    m_escape.clear();
    m_missing = 0;
}

void KeyReader::byte(unsigned char c, std::vector<KeyPress>& out)
{
    if (c == 0x1B)
    {
        reset();
        m_escape = "\x1b";
        return;
    }
    if (!m_escape.empty())
    {
        // ESC [ parameters letter, ESC O letter; anything else after an Escape is Alt with a key, which we do not use.
        m_escape.push_back(static_cast<char>(c));
        bool const sequence = m_escape[1] == '[' || m_escape[1] == 'O';
        if (sequence && (m_escape.size() == 2 || c < 0x40) && m_escape.size() < 32)
            return;
        auto const got = std::exchange(m_escape, {});
        if (!sequence)
            return;
        auto const add = [&](Key key) { out.push_back({key}); };
        switch (c)
        {
        case 'A':
            return add(Key::up);
        case 'B':
            return add(Key::down);
        case 'C':
            return add(Key::right);
        case 'D':
            return add(Key::left);
        case 'H':
            return add(Key::home);
        case 'F':
            return add(Key::end);
        case '~':
            if (got == "\x1b[3~")
                add(Key::remove);
            else if (got == "\x1b[1~" || got == "\x1b[7~")
                add(Key::home);
            else if (got == "\x1b[4~" || got == "\x1b[8~")
                add(Key::end);
            return;
        default:
            return;
        }
    }
    if (m_missing > 0)
    {
        if ((c & 0xC0U) == 0x80U)
        {
            m_character = (m_character << 6U) | (c & 0x3FU);
            if (--m_missing == 0 && printable(m_character))
                out.push_back({Key::text, m_character});
            return;
        }
        m_missing = 0; // not UTF-8: this byte begins something else
    }
    if (c >= 0x80)
    {
        m_missing = c >= 0xF0 && c < 0xF8 ? 3 : c >= 0xE0 && c < 0xF0 ? 2 : c >= 0xC2 && c < 0xE0 ? 1 : 0;
        m_character = m_missing == 3 ? c & 0x07U : m_missing == 2 ? c & 0x0FU : c & 0x1FU;
        return;
    }
    switch (c)
    {
    case '\r':
    case '\n':
        out.push_back({Key::enter});
        break;
    case '\t':
        out.push_back({Key::tab});
        break;
    case 0x7F:
    case 0x08:
        out.push_back({Key::backspace});
        break;
    case 0x01: // Ctrl-A
        out.push_back({Key::home});
        break;
    case 0x03:
    case 0x04:
        out.push_back({Key::cancel});
        break;
    case 0x05: // Ctrl-E
        out.push_back({Key::end});
        break;
    case 0x0B:
        out.push_back({Key::erase_end});
        break;
    case 0x15:
        out.push_back({Key::erase_start});
        break;
    case 0x17:
        out.push_back({Key::erase_word});
        break;
    default:
        if (printable(c))
            out.push_back({Key::text, c});
    }
}

// --- LineEditor -------------------------------------------------------------------------------------------------

LineEditor::LineEditor(std::string_view prompt, bool secret) : m_prompt(from_utf8(prompt)), m_secret(secret) {}

std::string LineEditor::line() const
{
    return to_utf8(m_line);
}

std::string LineEditor::prompt() const
{
    return to_utf8(m_prompt);
}

void LineEditor::set(std::u32string line)
{
    m_line = std::move(line);
    m_cursor = m_line.size();
}

void LineEditor::go_to(std::size_t index)
{
    if (m_place == m_history.size())
        m_typed = m_line;
    m_place = index;
    set(index == m_history.size() ? std::exchange(m_typed, {}) : m_history[index]);
}

void LineEditor::press(KeyPress const& key)
{
    auto const at = static_cast<std::ptrdiff_t>(m_cursor);
    switch (key.key)
    {
    case Key::text:
        if (printable(key.character) && m_line.size() < max_line)
            m_line.insert(m_line.begin() + at, key.character), ++m_cursor;
        break;
    case Key::backspace:
        if (m_cursor > 0)
            m_line.erase(--m_cursor, 1);
        break;
    case Key::remove:
        if (m_cursor < m_line.size())
            m_line.erase(m_cursor, 1);
        break;
    case Key::left:
        if (m_cursor > 0)
            --m_cursor;
        break;
    case Key::right:
        if (m_cursor < m_line.size())
            ++m_cursor;
        break;
    case Key::home:
        m_cursor = 0;
        break;
    case Key::end:
        m_cursor = m_line.size();
        break;
    case Key::up:
        if (m_place > 0)
            go_to(m_place - 1);
        break;
    case Key::down:
        if (m_place < m_history.size())
            go_to(m_place + 1);
        break;
    case Key::erase_word:
    {
        auto from = m_cursor;
        while (from > 0 && m_line[from - 1] == U' ')
            --from;
        while (from > 0 && m_line[from - 1] != U' ')
            --from;
        m_line.erase(from, m_cursor - from);
        m_cursor = from;
        break;
    }
    case Key::erase_start:
        m_line.erase(0, m_cursor);
        m_cursor = 0;
        break;
    case Key::erase_end:
        m_line.erase(m_cursor);
        break;
    case Key::enter:
    case Key::tab:
    case Key::cancel:
        break;
    }
}

std::string LineEditor::take()
{
    auto out = line();
    if (!m_secret && m_line.find_first_not_of(U' ') != std::u32string::npos && (m_history.empty() || m_history.back() != m_line))
    {
        m_history.push_back(m_line);
        if (m_history.size() > max_history)
            m_history.erase(m_history.begin());
    }
    m_place = m_history.size();
    m_typed.clear();
    set({});
    return out;
}

std::vector<std::string> LineEditor::complete(std::vector<std::string> lines)
{
    if (lines.empty())
        return {};
    std::ranges::sort(lines);
    lines.erase(std::unique(lines.begin(), lines.end()), lines.end()); // Clang 14 does not compile that of std::ranges
    auto common = from_utf8(lines.front());
    for (auto const& line : lines)
    {
        auto const other = from_utf8(line);
        auto const [end, ignored] = std::ranges::mismatch(common, other);
        common.erase(end, common.end());
    }
    if (lines.size() == 1)
        common += U' ';
    if (common.size() > m_line.size() && common.starts_with(m_line))
    {
        set(std::move(common));
        return {};
    }
    // Nothing more in common: only the last words, which are what differs.
    auto const start = to_utf8(m_line).rfind(' ');
    if (start != std::string::npos)
        for (auto& line : lines)
            line.erase(0, std::min(start + 1, line.size()));
    return lines;
}

LineEditor::Row LineEditor::row(std::size_t columns) const
{
    auto const room = std::max<std::size_t>(columns, 2) - 1;
    // A window too narrow for the prompt: the line alone.
    auto const prompt_width = width_of(m_prompt);
    bool const with_prompt = prompt_width + 8 <= room;
    auto const space = room - (with_prompt ? prompt_width : 0);
    auto const stars = m_secret ? std::u32string(m_line.size(), U'*') : std::u32string{};
    std::u32string_view const all{m_secret ? stars : m_line};
    std::size_t first = 0;
    // One column for the cursor itself when it is at the end.
    while (first < m_cursor && width_of(all.substr(first, m_cursor - first)) >= space)
        ++first;
    std::size_t last = first;
    for (std::size_t used = 0; last < all.size() && used + width(all[last]) <= space; ++last)
        used += width(all[last]);
    Row out;
    if (with_prompt)
        out.text = to_utf8(m_prompt);
    out.text += to_utf8(all.substr(first, last - first));
    out.cursor = (with_prompt ? prompt_width : 0) + width_of(all.substr(first, m_cursor - first));
    return out;
}

} // namespace cm::log::detail
