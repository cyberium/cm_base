// SPDX-License-Identifier: MIT
#include <cm/crypto/BigNum.h>
#include <cm/crypto/Srp6.h>

#include <algorithm>

namespace cm::crypto::srp6
{

namespace
{

// The protocol's safe prime N, written big-endian as it is usually published.
constexpr std::array<std::uint8_t, key_size> prime_be{
    0x89, 0x4B, 0x64, 0x5E, 0x89, 0xE1, 0x53, 0x5B, 0xBD, 0xAD, 0x5B, 0x8B, 0x29, 0x06, 0x50, 0x53,
    0x08, 0x01, 0xB1, 0x8E, 0xBF, 0xBF, 0x5E, 0x8F, 0xAB, 0x3C, 0x82, 0x87, 0x2A, 0x3E, 0x9B, 0xB7};

constexpr std::array<std::uint8_t, key_size> reversed(std::array<std::uint8_t, key_size> const& in) noexcept
{
    std::array<std::uint8_t, key_size> out{};
    for (std::size_t i = 0; i < key_size; ++i)
        out[i] = in[key_size - 1 - i];
    return out;
}

constexpr std::array<std::uint8_t, key_size> prime_le = reversed(prime_be);
constexpr std::array<std::uint8_t, 1> generator_bytes{generator};

BigNum prime_number() noexcept
{
    return BigNum::from_le(prime_le);
}

// u = SHA1(A | B), as a number. A failed number if hashing fails.
BigNum scrambler(PublicKey const& client_public_key, PublicKey const& server_public_key) noexcept
{
    auto const digest = sha1({client_public_key, server_public_key});
    if (!digest)
        return {};
    return BigNum::from_le(*digest);
}

// K: SHA1 of the even bytes of S and SHA1 of its odd bytes, interleaved. S is taken at its full 32 bytes.
cm::expected<SessionKey, CryptoError> interleave(BigNum const& secret) noexcept
{
    auto bytes = secret.to_le<key_size>();
    if (!bytes)
        return cm::unexpected(bytes.error());

    std::array<std::uint8_t, key_size / 2> even{};
    std::array<std::uint8_t, key_size / 2> odd{};
    for (std::size_t i = 0; i < key_size / 2; ++i)
    {
        even[i] = (*bytes)[2 * i];
        odd[i] = (*bytes)[2 * i + 1];
    }
    auto const even_hash = sha1({even});
    auto const odd_hash = sha1({odd});
    wipe(*bytes);
    wipe(even);
    wipe(odd);
    if (!even_hash || !odd_hash)
        return cm::unexpected(CryptoError::library_failure);

    SessionKey key{};
    for (std::size_t i = 0; i < sha1_size; ++i)
    {
        key[2 * i] = (*even_hash)[i];
        key[2 * i + 1] = (*odd_hash)[i];
    }
    return key;
}

// M1 = SHA1((SHA1(N) xor SHA1(g)) | SHA1(account) | salt | A | B | K).
cm::expected<Sha1Digest, CryptoError> client_proof_of(std::string_view account, Salt const& salt,
    PublicKey const& client_public_key, PublicKey const& server_public_key, SessionKey const& session_key) noexcept
{
    auto const prime_hash = sha1({prime_le});
    auto const generator_hash = sha1({generator_bytes});
    auto const account_hash = sha1({text_bytes(account)});
    if (!prime_hash || !generator_hash || !account_hash)
        return cm::unexpected(CryptoError::library_failure);

    Sha1Digest group_hash{};
    for (std::size_t i = 0; i < sha1_size; ++i)
        group_hash[i] = static_cast<std::uint8_t>((*prime_hash)[i] ^ (*generator_hash)[i]);

    return sha1({group_hash, *account_hash, salt, client_public_key, server_public_key, session_key});
}

} // namespace

std::span<const std::uint8_t, key_size> prime() noexcept
{
    return prime_le;
}

std::string upper_latin(std::string_view text)
{
    std::string out{text};
    for (char& c : out)
    {
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

cm::expected<Sha1Digest, CryptoError> identity_hash(std::string_view account, std::string_view password)
{
    auto const upper_account = upper_latin(account);
    auto upper_password = upper_latin(password);
    constexpr std::array<std::uint8_t, 1> colon{':'};
    auto digest = sha1({text_bytes(upper_account), colon, text_bytes(upper_password)});
    wipe({reinterpret_cast<std::uint8_t*>(upper_password.data()), upper_password.size()});
    return digest;
}

cm::expected<Verifier, CryptoError> make_verifier(Salt const& salt, Sha1Digest const& identity) noexcept
{
    auto x_bytes = sha1({salt, identity});
    if (!x_bytes)
        return cm::unexpected(x_bytes.error());
    auto x = BigNum::from_le(*x_bytes);
    wipe(*x_bytes);
    x.secret();
    return BigNum::from_word(generator).mod_exp(x, prime_number()).to_le<key_size>();
}

cm::expected<Credentials, CryptoError> make_credentials(
    std::string_view account, std::string_view password, RandomSource& random)
{
    Credentials credentials;
    if (auto const filled = random.fill(credentials.salt); !filled)
        return cm::unexpected(filled.error());
    auto const identity = identity_hash(account, password);
    if (!identity)
        return cm::unexpected(identity.error());
    auto const verifier = make_verifier(credentials.salt, *identity);
    if (!verifier)
        return cm::unexpected(verifier.error());
    credentials.verifier = *verifier;
    return credentials;
}

cm::expected<Server, CryptoError> Server::start(
    Salt const& salt, Verifier const& verifier, PrivateKey const& private_key) noexcept
{
    auto const n = prime_number();
    auto b = BigNum::from_le(private_key);
    b.secret();
    auto const g_b = BigNum::from_word(generator).mod_exp(b, n);
    auto const k_v = BigNum::from_word(multiplier).mod_mul(BigNum::from_le(verifier), n);
    auto const public_key = k_v.mod_add(g_b, n).to_le<key_size>();
    if (!public_key)
        return cm::unexpected(public_key.error());
    if (std::all_of(public_key->begin(), public_key->end(), [](std::uint8_t byte) { return byte == 0; }))
        return cm::unexpected(CryptoError::invalid_key);

    Server server;
    server.m_salt = salt;
    server.m_verifier = verifier;
    server.m_private_key = private_key;
    server.m_public_key = *public_key;
    return server;
}

cm::expected<SessionKey, CryptoError> Server::verify(
    std::string_view account, PublicKey const& client_public_key, Sha1Digest const& client_proof) const
{
    auto const n = prime_number();
    auto const a_public = BigNum::from_le(client_public_key);
    auto const a_reduced = a_public.mod(n);
    if (!a_reduced.ok())
        return cm::unexpected(CryptoError::library_failure);
    if (a_reduced.is_zero())
        return cm::unexpected(CryptoError::invalid_key);

    auto const u = scrambler(client_public_key, m_public_key);
    if (!u.ok())
        return cm::unexpected(CryptoError::library_failure);
    if (u.is_zero())
        return cm::unexpected(CryptoError::invalid_key);

    auto b = BigNum::from_le(m_private_key);
    b.secret();
    auto const v_u = BigNum::from_le(m_verifier).mod_exp(u, n);
    auto const secret = a_reduced.mod_mul(v_u, n).mod_exp(b, n);
    auto const session_key = interleave(secret);
    if (!session_key)
        return cm::unexpected(session_key.error());

    auto const expected_proof = client_proof_of(account, m_salt, client_public_key, m_public_key, *session_key);
    if (!expected_proof)
        return cm::unexpected(expected_proof.error());
    if (!equal_constant_time(*expected_proof, client_proof))
        return cm::unexpected(CryptoError::proof_mismatch);
    return session_key;
}

cm::expected<Sha1Digest, CryptoError> server_proof(
    PublicKey const& client_public_key, Sha1Digest const& client_proof, SessionKey const& session_key) noexcept
{
    return sha1({client_public_key, client_proof, session_key});
}

cm::expected<ClientResult, CryptoError> client_compute(std::string_view account, std::string_view password,
    Salt const& salt, PublicKey const& server_public_key, PrivateKey const& private_key)
{
    auto const n = prime_number();
    auto const b_public = BigNum::from_le(server_public_key);
    auto const b_reduced = b_public.mod(n);
    if (!b_reduced.ok())
        return cm::unexpected(CryptoError::library_failure);
    if (b_reduced.is_zero())
        return cm::unexpected(CryptoError::invalid_key);

    auto const g = BigNum::from_word(generator);
    auto a = BigNum::from_le(private_key);
    a.secret();
    ClientResult result;
    if (auto const written = g.mod_exp(a, n).to_le(result.public_key); !written)
        return cm::unexpected(written.error());

    auto const u = scrambler(result.public_key, server_public_key);
    auto const upper_account = upper_latin(account);
    auto const identity = identity_hash(upper_account, password);
    if (!identity)
        return cm::unexpected(identity.error());
    auto x_bytes = sha1({salt, *identity});
    if (!x_bytes)
        return cm::unexpected(x_bytes.error());
    auto x = BigNum::from_le(*x_bytes);
    wipe(*x_bytes);
    x.secret();

    auto const k_g_x = BigNum::from_word(multiplier).mod_mul(g.mod_exp(x, n), n);
    auto const base = b_reduced.mod_sub(k_g_x, n);
    auto exponent = a.add(u.mul(x));
    exponent.secret();
    auto const session_key = interleave(base.mod_exp(exponent, n));
    if (!session_key)
        return cm::unexpected(session_key.error());
    result.session_key = *session_key;

    auto const proof = client_proof_of(upper_account, salt, result.public_key, server_public_key, result.session_key);
    if (!proof)
        return cm::unexpected(proof.error());
    result.proof = *proof;
    return result;
}

} // namespace cm::crypto::srp6
