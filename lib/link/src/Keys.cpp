// SPDX-License-Identifier: MIT
#include <cm/link/Keys.h>

#include "OpenSsl.h"

#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <climits>
#include <limits>

namespace cm::link
{

namespace
{

constexpr std::string_view base64url_alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

// 0..63 for an alphabet character, -1 otherwise.
int base64url_value(char c) noexcept
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '-')
        return 62;
    if (c == '_')
        return 63;
    return -1;
}

} // namespace

Sha256 sha256(std::span<const std::uint8_t> data) noexcept
{
    Sha256 digest{};
    SHA256(data.data(), data.size(), digest.data());
    return digest;
}

Sha256 sha256(std::string_view text) noexcept
{
    return sha256(std::span<const std::uint8_t>{reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
}

std::string base64url_encode(std::span<const std::uint8_t> data)
{
    std::string out;
    out.reserve((data.size() * 4 + 2) / 3);
    std::size_t i = 0;
    for (; i + 3 <= data.size(); i += 3)
    {
        std::uint32_t const block = (std::uint32_t{data[i]} << 16) | (std::uint32_t{data[i + 1]} << 8) | data[i + 2];
        out += base64url_alphabet[(block >> 18) & 63];
        out += base64url_alphabet[(block >> 12) & 63];
        out += base64url_alphabet[(block >> 6) & 63];
        out += base64url_alphabet[block & 63];
    }
    auto const rest = data.size() - i;
    if (rest == 1)
    {
        std::uint32_t const block = std::uint32_t{data[i]} << 16;
        out += base64url_alphabet[(block >> 18) & 63];
        out += base64url_alphabet[(block >> 12) & 63];
    }
    else if (rest == 2)
    {
        std::uint32_t const block = (std::uint32_t{data[i]} << 16) | (std::uint32_t{data[i + 1]} << 8);
        out += base64url_alphabet[(block >> 18) & 63];
        out += base64url_alphabet[(block >> 12) & 63];
        out += base64url_alphabet[(block >> 6) & 63];
    }
    return out;
}

bool is_base64url(std::string_view text) noexcept
{
    for (char const c : text)
        if (base64url_value(c) < 0)
            return false;
    return true;
}

cm::expected<std::vector<std::uint8_t>, Errc> base64url_decode(std::string_view text)
{
    if (text.size() % 4 == 1)
        return cm::unexpected(Errc::malformed);
    std::vector<std::uint8_t> out;
    out.reserve(text.size() * 3 / 4);
    std::uint32_t block = 0;
    int bits = 0;
    for (char const c : text)
    {
        int const value = base64url_value(c);
        if (value < 0)
            return cm::unexpected(Errc::malformed);
        block = (block << 6) | static_cast<std::uint32_t>(value);
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            out.push_back(static_cast<std::uint8_t>(block >> bits));
            block &= (1u << bits) - 1;
        }
    }
    if (block != 0) // non-zero padding bits: not the canonical form
        return cm::unexpected(Errc::malformed);
    return out;
}

cm::expected<std::vector<std::uint8_t>, Error> random_bytes(std::size_t count)
{
    std::vector<std::uint8_t> out(count);
    if (count > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        RAND_bytes(out.data(), static_cast<int>(count)) != 1)
        return cm::unexpected(detail::openssl_error("RAND_bytes"));
    return out;
}

// ---- Fingerprint ----

Fingerprint Fingerprint::of_spki(std::span<const std::uint8_t> der) noexcept
{
    return Fingerprint{sha256(der)};
}

cm::expected<Fingerprint, Error> Fingerprint::of_key(const EVP_PKEY* key)
{
    if (key == nullptr)
        return cm::unexpected(Error{Errc::invalid_argument, "no key"});
    // OpenSSL 1.1 takes a non-const key; it is not modified.
    auto* const mutable_key = const_cast<EVP_PKEY*>(key);
    int const length = i2d_PUBKEY(mutable_key, nullptr);
    if (length <= 0)
        return cm::unexpected(detail::openssl_error("i2d_PUBKEY"));
    std::vector<std::uint8_t> der(static_cast<std::size_t>(length));
    unsigned char* cursor = der.data();
    if (i2d_PUBKEY(mutable_key, &cursor) != length)
        return cm::unexpected(detail::openssl_error("i2d_PUBKEY"));
    return of_spki(der);
}

cm::expected<Fingerprint, Error> Fingerprint::of_certificate(const X509* certificate)
{
    if (certificate == nullptr)
        return cm::unexpected(Error{Errc::invalid_argument, "no certificate"});
    return of_key(X509_get0_pubkey(certificate));
}

cm::expected<Fingerprint, Errc> Fingerprint::parse(std::string_view text)
{
    if (text.size() != text_size)
        return cm::unexpected(Errc::malformed);
    auto const bytes = base64url_decode(text);
    if (!bytes || bytes->size() != size)
        return cm::unexpected(Errc::malformed);
    Sha256 digest{};
    for (std::size_t i = 0; i < size; ++i)
        digest[i] = (*bytes)[i];
    return Fingerprint{digest};
}

std::string Fingerprint::to_string() const
{
    return base64url_encode(m_digest);
}

// ---- KeyPair ----

void KeyPair::Free::operator()(EVP_PKEY* key) const noexcept
{
    EVP_PKEY_free(key);
}

cm::expected<KeyPair, Error> KeyPair::adopt(EVP_PKEY* raw_key)
{
    detail::PkeyPtr key{raw_key};
    auto fingerprint = Fingerprint::of_key(key.get());
    if (!fingerprint)
        return cm::unexpected(std::move(fingerprint).error());
    KeyPair pair;
    pair.m_key = std::shared_ptr<EVP_PKEY>{key.release(), Free{}};
    pair.m_fingerprint = *fingerprint;
    return pair;
}

cm::expected<KeyPair, Error> KeyPair::generate()
{
    detail::PkeyCtxPtr context{EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr)};
    if (!context || EVP_PKEY_keygen_init(context.get()) <= 0)
        return cm::unexpected(detail::openssl_error("Ed25519 key generation"));
    EVP_PKEY* key = nullptr;
    if (EVP_PKEY_keygen(context.get(), &key) <= 0)
        return cm::unexpected(detail::openssl_error("Ed25519 key generation"));
    return adopt(key);
}

