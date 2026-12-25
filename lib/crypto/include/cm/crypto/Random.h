// SPDX-License-Identifier: MIT
// Sources of random bytes. Code that needs randomness takes a RandomSource, so tests and fuzzers can replay it.
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/crypto/Error.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace cm::crypto
{

class RandomSource
{
public:
    virtual ~RandomSource() = default;
    [[nodiscard]] virtual cm::expected<void, CryptoError> fill(std::span<std::uint8_t> out) noexcept = 0;
};

// The operating system's generator, through OpenSSL. The one for real keys.
class SystemRandom final : public RandomSource
{
public:
    [[nodiscard]] cm::expected<void, CryptoError> fill(std::span<std::uint8_t> out) noexcept override;
};

// Reproducible bytes derived from a seed (SHA1 in counter mode). For tests and fuzzing only, never for real keys.
class SeededRandom final : public RandomSource
{
public:
    explicit SeededRandom(std::uint64_t seed) noexcept : m_seed(seed) {}
    [[nodiscard]] cm::expected<void, CryptoError> fill(std::span<std::uint8_t> out) noexcept override;

private:
    std::uint64_t m_seed;
    std::uint64_t m_counter = 0;
};

template <std::size_t N>
[[nodiscard]] cm::expected<std::array<std::uint8_t, N>, CryptoError> random_array(RandomSource& random) noexcept
{
    std::array<std::uint8_t, N> out{};
    if (auto const filled = random.fill(out); !filled)
        return cm::unexpected(filled.error());
    return out;
}

} // namespace cm::crypto
