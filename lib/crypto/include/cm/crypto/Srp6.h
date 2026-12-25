// SPDX-License-Identifier: MIT
// SRP6 as the World of Warcraft login protocol uses it (all client builds from 1.12 to 3.3.5).
//
// N is the protocol's 32-byte safe prime, g = 7, k = 3. Every number travels and is hashed little-endian at a fixed
// width: 32 bytes for N, A, B, S, the salt and the verifier, 40 bytes for the session key K. (Hashing numbers at
// their minimal width makes about one login in 256 fail at random, whenever a leading byte is zero.)
//
//     identity  I  = SHA1(UPPER(account) ":" UPPER(password))      UPPER: Latin letters only
//     private   x  = SHA1(salt | I)
//     verifier  v  = g^x mod N
//     server    B  = (k v + g^b) mod N                              b: 19 random bytes
//     scrambler u  = SHA1(A | B)
//     secret    S  = (A v^u)^b mod N  =  (B - k g^x)^(a + u x) mod N
//     key       K  = SHA1 of the even bytes of S, interleaved with SHA1 of its odd bytes
//     proofs    M1 = SHA1((SHA1(N) xor SHA1(g)) | SHA1(account) | salt | A | B | K)
//               M2 = SHA1(A | M1 | K)
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/crypto/Error.h>
#include <cm/crypto/Random.h>
#include <cm/crypto/Sha1.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace cm::crypto::srp6
{

inline constexpr std::size_t key_size = 32;
inline constexpr std::size_t salt_size = 32;
inline constexpr std::size_t private_key_size = 19;
inline constexpr std::size_t session_key_size = 40;
inline constexpr std::uint8_t generator = 7;
inline constexpr std::uint8_t multiplier = 3;

using Salt = std::array<std::uint8_t, salt_size>;
using Verifier = std::array<std::uint8_t, key_size>;
using PublicKey = std::array<std::uint8_t, key_size>;
using PrivateKey = std::array<std::uint8_t, private_key_size>;
using SessionKey = std::array<std::uint8_t, session_key_size>;

// N, little-endian, as sent to the client.
[[nodiscard]] std::span<const std::uint8_t, key_size> prime() noexcept;

// Upper case for the Latin letters a-z only; every other byte is kept. Names and passwords are case-insensitive.
[[nodiscard]] std::string upper_latin(std::string_view text);

// I = SHA1(UPPER(account) ":" UPPER(password)).
[[nodiscard]] cm::expected<Sha1Digest, CryptoError> identity_hash(std::string_view account, std::string_view password);

// v = g^SHA1(salt | I) mod N.
[[nodiscard]] cm::expected<Verifier, CryptoError> make_verifier(Salt const& salt, Sha1Digest const& identity) noexcept;

struct Credentials
{
    Salt salt{};
    Verifier verifier{};
};

// A new random salt and its verifier, to create an account or change its password.
[[nodiscard]] cm::expected<Credentials, CryptoError> make_credentials(
    std::string_view account, std::string_view password, RandomSource& random);

class Server
{
public:
    // Computes B from the account's salt and verifier, and the private ephemeral b (19 random bytes).
    [[nodiscard]] static cm::expected<Server, CryptoError> start(
        Salt const& salt, Verifier const& verifier, PrivateKey const& private_key) noexcept;

    Server(Server const&) = default;
    Server(Server&&) noexcept = default;
    Server& operator=(Server const&) = default;
    Server& operator=(Server&&) noexcept = default;
    ~Server() { wipe(m_private_key); }

    [[nodiscard]] PublicKey const& public_key() const noexcept { return m_public_key; }
    [[nodiscard]] Salt const& salt() const noexcept { return m_salt; }

    // Checks the client's proof M1 and returns the session key K. `account` is the name exactly as the client sent
    // it. Errors: invalid_key (A is zero modulo N), proof_mismatch (wrong password), library_failure.
    [[nodiscard]] cm::expected<SessionKey, CryptoError> verify(
        std::string_view account, PublicKey const& client_public_key, Sha1Digest const& client_proof) const;

private:
    Server() noexcept = default;

    Salt m_salt{};
    Verifier m_verifier{};
    PrivateKey m_private_key{};
    PublicKey m_public_key{};
};

// M2 = SHA1(A | M1 | K), the server's answer to a correct M1.
[[nodiscard]] cm::expected<Sha1Digest, CryptoError> server_proof(
    PublicKey const& client_public_key, Sha1Digest const& client_proof, SessionKey const& session_key) noexcept;

// The client side (tests, tools): A, M1 and K from the password, the salt and B. `a` is the client's private
// ephemeral. The account is upper-cased as the real client does.
struct ClientResult
{
    PublicKey public_key{};
    Sha1Digest proof{};
    SessionKey session_key{};
};

[[nodiscard]] cm::expected<ClientResult, CryptoError> client_compute(std::string_view account,
    std::string_view password, Salt const& salt, PublicKey const& server_public_key, PrivateKey const& private_key);

} // namespace cm::crypto::srp6