cm::expected<KeyPair, Error> KeyPair::from_pem(std::string_view pem)
{
    if (pem.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return cm::unexpected(Error{Errc::invalid_argument, "PEM too large"});
    detail::BioPtr bio{BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()))};
    if (!bio)
        return cm::unexpected(detail::openssl_error("BIO_new_mem_buf"));
    detail::PkeyPtr key{PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr)};
    if (!key)
        return cm::unexpected(detail::openssl_error("reading the private key"));
    if (EVP_PKEY_id(key.get()) != EVP_PKEY_ED25519)
        return cm::unexpected(Error{Errc::invalid_argument, "not an Ed25519 key"});
    return adopt(key.release());
}

cm::expected<std::string, Error> KeyPair::private_pem() const
{
    if (!m_key)
        return cm::unexpected(Error{Errc::invalid_argument, "no key"});
    detail::BioPtr bio{BIO_new(BIO_s_mem())};
    if (!bio || PEM_write_bio_PrivateKey(bio.get(), m_key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1)
        return cm::unexpected(detail::openssl_error("writing the private key"));
    char* data = nullptr;
    long const size = BIO_get_mem_data(bio.get(), &data);
    if (size <= 0 || data == nullptr)
        return cm::unexpected(detail::openssl_error("writing the private key"));
    std::string pem{data, static_cast<std::size_t>(size)};
    OPENSSL_cleanse(data, static_cast<std::size_t>(size));
    return pem;
}

} // namespace cm::link
