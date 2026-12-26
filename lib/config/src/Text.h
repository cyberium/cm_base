// SPDX-License-Identifier: MIT
// The text of a configuration file.
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cm::config
{

struct Entry
{
    std::string name;
    std::string value;
    bool quoted = false; // in the text: not a number, whatever it looks like
    bool set = true;     // false, only in a database: known, and left to the program
};

[[nodiscard]] std::string lower(std::string_view text);
[[nodiscard]] std::string_view trim(std::string_view text) noexcept;
// Without the spaces around it, then without its quotes: what is between them is kept as it is.
[[nodiscard]] std::string_view clean_value(std::string_view text) noexcept;
[[nodiscard]] bool is_number(std::string_view text);
// What a program that wants a number can read: 1 or 0 for true or false, yes or no, on or off; the text itself when a number of 32
// bits begins it; else nothing.
[[nodiscard]] std::optional<std::string> as_number(std::string_view text);

struct Line
{
    std::size_t number = 0; // from 1
    std::string text;
};

struct Parsed
{
    std::vector<Entry> entries; // in the order of the text; a name given twice is there twice
    std::vector<Line> wrong;    // what is not a setting, a comment or a title
};

[[nodiscard]] Parsed parse(std::string_view text);
// The last one of this name, whatever the case; nullptr when there is none.
[[nodiscard]] Entry const* find_entry(std::vector<Entry> const& entries, std::string_view name);
Entry const* find_entry(std::vector<Entry> const&& entries, std::string_view name) = delete;

// The lines that explain a setting in the comments of a documentation (Settings.h), four spaces before each.
[[nodiscard]] std::string explain(std::string_view documentation, std::string_view name);

} // namespace cm::config
