// SPDX-License-Identifier: MIT
#include <boost/test/unit_test.hpp>

#include "TestHex.h"

#include <cm/crypto/Srp6.h>

#include <array>
#include <string_view>

using namespace cm::crypto;
using namespace cm::crypto::srp6;
using cm::test::le_from_be_hex;
using cm::test::to_hex;

namespace
{

// The demo accounts of the official realmd database (password = account name), with their salt and verifier as
// that database stores them: big-endian hexadecimal.
struct DemoAccount
{
    std::string_view name;
    std::string_view verifier;
    std::string_view salt;
};

constexpr std::array<DemoAccount, 4> demo_accounts{{
    {"ADMINISTRATOR", "312B99EEF1C0196BB73B79D114CE161C5D089319E6EF54FAA6117DAB8B672C14",
        "8EB5DE915AA3D805FA7099CF61C0BB8A77990EA869078A0C5B9EEE55828F4505"},
    {"GAMEMASTER", "681F5A7D4DE26DBFD3060EE37E03B79FD154875FB18F44DBF843963F193FC1AC",
        "8873CD861DEFBF124232D6A29E4884E34C73385304A8AC44175976B1003DCFD7"},
    {"MODERATOR", "2CA85C9853E44A6DCE09FC92EBDE57EF20975281EB7604326E25751AF8576859",
        "AD68B088D7BCE5E4B734495A7A956F1D5DD1BAB61FB0FEE46C737D93EC166DF5"},
    {"PLAYER", "3738EC7E7C731FD431C716990C6D97CA5C1D50EF0DA7DE9819076DE1D03AA891",
        "EBA23AF194D89B8061CA7FEBA06D336B1C38D8FBDABA76F2C51D45141362D881"},
}};

template <std::size_t N>
std::array<std::uint8_t, N> sequence(std::uint8_t first)
{
    std::array<std::uint8_t, N> out{};
    for (std::size_t i = 0; i < N; ++i)
        out[i] = static_cast<std::uint8_t>(first + i);
    return out;
}

} // namespace

BOOST_AUTO_TEST_SUITE(srp6_exchange)

BOOST_AUTO_TEST_CASE(prime_is_little_endian)
{
    std::array<std::uint8_t, key_size> n{};
    std::copy(prime().begin(), prime().end(), n.begin());
    BOOST_TEST(to_hex(n) == to_hex(le_from_be_hex<32>("894B645E89E1535BBDAD5B8B290650530801B18EBFBF5E8FAB3C82872A3E9BB7")));
}

BOOST_AUTO_TEST_CASE(upper_case_is_latin_only)
{
    BOOST_TEST(upper_latin("abc-XYZ_09 \xc3\xa9z") == "ABC-XYZ_09 \xc3\xa9Z");
}

BOOST_AUTO_TEST_CASE(identity_hash_ignores_case)
{
    auto const lower = identity_hash("administrator", "administrator");
    auto const upper = identity_hash("ADMINISTRATOR", "ADMINISTRATOR");
    BOOST_REQUIRE(lower.has_value());
    BOOST_TEST(to_hex(*lower) == to_hex(*upper));
    BOOST_TEST(to_hex(*lower) == "a34b29541b87b7e4823683ce6c7bf6ae68beaaac");
}

// The verifiers stored by the official realmd for its demo accounts: our fixed-width computation must give them.
BOOST_AUTO_TEST_CASE(demo_accounts_verifiers)
{
    for (auto const& account : demo_accounts)
    {
        auto const salt = le_from_be_hex<salt_size>(account.salt);
        auto const identity = identity_hash(account.name, account.name);
        BOOST_REQUIRE(identity.has_value());
        auto const verifier = make_verifier(salt, *identity);
        BOOST_REQUIRE(verifier.has_value());
        BOOST_TEST(to_hex(*verifier) == to_hex(le_from_be_hex<key_size>(account.verifier)), account.name);
    }
}

