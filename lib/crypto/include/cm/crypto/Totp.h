// SPDX-License-Identifier: MIT
// One-time codes: HOTP (RFC 4226) and TOTP (RFC 6238) with HMAC-SHA1, and the base32 secrets (RFC 4648) that
// authenticator applications use.
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/crypto/Error.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cm::crypto
{

// Decodes base32 (RFC 4648 alphabet, either case). Spaces are ignored and '=' padding is accepted at the end only.
// Errors: invalid_input for any other character or an empty secret.
[[nodiscard]] cm::expected<std::vector<std::uint8_t>, CryptoError> base32_decode(std::string_view text);

// Encodes bytes in base32 (RFC 4648 alphabet, upper case), without '=' padding, as otpauth:// URIs carry secrets.
[[nodiscard]] std::string base32_encode(std::span<const std::uint8_t> bytes);

// HOTP: the code of `counter`, with 1 to 9 digits.
[[nodiscard]] cm::expected<std::uint32_t, CryptoError> hotp(
    std::span<const std::uint8_t> key, std::uint64_t counter, unsigned digits = 6) noexcept;

// TOTP: the code at `unix_time` (seconds), with steps of `step` seconds.
[[nodiscard]] cm::expected<std::uint32_t, CryptoError> totp(
    std::span<const std::uint8_t> key, std::int64_t unix_time, std::uint32_t step = 30, unsigned digits = 6) noexcept;

// The code as the user types it: zero-padded to `digits`.
[[nodiscard]] std::string format_code(std::uint32_t code, unsigned digits = 6);

} // namespace cm::crypto
