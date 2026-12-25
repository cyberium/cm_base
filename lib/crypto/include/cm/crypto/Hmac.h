// SPDX-License-Identifier: MIT
// HMAC-SHA1 (RFC 2104).
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/crypto/Error.h>
#include <cm/crypto/Sha1.h>

#include <cstdint>
#include <initializer_list>
#include <span>

namespace cm::crypto
{

// The HMAC-SHA1 of the concatenation of the parts. The key must not be empty.
[[nodiscard]] cm::expected<Sha1Digest, CryptoError> hmac_sha1(
    std::span<const std::uint8_t> key, std::initializer_list<std::span<const std::uint8_t>> parts) noexcept;

[[nodiscard]] inline cm::expected<Sha1Digest, CryptoError> hmac_sha1(
    std::span<const std::uint8_t> key, std::span<const std::uint8_t> data) noexcept
{
    return hmac_sha1(key, {data});
}

} // namespace cm::crypto
