// SPDX-License-Identifier: MIT
// Keys of the link: Ed25519 key pairs and their fingerprints.
//
// Every program on a link has its own key pair; nobody shares a private key, and no authority signs anything. A key
// is known by its fingerprint: the SHA-256 of its public key in DER SubjectPublicKeyInfo form (the same bytes as
// `openssl pkey -pubout -outform DER`), written as 43 characters of unpadded base64url.
//
// Why Ed25519 rather than ECDSA P-256: deterministic signatures (no per-signature random nonce to get wrong), one
// fixed parameter set (nothing to choose, nothing to misconfigure), small keys (a 44-byte SPKI), constant-time
// implementations, and full support for TLS 1.3 and X.509 in OpenSSL since 1.1.1. P-256's advantages (FIPS
// modules, hardware tokens, old TLS stacks) do not matter here: both ends of every link are our own code.
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/link/Error.h>

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// OpenSSL types, without its headers.
using EVP_PKEY = struct evp_pkey_st;
using X509 = struct x509_st;

namespace cm::link
{

using Sha256 = std::array<std::uint8_t, 32>;

[[nodiscard]] Sha256 sha256(std::span<const std::uint8_t> data) noexcept;
[[nodiscard]] Sha256 sha256(std::string_view text) noexcept;

// Unpadded base64url (RFC 4648 §5). Decoding is strict: no padding, no other characters, canonical last character.
[[nodiscard]] std::string base64url_encode(std::span<const std::uint8_t> data);
[[nodiscard]] cm::expected<std::vector<std::uint8_t>, Errc> base64url_decode(std::string_view text);
[[nodiscard]] bool is_base64url(std::string_view text) noexcept;

// `count` random bytes from OpenSSL's CSPRNG.
[[nodiscard]] cm::expected<std::vector<std::uint8_t>, Error> random_bytes(std::size_t count);

class Fingerprint
{
public:
    static constexpr std::size_t size = 32;
    static constexpr std::size_t text_size = 43;

    constexpr Fingerprint() noexcept = default;
    constexpr explicit Fingerprint(const Sha256& digest) noexcept : m_digest(digest) {}

    // The fingerprint of a DER-encoded SubjectPublicKeyInfo.
    [[nodiscard]] static Fingerprint of_spki(std::span<const std::uint8_t> der) noexcept;
    [[nodiscard]] static cm::expected<Fingerprint, Error> of_key(const EVP_PKEY* key);
    [[nodiscard]] static cm::expected<Fingerprint, Error> of_certificate(const X509* certificate);
    [[nodiscard]] static cm::expected<Fingerprint, Errc> parse(std::string_view text);

    [[nodiscard]] std::string to_string() const;
    [[nodiscard]] constexpr const Sha256& digest() const noexcept { return m_digest; }
    [[nodiscard]] constexpr bool is_zero() const noexcept
    {
        for (auto const b : m_digest)
            if (b != 0)
                return false;
        return true;
    }

    auto operator<=>(const Fingerprint&) const = default;

private:
    Sha256 m_digest{};
};

class KeyPair
{
public:
    // A new Ed25519 key pair.
    [[nodiscard]] static cm::expected<KeyPair, Error> generate();
    // Reads a PKCS#8 PEM private key, as written by private_pem(). Only Ed25519 keys are accepted.
    [[nodiscard]] static cm::expected<KeyPair, Error> from_pem(std::string_view pem);

    // The private key as unencrypted PKCS#8 PEM. Store it readable by its owner only.
    [[nodiscard]] cm::expected<std::string, Error> private_pem() const;

    [[nodiscard]] const Fingerprint& fingerprint() const noexcept { return m_fingerprint; }
    [[nodiscard]] EVP_PKEY* native() const noexcept { return m_key.get(); }

private:
    struct Free
    {
        void operator()(EVP_PKEY* key) const noexcept;
    };

    static cm::expected<KeyPair, Error> adopt(EVP_PKEY* key);

    std::shared_ptr<EVP_PKEY> m_key;
    Fingerprint m_fingerprint;
};

} // namespace cm::link