// Every value of one exchange, computed by an independent implementation (a Python script that logged into the
// legacy realmd successfully with the same formulas). Inputs: account "Tester", password "Secret", salt 01..20,
// b = 40..52, a = 80..92 (little-endian byte sequences).
BOOST_AUTO_TEST_CASE(reference_exchange)
{
    auto const salt = sequence<salt_size>(0x01);
    auto const b = sequence<private_key_size>(0x40);
    auto const a = sequence<private_key_size>(0x80);

    auto const identity = identity_hash("Tester", "Secret");
    auto const verifier = make_verifier(salt, *identity);
    BOOST_REQUIRE(verifier.has_value());
    BOOST_TEST(to_hex(*verifier) == "93a3ccdffae6a8a26fe38f942d40e408bc000155681fac04e4e78bd795ea074d");

    auto const server = Server::start(salt, *verifier, b);
    BOOST_REQUIRE(server.has_value());
    BOOST_TEST(to_hex(server->public_key()) == "42a767b0d79b6e1dd7aadf0a1b69b543f43491124c4339c803de93996ae4da2b");

    auto const client = client_compute("Tester", "Secret", salt, server->public_key(), a);
    BOOST_REQUIRE(client.has_value());
    BOOST_TEST(to_hex(client->public_key) == "78fee5c4ddb5e8c613e8160322190f27769af7d0a3caa1d371d0e8624d215c17");
    BOOST_TEST(to_hex(client->session_key) ==
        "70f2b7f23cc2c24d46d73424167c5bb5ef6fb1feef81ede67100411ccb8842d754b5281540bd23d1");
    BOOST_TEST(to_hex(client->proof) == "df4560062a4781d07736d4827200de91f1b15b03");

    auto const key = server->verify("TESTER", client->public_key, client->proof);
    BOOST_REQUIRE(key.has_value());
    BOOST_TEST(to_hex(*key) == to_hex(client->session_key));

    auto const m2 = server_proof(client->public_key, client->proof, *key);
    BOOST_REQUIRE(m2.has_value());
    BOOST_TEST(to_hex(*m2) == "d28c02a26389e51aeeaa9f15d4d4c08c12e553d1");
}

// Many exchanges with random values: client and server always agree, including when a number has leading zeros.
BOOST_AUTO_TEST_CASE(random_exchanges_always_agree)
{
    SeededRandom random{7};
    int leading_zero_secrets = 0;
    for (int round = 0; round < 600; ++round)
    {
        auto const credentials = make_credentials("player", "pass", random);
        BOOST_REQUIRE(credentials.has_value());
        auto const server = Server::start(credentials->salt, credentials->verifier, *random_array<private_key_size>(random));
        BOOST_REQUIRE(server.has_value());
        auto const client = client_compute("player", "pass", credentials->salt, server->public_key(),
            *random_array<private_key_size>(random));
        BOOST_REQUIRE(client.has_value());
        auto const key = server->verify("PLAYER", client->public_key, client->proof);
        BOOST_REQUIRE_MESSAGE(key.has_value(), "round " << round);
        BOOST_TEST(to_hex(*key) == to_hex(client->session_key));
        if (client->public_key.back() == 0 || server->public_key().back() == 0)
            ++leading_zero_secrets;
    }
    // About 2 rounds in 256 have a public key with a zero leading byte: the case realmd gets wrong.
    BOOST_TEST(leading_zero_secrets > 0);
}

BOOST_AUTO_TEST_CASE(wrong_password_is_a_mismatch)
{
    SeededRandom random{8};
    auto const credentials = make_credentials("player", "right", random);
    auto const server = Server::start(credentials->salt, credentials->verifier, *random_array<private_key_size>(random));
    auto const client = client_compute("player", "wrong", credentials->salt, server->public_key(),
        *random_array<private_key_size>(random));
    BOOST_REQUIRE(client.has_value());
    auto const key = server->verify("PLAYER", client->public_key, client->proof);
    BOOST_REQUIRE(!key.has_value());
    BOOST_TEST(key.error() == CryptoError::proof_mismatch);

    // The proof covers the account name too.
    auto const good = client_compute("player", "right", credentials->salt, server->public_key(),
        *random_array<private_key_size>(random));
    BOOST_TEST(server->verify("PLAYER", good->public_key, good->proof).has_value());
    BOOST_TEST(!server->verify("PLAYER2", good->public_key, good->proof).has_value());
}

BOOST_AUTO_TEST_CASE(public_key_zero_modulo_n_is_rejected)
{
    SeededRandom random{9};
    auto const credentials = make_credentials("player", "pass", random);
    auto const server = Server::start(credentials->salt, credentials->verifier, *random_array<private_key_size>(random));
    Sha1Digest const proof{};

    PublicKey zero{};
    auto const with_zero = server->verify("PLAYER", zero, proof);
    BOOST_REQUIRE(!with_zero.has_value());
    BOOST_TEST(with_zero.error() == CryptoError::invalid_key);

    PublicKey n{};
    std::copy(prime().begin(), prime().end(), n.begin());
    auto const with_n = server->verify("PLAYER", n, proof);
    BOOST_REQUIRE(!with_n.has_value());
    BOOST_TEST(with_n.error() == CryptoError::invalid_key);

    auto const client = client_compute("player", "pass", credentials->salt, zero, *random_array<private_key_size>(random));
    BOOST_REQUIRE(!client.has_value());
    BOOST_TEST(client.error() == CryptoError::invalid_key);
}

BOOST_AUTO_TEST_SUITE_END()
