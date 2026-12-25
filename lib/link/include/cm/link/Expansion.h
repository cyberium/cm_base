// SPDX-License-Identifier: MIT
// The expansion of the game: what a realm runs, what a map or relay process serves, what a character's rows are
// written for. On the wire it is one byte, its value below. The game side also gives it to
// each relay and map process at its start (its version for its whole life), and compares expansions by their order: a
// later expansion has a greater value.
//
// No dependency: a program that needs only the expansion includes this header alone.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace cm::link
{

// Values in release order; never insert one (a new expansion goes at the end, and the wire keeps every value).
enum class Expansion : std::uint8_t
{
    classic, // 1.12.1
    tbc,     // 2.4.3
    wotlk,   // 3.3.5a
};

// The last expansion, and how many there are: a new one moves both.
inline constexpr Expansion last_expansion = Expansion::wotlk;
inline constexpr std::size_t expansion_count = static_cast<std::size_t>(last_expansion) + 1;
static_assert(static_cast<std::uint8_t>(Expansion::classic) == 0 && static_cast<std::uint8_t>(Expansion::tbc) == 1 &&
                  static_cast<std::uint8_t>(Expansion::wotlk) == 2 && expansion_count == 3,
              "the expansions' values are on the wire and in the release order: append, never insert");

// "classic", "tbc", "wotlk".
[[nodiscard]] constexpr std::string_view to_string(Expansion expansion) noexcept
{
    switch (expansion)
    {
    case Expansion::classic: return "classic";
    case Expansion::tbc: return "tbc";
    case Expansion::wotlk: return "wotlk";
    }
    return "unknown";
}

// The names of to_string, and "vanilla" for classic.
[[nodiscard]] constexpr std::optional<Expansion> parse_expansion(std::string_view text) noexcept
{
    if (text == "vanilla")
        return Expansion::classic;
    for (auto const expansion : {Expansion::classic, Expansion::tbc, Expansion::wotlk})
        if (text == to_string(expansion))
            return expansion;
    return std::nullopt;
}

} // namespace cm::link
