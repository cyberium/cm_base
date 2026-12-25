// SPDX-License-Identifier: MIT
// SHA1, incremental or in one call.
//
// A failure of OpenSSL is sticky: once an update fails, finish() returns the error. A digest is never returned
// unless every byte was hashed.
//
//     auto const digest = cm::crypto::sha1({salt, identity});
//     if (!digest)
//         return cm::unexpected(digest.error());
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/crypto/Error.h>

#include <array>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <span>
#include <string_view>

#include <openssl/types.h>

namespace cm::crypto
{

inline constexpr std::size_t sha1_size = 20;
using Sha1Digest = std::array<std::uint8_t, sha1_size>;

class Sha1
{
public:
    Sha1() noexcept;

    Sha1& update(std::span<const std::uint8_t> data) noexcept;
    Sha1& update(std::string_view text) noexcept { return update(text_bytes(text)); }

    // Ends the hash. The object cannot be updated afterwards.
    [[nodiscard]] cm::expected<Sha1Digest, CryptoError> finish() noexcept;

private:
    struct Deleter
    {
        void operator()(EVP_MD_CTX* ctx) const noexcept;
    };

    std::unique_ptr<EVP_MD_CTX, Deleter> m_ctx;
    bool m_ok = false;
};

// The SHA1 of the concatenation of the parts.
[[nodiscard]] cm::expected<Sha1Digest, CryptoError> sha1(std::initializer_list<std::span<const std::uint8_t>> parts) noexcept;

} // namespace cm::crypto
