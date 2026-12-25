// SPDX-License-Identifier: MIT
#include <cm/crypto/Hmac.h>

#include <array>
#include <memory>

#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/params.h>

namespace cm::crypto
{

namespace
{
struct MacDeleter
{
    void operator()(EVP_MAC* mac) const noexcept { EVP_MAC_free(mac); }
};
struct MacCtxDeleter
{
    void operator()(EVP_MAC_CTX* ctx) const noexcept { EVP_MAC_CTX_free(ctx); }
};
} // namespace

cm::expected<Sha1Digest, CryptoError> hmac_sha1(
    std::span<const std::uint8_t> key, std::initializer_list<std::span<const std::uint8_t>> parts) noexcept
{
    if (key.empty())
        return cm::unexpected(CryptoError::invalid_input);

    std::unique_ptr<EVP_MAC, MacDeleter> const mac{EVP_MAC_fetch(nullptr, "HMAC", nullptr)};
    if (!mac)
        return cm::unexpected(CryptoError::library_failure);
    std::unique_ptr<EVP_MAC_CTX, MacCtxDeleter> const ctx{EVP_MAC_CTX_new(mac.get())};
    if (!ctx)
        return cm::unexpected(CryptoError::library_failure);

    std::array<char, 5> digest_name{'S', 'H', 'A', '1', '\0'};
    std::array<OSSL_PARAM, 2> const params{
        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest_name.data(), 0), OSSL_PARAM_construct_end()};
    if (EVP_MAC_init(ctx.get(), key.data(), key.size(), params.data()) != 1)
        return cm::unexpected(CryptoError::library_failure);

    for (auto const part : parts)
    {
        if (!part.empty() && EVP_MAC_update(ctx.get(), part.data(), part.size()) != 1)
            return cm::unexpected(CryptoError::library_failure);
    }

    Sha1Digest digest{};
    std::size_t length = 0;
    if (EVP_MAC_final(ctx.get(), digest.data(), &length, digest.size()) != 1 || length != digest.size())
        return cm::unexpected(CryptoError::library_failure);
    return digest;
}

} // namespace cm::crypto
