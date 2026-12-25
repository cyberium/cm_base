// SPDX-License-Identifier: MIT
// The text of the link: every string field is UTF-8, without NUL (they end in C APIs of the cores: names, patterns,
// reasons). A decoder refuses anything else; senders clip their free text with sanitize_text(). And the case of the
// names both sides compare (characters, channels): fold_case(), lower_letter(), upper_letter().
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace cm::link
{

namespace detail
{

// The length of the UTF-8 sequence that starts at `at`, or 0 when it is not a valid one (RFC 3629: no overlong form,
// no surrogate, nothing above U+10FFFF) or is a NUL.
[[nodiscard]] constexpr std::size_t utf8_sequence(std::string_view text, std::size_t at) noexcept
{
    auto const byte = [&](std::size_t i) { return static_cast<std::uint8_t>(text[i]); };
    auto const first = byte(at);
    if (first == 0)
        return 0;
    if (first < 0x80)
        return 1;
    std::size_t length = 0;
    std::uint32_t code = 0;
    if (first >= 0xC2 && first <= 0xDF)
    {
        length = 2;
        code = first & 0x1Fu;
    }
    else if (first >= 0xE0 && first <= 0xEF)
    {
        length = 3;
        code = first & 0x0Fu;
    }
    else if (first >= 0xF0 && first <= 0xF4)
    {
        length = 4;
        code = first & 0x07u;
    }
    else
        return 0;
    if (text.size() - at < length)
        return 0;
    for (std::size_t i = 1; i < length; ++i)
    {
        auto const next = byte(at + i);
        if ((next & 0xC0u) != 0x80u)
            return 0;
        code = (code << 6) | (next & 0x3Fu);
    }
    if (length == 3 && (code < 0x800 || (code >= 0xD800 && code <= 0xDFFF)))
        return 0;
    if (length == 4 && (code < 0x10000 || code > 0x10FFFF))
        return 0;
    return length;
}

} // namespace detail

// True when `text` is valid UTF-8 and holds no NUL: what every string field of the link must be.
[[nodiscard]] constexpr bool is_valid_text(std::string_view text) noexcept
{
    for (std::size_t at = 0; at < text.size();)
    {
        auto const length = detail::utf8_sequence(text, at);
        if (length == 0)
            return false;
        at += length;
    }
    return true;
}

// `text` made fit for a string field of at most `max_length` bytes: every NUL and every byte that does not start a
// valid UTF-8 sequence becomes '?', and the text is cut at a character boundary. For free text from elsewhere (error
// messages, details, reasons): identifiers are never repaired, they are refused.
[[nodiscard]] inline std::string sanitize_text(std::string_view text, std::size_t max_length)
{
    std::string out;
    out.reserve(text.size() < max_length ? text.size() : max_length);
    for (std::size_t at = 0; at < text.size();)
    {
        auto length = detail::utf8_sequence(text, at);
        if (out.size() + (length == 0 ? 1 : length) > max_length)
            break;
        if (length == 0)
        {
            out.push_back('?');
            length = 1;
        }
        else
            out.append(text.substr(at, length));
        at += length;
    }
    return out;
}

// `text` made safe to print on a terminal, one line of it (the consoles that follow logs): a control
// character never reaches the terminal, so that a line can neither fake another one nor drive the terminal. A line feed,
// a carriage return, a tab and ESC become the two characters \n, \r, \t, \e; the other C0 controls and DEL \xHH; the
// C1 controls (U+0080-U+009F) \u00HH; a byte that does not start a valid UTF-8 sequence (or a NUL) \xHH.
[[nodiscard]] inline std::string printable_text(std::string_view text)
{
    constexpr char digits[] = "0123456789ABCDEF";
    auto const hex = [&](std::string& out, std::string_view prefix, std::uint8_t value) {
        out.append(prefix);
        out.push_back(digits[value >> 4U]);
        out.push_back(digits[value & 0x0FU]);
    };
    std::string out;
    out.reserve(text.size());
    for (std::size_t at = 0; at < text.size();)
    {
        auto const byte = static_cast<std::uint8_t>(text[at]);
        auto const length = detail::utf8_sequence(text, at);
        if (length == 0)
        {
            hex(out, "\\x", byte);
            ++at;
            continue;
        }
        if (length == 1)
        {
            switch (byte)
            {
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            case 0x1B: out.append("\\e"); break;
            default:
                if (byte < 0x20 || byte == 0x7F)
                    hex(out, "\\x", byte);
                else
                    out.push_back(static_cast<char>(byte));
            }
            ++at;
            continue;
        }
        // U+0080-U+009F: 0xC2 0x80-0x9F.
        if (length == 2 && byte == 0xC2 && static_cast<std::uint8_t>(text[at + 1]) <= 0x9F)
            hex(out, "\\u00", static_cast<std::uint8_t>(text[at + 1]));
        else
            out.append(text.substr(at, length));
        at += length;
    }
    return out;
}

// The code points of `text`; none when it is not valid UTF-8 (or holds a NUL).
[[nodiscard]] inline std::optional<std::u32string> code_points(std::string_view text)
{
    std::u32string out;
    out.reserve(text.size());
    for (std::size_t at = 0; at < text.size();)
    {
        auto const length = detail::utf8_sequence(text, at);
        if (length == 0)
            return std::nullopt;
        auto const first = static_cast<std::uint8_t>(text[at]);
        char32_t code = length == 1   ? first
                        : length == 2 ? (first & 0x1Fu)
                        : length == 3 ? (first & 0x0Fu)
                                      : (first & 0x07u);
        for (std::size_t i = 1; i < length; ++i)
            code = (code << 6) | (static_cast<std::uint8_t>(text[at + i]) & 0x3Fu);
        out.push_back(code);
        at += length;
    }
    return out;
}

// Code points (valid ones: what code_points() gives) as UTF-8.
[[nodiscard]] inline std::string from_code_points(std::u32string_view points)
{
    std::string out;
    out.reserve(points.size());
    for (auto const c : points)
    {
        if (c < 0x80)
            out.push_back(static_cast<char>(c));
        else if (c < 0x800)
        {
            out.push_back(static_cast<char>(0xC0 | (c >> 6)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
        else if (c < 0x10000)
        {
            out.push_back(static_cast<char>(0xE0 | (c >> 12)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
        else
        {
            out.push_back(static_cast<char>(0xF0 | (c >> 18)));
            out.push_back(static_cast<char>(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

// The case of a letter in the names of the game (characters, channels), as cmangos knows it (its normalisation of
// names, read for its behaviour): basic Latin, the Latin-1 capitals and small letters (but × and ÷), the Latin
// Extended-A pairs U+0100-U+012F, the capital sharp s (U+1E9E ↔ ß), Cyrillic А-Я and Ё. Any other character keeps
// its case (Ł, Greek...).
[[nodiscard]] constexpr char32_t lower_letter(char32_t c) noexcept
{
    auto const in = [c](char32_t first, char32_t last) { return c >= first && c <= last; };
    if (in(U'A', U'Z') || in(0xC0, 0xD6) || in(0xD8, 0xDE) || in(0x0410, 0x042F))
        return c + 0x20;
    if (in(0x0100, 0x012F) && c % 2 == 0)
        return c + 1;
    if (c == 0x1E9E)
        return 0xDF;
    if (c == 0x0401)
        return 0x0451;
    return c;
}

[[nodiscard]] constexpr char32_t upper_letter(char32_t c) noexcept
{
    auto const in = [c](char32_t first, char32_t last) { return c >= first && c <= last; };
    if (in(U'a', U'z') || in(0xE0, 0xF6) || in(0xF8, 0xFE) || in(0x0430, 0x044F))
        return c - 0x20;
    if (in(0x0100, 0x012F) && c % 2 == 1)
        return c - 1;
    if (c == 0xDF)
        return 0x1E9E;
    if (c == 0x0451)
        return 0x0401;
    return c;
}

// A name with every letter in lower case (lower_letter): its key, two names that differ by case alone have one. Text
// that is not valid UTF-8 keeps its bytes.
[[nodiscard]] inline std::string fold_case(std::string_view text)
{
    auto points = code_points(text);
    if (!points)
        return std::string{text};
    for (auto& c : *points)
        c = lower_letter(c);
    return from_code_points(*points);
}

} // namespace cm::link
