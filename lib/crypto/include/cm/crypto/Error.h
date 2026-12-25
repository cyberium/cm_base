// SPDX-License-Identifier: MIT
// Errors of the crypto library, and helpers on secret bytes.
#pragma once

#include <cstdint>
#include <span>
#include <string_view>

namespace cm::crypto
{

enum class CryptoError : std::uint8_t
{
    library_failure, // OpenSSL failed (out of memory, missing algorithm)
    too_large,       // a number does not fit the requested size
    invalid_key,     // an SRP6 public key that would make the exchange trivial (zero modulo N)
    proof_mismatch,  // the peer's proof does not match: wrong password or wrong session key
    invalid_input,   // malformed input (base32, digit count...)
};

// Compares two byte ranges in a time that does not depend on their content. False when the sizes differ.
[[nodiscard]] bool equal_constant_time(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept;

// Overwrites memory with zeros, in a way the compiler cannot optimise away.
void wipe(std::span<std::uint8_t> bytes) noexcept;

// The bytes of a text, to hash or sign it.
[[nodiscard]] inline std::span<const std::uint8_t> text_bytes(std::string_view text) noexcept
{
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

} // namespace cm::crypto
