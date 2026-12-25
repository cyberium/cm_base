// SPDX-License-Identifier: MIT
#include <cm/crypto/Random.h>
#include <cm/crypto/Sha1.h>

#include <algorithm>
#include <limits>

#include <openssl/rand.h>

namespace cm::crypto
{

cm::expected<void, CryptoError> SystemRandom::fill(std::span<std::uint8_t> out) noexcept
{
    while (!out.empty())
    {
        auto const chunk = std::min<std::size_t>(out.size(), static_cast<std::size_t>(std::numeric_limits<int>::max()));
        if (RAND_bytes(out.data(), static_cast<int>(chunk)) != 1)
            return cm::unexpected(CryptoError::library_failure);
        out = out.subspan(chunk);
    }
    return {};
}

cm::expected<void, CryptoError> SeededRandom::fill(std::span<std::uint8_t> out) noexcept
{
    while (!out.empty())
    {
        std::array<std::uint8_t, 16> block{};
        for (std::size_t i = 0; i < 8; ++i)
        {
            block[i] = static_cast<std::uint8_t>(m_seed >> (8 * i));
            block[8 + i] = static_cast<std::uint8_t>(m_counter >> (8 * i));
        }
        ++m_counter;
        auto const digest = sha1({block});
        if (!digest)
            return cm::unexpected(digest.error());
        auto const chunk = std::min(out.size(), digest->size());
        std::copy_n(digest->begin(), chunk, out.begin());
        out = out.subspan(chunk);
    }
    return {};
}

} // namespace cm::crypto
