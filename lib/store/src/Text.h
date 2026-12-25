// SPDX-License-Identifier: MIT
// Small text helpers for messages.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace cm::store::detail
{

// The parts one after the other; each part is anything a std::string_view can be made of.
template <class... Parts>
std::string concat(Parts const&... parts)
{
    std::string out;
    out.reserve((std::string_view{parts}.size() + ... + std::size_t{0}));
    (out.append(std::string_view{parts}), ...);
    return out;
}

// "0x0000abcd": 8 hexadecimal digits.
inline std::string hex32(std::uint32_t value)
{
    constexpr std::string_view digits = "0123456789abcdef";
    std::string out = "0x00000000";
    for (std::size_t i = 0; i < 8; ++i)
        out[9 - i] = digits[(value >> (4 * i)) & 0xF];
    return out;
}

// "20261101T093000Z" for a Unix time (UTC, proleptic Gregorian calendar); with `extended`, "2026-11-01T09:30:00Z".
inline std::string utc_stamp(std::int64_t unix_time, bool extended = false)
{
    auto days = unix_time / 86400;
    auto seconds = unix_time % 86400;
    if (seconds < 0)
    {
        seconds += 86400;
        --days;
    }
    // Days since 1970-01-01 to year, month, day (H. Hinnant's civil_from_days).
    auto const z = days + 719468;
    auto const era = (z >= 0 ? z : z - 146096) / 146097;
    auto const doe = z - era * 146097;
    auto const yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    auto const doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    auto const mp = (5 * doy + 2) / 153;
    auto const day = doy - (153 * mp + 2) / 5 + 1;
    auto const month = mp < 10 ? mp + 3 : mp - 9;
    auto const year = yoe + era * 400 + (month <= 2 ? 1 : 0);

    auto two = [](std::int64_t value) {
        std::string out(2, '0');
        out[0] = static_cast<char>('0' + value / 10);
        out[1] = static_cast<char>('0' + value % 10);
        return out;
    };
    std::string year_text = std::to_string(year);
    if (year_text.size() < 4)
        year_text.insert(0, 4 - year_text.size(), '0');
    if (extended)
        return concat(year_text, "-", two(month), "-", two(day), "T", two(seconds / 3600), ":", two(seconds / 60 % 60),
                      ":", two(seconds % 60), "Z");
    return concat(year_text, two(month), two(day), "T", two(seconds / 3600), two(seconds / 60 % 60),
                  two(seconds % 60), "Z");
}

} // namespace cm::store::detail
