// SPDX-License-Identifier: MIT
#include <cm/crypto/Hmac.h>
#include <cm/crypto/Totp.h>

#include <array>

namespace cm::crypto
{

namespace
{
constexpr std::uint32_t max_digits = 9;

// The value of a base32 character, or -1.
int base32_value(char c) noexcept
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a';
    if (c >= '2' && c <= '7')
        return c - '2' + 26;
    return -1;
}

std::uint32_t power_of_ten(unsigned exponent) noexcept
{
    std::uint32_t value = 1;
    for (unsigned i = 0; i < exponent; ++i)
        value *= 10;
    return value;
}
} // namespace

cm::expected<std::vector<std::uint8_t>, CryptoError> base32_decode(std::string_view text)
{
    std::vector<std::uint8_t> out;
    out.reserve(text.size() * 5 / 8);
    std::uint32_t buffer = 0;
    unsigned bits = 0;
    bool padding = false;
    for (char const c : text)
    {
        if (c == ' ')
            continue;
        if (c == '=')
        {
            padding = true;
            continue;
        }
        auto const value = base32_value(c);
        if (value < 0 || padding)
            return cm::unexpected(CryptoError::invalid_input);
        buffer = (buffer << 5) | static_cast<std::uint32_t>(value);
        bits += 5;
        if (bits >= 8)
        {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>(buffer >> bits));
            buffer &= (1u << bits) - 1;
        }
    }
    if (out.empty())
        return cm::unexpected(CryptoError::invalid_input);
    return out;
}

std::string base32_encode(std::span<const std::uint8_t> bytes)
{
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
    std::string out;
    out.reserve((bytes.size() * 8 + 4) / 5);
    std::uint32_t buffer = 0;
    unsigned bits = 0;
    for (auto const byte : bytes)
    {
        buffer = (buffer << 8) | byte;
        bits += 8;
        while (bits >= 5)
        {
            bits -= 5;
            out.push_back(alphabet[(buffer >> bits) & 0x1F]);
        }
        buffer &= (1u << bits) - 1;
    }
    if (bits > 0)
        out.push_back(alphabet[(buffer << (5 - bits)) & 0x1F]);
    return out;
}

cm::expected<std::uint32_t, CryptoError> hotp(
    std::span<const std::uint8_t> key, std::uint64_t counter, unsigned digits) noexcept
{
    if (digits == 0 || digits > max_digits)
        return cm::unexpected(CryptoError::invalid_input);

    std::array<std::uint8_t, 8> message{};
    for (std::size_t i = 0; i < message.size(); ++i)
        message[i] = static_cast<std::uint8_t>(counter >> (8 * (message.size() - 1 - i)));
    auto const mac = hmac_sha1(key, message);
    if (!mac)
        return cm::unexpected(mac.error());

    // Dynamic truncation (RFC 4226 §5.3).
    auto const offset = static_cast<std::size_t>((*mac)[sha1_size - 1] & 0x0F);
    std::uint32_t const binary = (static_cast<std::uint32_t>((*mac)[offset] & 0x7F) << 24) |
        (static_cast<std::uint32_t>((*mac)[offset + 1]) << 16) | (static_cast<std::uint32_t>((*mac)[offset + 2]) << 8) |
        static_cast<std::uint32_t>((*mac)[offset + 3]);
    return binary % power_of_ten(digits);
}

cm::expected<std::uint32_t, CryptoError> totp(
    std::span<const std::uint8_t> key, std::int64_t unix_time, std::uint32_t step, unsigned digits) noexcept
{
    if (unix_time < 0 || step == 0)
        return cm::unexpected(CryptoError::invalid_input);
    return hotp(key, static_cast<std::uint64_t>(unix_time) / step, digits);
}

std::string format_code(std::uint32_t code, unsigned digits)
{
    std::string text = std::to_string(code);
    if (text.size() < digits)
        text.insert(0, digits - text.size(), '0');
    return text;
}

} // namespace cm::crypto
