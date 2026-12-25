// SPDX-License-Identifier: MIT
#include <cm/crypto/BigNum.h>

#include <limits>

#include <openssl/bn.h>

namespace cm::crypto
{

namespace
{
struct CtxDeleter
{
    void operator()(BN_CTX* ctx) const noexcept { BN_CTX_free(ctx); }
};
using CtxPtr = std::unique_ptr<BN_CTX, CtxDeleter>;

bool fits_int(std::size_t size) noexcept
{
    return size <= static_cast<std::size_t>(std::numeric_limits<int>::max());
}
} // namespace

void BigNum::Deleter::operator()(BIGNUM* bn) const noexcept
{
    BN_clear_free(bn);
}

BigNum BigNum::from_le(std::span<const std::uint8_t> bytes) noexcept
{
    if (!fits_int(bytes.size()))
        return {};
    return BigNum{BN_lebin2bn(bytes.data(), static_cast<int>(bytes.size()), nullptr)};
}

BigNum BigNum::from_be(std::span<const std::uint8_t> bytes) noexcept
{
    if (!fits_int(bytes.size()))
        return {};
    return BigNum{BN_bin2bn(bytes.data(), static_cast<int>(bytes.size()), nullptr)};
}

BigNum BigNum::from_word(std::uint64_t value) noexcept
{
    std::array<std::uint8_t, 8> bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<std::uint8_t>(value >> (8 * i));
    return from_le(bytes);
}

BigNum BigNum::clone() const noexcept
{
    if (!ok())
        return {};
    return BigNum{BN_dup(m_bn.get())};
}

bool BigNum::is_zero() const noexcept
{
    return ok() && BN_is_zero(m_bn.get()) == 1;
}

std::size_t BigNum::byte_size() const noexcept
{
    if (!ok())
        return 0;
    return static_cast<std::size_t>(BN_num_bytes(m_bn.get()));
}

BigNum& BigNum::secret() noexcept
{
    if (ok())
        BN_set_flags(m_bn.get(), BN_FLG_CONSTTIME);
    return *this;
}

BigNum BigNum::add(BigNum const& other) const noexcept
{
    if (!ok() || !other.ok())
        return {};
    BigNum result{BN_new()};
    if (!result.ok() || BN_add(result.m_bn.get(), m_bn.get(), other.m_bn.get()) != 1)
        return {};
    return result;
}

BigNum BigNum::mul(BigNum const& other) const noexcept
{
    if (!ok() || !other.ok())
        return {};
    CtxPtr const ctx{BN_CTX_new()};
    BigNum result{BN_new()};
    if (!ctx || !result.ok() || BN_mul(result.m_bn.get(), m_bn.get(), other.m_bn.get(), ctx.get()) != 1)
        return {};
    return result;
}

BigNum BigNum::mod(BigNum const& m) const noexcept
{
    if (!ok() || !m.ok() || m.is_zero())
        return {};
    CtxPtr const ctx{BN_CTX_new()};
    BigNum result{BN_new()};
    if (!ctx || !result.ok() || BN_nnmod(result.m_bn.get(), m_bn.get(), m.m_bn.get(), ctx.get()) != 1)
        return {};
    return result;
}

BigNum BigNum::mod_add(BigNum const& other, BigNum const& m) const noexcept
{
    if (!ok() || !other.ok() || !m.ok() || m.is_zero())
        return {};
    CtxPtr const ctx{BN_CTX_new()};
    BigNum result{BN_new()};
    if (!ctx || !result.ok() ||
        BN_mod_add(result.m_bn.get(), m_bn.get(), other.m_bn.get(), m.m_bn.get(), ctx.get()) != 1)
        return {};
    return result;
}

BigNum BigNum::mod_sub(BigNum const& other, BigNum const& m) const noexcept
{
    if (!ok() || !other.ok() || !m.ok() || m.is_zero())
        return {};
    CtxPtr const ctx{BN_CTX_new()};
    BigNum result{BN_new()};
    if (!ctx || !result.ok() ||
        BN_mod_sub(result.m_bn.get(), m_bn.get(), other.m_bn.get(), m.m_bn.get(), ctx.get()) != 1)
        return {};
    return result;
}

BigNum BigNum::mod_mul(BigNum const& other, BigNum const& m) const noexcept
{
    if (!ok() || !other.ok() || !m.ok() || m.is_zero())
        return {};
    CtxPtr const ctx{BN_CTX_new()};
    BigNum result{BN_new()};
    if (!ctx || !result.ok() ||
        BN_mod_mul(result.m_bn.get(), m_bn.get(), other.m_bn.get(), m.m_bn.get(), ctx.get()) != 1)
        return {};
    return result;
}

BigNum BigNum::mod_exp(BigNum const& exponent, BigNum const& m) const noexcept
{
    if (!ok() || !exponent.ok() || !m.ok() || m.is_zero())
        return {};
    CtxPtr const ctx{BN_CTX_new()};
    BigNum result{BN_new()};
    if (!ctx || !result.ok() ||
        BN_mod_exp(result.m_bn.get(), m_bn.get(), exponent.m_bn.get(), m.m_bn.get(), ctx.get()) != 1)
        return {};
    return result;
}

cm::expected<void, CryptoError> BigNum::to_le(std::span<std::uint8_t> out) const noexcept
{
    if (!ok() || !fits_int(out.size()))
        return cm::unexpected(CryptoError::library_failure);
    if (BN_bn2lebinpad(m_bn.get(), out.data(), static_cast<int>(out.size())) < 0)
        return cm::unexpected(CryptoError::too_large);
    return {};
}

cm::expected<void, CryptoError> BigNum::to_be(std::span<std::uint8_t> out) const noexcept
{
    if (!ok() || !fits_int(out.size()))
        return cm::unexpected(CryptoError::library_failure);
    if (BN_bn2binpad(m_bn.get(), out.data(), static_cast<int>(out.size())) < 0)
        return cm::unexpected(CryptoError::too_large);
    return {};
}

} // namespace cm::crypto
