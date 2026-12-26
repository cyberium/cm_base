// SPDX-License-Identifier: MIT
// The text of a configuration file.
#pragma once

#include <cm/bytes/Expected.h>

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

// In the order of the text; a name given twice is there twice. The error is the number of the first line that is not one.
[[nodiscard]] cm::expected<std::vector<Entry>, std::size_t> parse(std::string_view text);
// The last one of this name, whatever the case; nullptr when there is none.
[[nodiscard]] Entry const* find_entry(std::vector<Entry> const& entries, std::string_view name);
Entry const* find_entry(std::vector<Entry> const&& entries, std::string_view name) = delete;

// The lines that explain a setting in the comments of a documentation (Settings.h), four spaces before each.
[[nodiscard]] std::string explain(std::string_view documentation, std::string_view name);

} // namespace cm::config
