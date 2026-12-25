// SPDX-License-Identifier: MIT
// Hexadecimal helpers for the tests.
#pragma once

#include <cm/crypto/Error.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cm::test
{

inline std::vector<std::uint8_t> from_hex(std::string_view text)
{
    auto const nibble = [](char c) -> std::uint8_t {
        if (c >= '0' && c <= '9')
            return static_cast<std::uint8_t>(c - '0');
        if (c >= 'a' && c <= 'f')
            return static_cast<std::uint8_t>(c - 'a' + 10);
        return static_cast<std::uint8_t>(c - 'A' + 10);
    };
    std::vector<std::uint8_t> out;
    for (std::size_t i = 0; i + 1 < text.size(); i += 2)
        out.push_back(static_cast<std::uint8_t>((nibble(text[i]) << 4) | nibble(text[i + 1])));
    return out;
}

template <std::size_t N>
std::array<std::uint8_t, N> array_from_hex(std::string_view text)
{
    std::array<std::uint8_t, N> out{};
    auto const bytes = from_hex(text);
    for (std::size_t i = 0; i < N && i < bytes.size(); ++i)
        out[i] = bytes[i];
    return out;
}

// A number written in big-endian hexadecimal (as the legacy realmd database stores it), as little-endian bytes.
template <std::size_t N>
std::array<std::uint8_t, N> le_from_be_hex(std::string_view text)
{
    auto const bytes = from_hex(text);
    std::array<std::uint8_t, N> out{};
    for (std::size_t i = 0; i < bytes.size() && i < N; ++i)
        out[i] = bytes[bytes.size() - 1 - i];
    return out;
}

inline std::string to_hex(std::span<const std::uint8_t> bytes)
{
    constexpr std::string_view digits = "0123456789abcdef";
    std::string out;
    for (auto const b : bytes)
    {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 0x0F]);
    }
    return out;
}

} // namespace cm::test

namespace cm::crypto
{
// Lets Boost.Test print errors in failed checks.
inline std::ostream& operator<<(std::ostream& out, CryptoError error)
{
    return out << "CryptoError(" << static_cast<int>(error) << ")";
}
} // namespace cm::crypto
