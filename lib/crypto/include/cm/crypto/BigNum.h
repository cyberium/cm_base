// SPDX-License-Identifier: MIT
// Big unsigned integers (OpenSSL BIGNUM), converted from and to fixed-size byte arrays.
//
// Like the byte reader, failure is sticky: an operation that fails (out of memory, division by zero) returns a
// failed number, and every operation on a failed number fails too. Compute, then check once when converting back
// to bytes:
//
//     auto const v = g.mod_exp(x, n);
//     auto const bytes = v.to_le<32>();   // the error of any step above, or the value
//
// Byte conversions are fixed-size and zero-padded: the protocol hashes numbers at their full width, never at
// their minimal size.
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/crypto/Error.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#include <openssl/types.h>

namespace cm::crypto
{

class BigNum
{
public:
    BigNum() noexcept = default; // a failed number

    [[nodiscard]] static BigNum from_le(std::span<const std::uint8_t> bytes) noexcept;
    [[nodiscard]] static BigNum from_be(std::span<const std::uint8_t> bytes) noexcept;
    [[nodiscard]] static BigNum from_word(std::uint64_t value) noexcept;

    BigNum(BigNum&&) noexcept = default;
    BigNum& operator=(BigNum&&) noexcept = default;
    BigNum(BigNum const&) = delete;
    BigNum& operator=(BigNum const&) = delete;
    ~BigNum() = default;

    [[nodiscard]] BigNum clone() const noexcept;

    [[nodiscard]] bool ok() const noexcept { return m_bn != nullptr; }
    // False for a failed number.
    [[nodiscard]] bool is_zero() const noexcept;
    // Bytes needed to write the number (0 for zero or a failed number).
    [[nodiscard]] std::size_t byte_size() const noexcept;

    // Marks the number as secret: an exponentiation by it runs in constant time. Its memory is wiped when freed
    // (every number is).
    BigNum& secret() noexcept;

    [[nodiscard]] BigNum add(BigNum const& other) const noexcept;
    [[nodiscard]] BigNum mul(BigNum const& other) const noexcept;
    // The remainder, always in [0, m).
    [[nodiscard]] BigNum mod(BigNum const& m) const noexcept;
    [[nodiscard]] BigNum mod_add(BigNum const& other, BigNum const& m) const noexcept;
    [[nodiscard]] BigNum mod_sub(BigNum const& other, BigNum const& m) const noexcept;
    [[nodiscard]] BigNum mod_mul(BigNum const& other, BigNum const& m) const noexcept;
    [[nodiscard]] BigNum mod_exp(BigNum const& exponent, BigNum const& m) const noexcept;

    // Writes the number on exactly out.size() bytes, little- or big-endian, zero-padded. Fails if it is longer.
    [[nodiscard]] cm::expected<void, CryptoError> to_le(std::span<std::uint8_t> out) const noexcept;
    [[nodiscard]] cm::expected<void, CryptoError> to_be(std::span<std::uint8_t> out) const noexcept;

    template <std::size_t N>
    [[nodiscard]] cm::expected<std::array<std::uint8_t, N>, CryptoError> to_le() const noexcept
    {
        std::array<std::uint8_t, N> out{};
        if (auto const written = to_le(out); !written)
            return cm::unexpected(written.error());
        return out;
    }

    template <std::size_t N>
    [[nodiscard]] cm::expected<std::array<std::uint8_t, N>, CryptoError> to_be() const noexcept
    {
        std::array<std::uint8_t, N> out{};
        if (auto const written = to_be(out); !written)
            return cm::unexpected(written.error());
        return out;
    }

private:
    struct Deleter
    {
        void operator()(BIGNUM* bn) const noexcept;
    };

    explicit BigNum(BIGNUM* bn) noexcept : m_bn(bn) {}

    std::unique_ptr<BIGNUM, Deleter> m_bn;
};

} // namespace cm::crypto
