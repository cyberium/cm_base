// SPDX-License-Identifier: MIT
#include <cm/crypto/Sha1.h>

#include <openssl/evp.h>

namespace cm::crypto
{

void Sha1::Deleter::operator()(EVP_MD_CTX* ctx) const noexcept
{
    EVP_MD_CTX_free(ctx);
}

Sha1::Sha1() noexcept : m_ctx(EVP_MD_CTX_new())
{
    m_ok = m_ctx != nullptr && EVP_DigestInit_ex(m_ctx.get(), EVP_sha1(), nullptr) == 1;
}

Sha1& Sha1::update(std::span<const std::uint8_t> data) noexcept
{
    if (m_ok && !data.empty())
        m_ok = EVP_DigestUpdate(m_ctx.get(), data.data(), data.size()) == 1;
    return *this;
}

cm::expected<Sha1Digest, CryptoError> Sha1::finish() noexcept
{
    if (!m_ok)
        return cm::unexpected(CryptoError::library_failure);
    m_ok = false; // finished: further updates and finishes fail
    Sha1Digest digest{};
    unsigned int length = 0;
    if (EVP_DigestFinal_ex(m_ctx.get(), digest.data(), &length) != 1 || length != digest.size())
        return cm::unexpected(CryptoError::library_failure);
    return digest;
}

cm::expected<Sha1Digest, CryptoError> sha1(std::initializer_list<std::span<const std::uint8_t>> parts) noexcept
{
    Sha1 hash;
    for (auto const part : parts)
        hash.update(part);
    return hash.finish();
}

} // namespace cm::crypto
