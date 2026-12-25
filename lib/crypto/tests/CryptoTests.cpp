// SPDX-License-Identifier: MIT
#define BOOST_TEST_MODULE cm_crypto
#include <boost/test/included/unit_test.hpp>

#include "TestHex.h"

#include <cm/crypto/BigNum.h>
#include <cm/crypto/Error.h>
#include <cm/crypto/Hmac.h>
#include <cm/crypto/Random.h>
#include <cm/crypto/Sha1.h>

#include <array>
#include <string>

using namespace cm::crypto;
using cm::test::from_hex;
using cm::test::to_hex;

BOOST_AUTO_TEST_SUITE(sha1_and_hmac)

BOOST_AUTO_TEST_CASE(sha1_known_vectors)
{
    auto const empty = sha1({});
    BOOST_REQUIRE(empty.has_value());
    BOOST_TEST(to_hex(*empty) == "da39a3ee5e6b4b0d3255bfef95601890afd80709");

    auto const abc = sha1({text_bytes("abc")});
    BOOST_REQUIRE(abc.has_value());
    BOOST_TEST(to_hex(*abc) == "a9993e364706816aba3e25717850c26c9cd0d89d");
}

BOOST_AUTO_TEST_CASE(sha1_incremental_equals_one_shot)
{
    Sha1 hash;
    hash.update("ab").update(std::string_view{}).update("c");
    auto const digest = hash.finish();
    BOOST_REQUIRE(digest.has_value());
    BOOST_TEST(to_hex(*digest) == "a9993e364706816aba3e25717850c26c9cd0d89d");
    // Finished: a second finish fails rather than returning a digest of nothing.
    BOOST_TEST(!hash.finish().has_value());
}

BOOST_AUTO_TEST_CASE(hmac_sha1_rfc2202)
{
    std::array<std::uint8_t, 20> key{};
    key.fill(0x0b);
    auto const first = hmac_sha1(key, text_bytes("Hi There"));
    BOOST_REQUIRE(first.has_value());
    BOOST_TEST(to_hex(*first) == "b617318655057264e28bc0b6fb378c8ef146be00");

    auto const second = hmac_sha1(text_bytes("Jefe"), {text_bytes("what do ya "), text_bytes("want for nothing?")});
    BOOST_REQUIRE(second.has_value());
    BOOST_TEST(to_hex(*second) == "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79");

    BOOST_TEST(!hmac_sha1({}, text_bytes("x")).has_value());
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(big_numbers)

BOOST_AUTO_TEST_CASE(byte_order_and_fixed_width)
{
    std::array<std::uint8_t, 3> const le_bytes{0x01, 0x02, 0x03};
    auto const n = BigNum::from_le(le_bytes);
    BOOST_TEST(n.byte_size() == 3u);

    auto const wide = n.to_le<5>();
    BOOST_REQUIRE(wide.has_value());
    BOOST_TEST(to_hex(*wide) == "0102030000");
    auto const be = n.to_be<4>();
    BOOST_REQUIRE(be.has_value());
    BOOST_TEST(to_hex(*be) == "00030201");

    auto const narrow = n.to_le<2>();
    BOOST_REQUIRE(!narrow.has_value());
    BOOST_TEST(narrow.error() == CryptoError::too_large);
}

BOOST_AUTO_TEST_CASE(arithmetic)
{
    auto const m = BigNum::from_word(97);
    auto const result = BigNum::from_word(5).mod_exp(BigNum::from_word(3), m); // 125 mod 97 = 28
    BOOST_TEST(*result.to_le<1>() == (std::array<std::uint8_t, 1>{28}));
    BOOST_TEST(*BigNum::from_word(3).mod_sub(BigNum::from_word(5), m).to_le<1>() == (std::array<std::uint8_t, 1>{95}));
    BOOST_TEST(*BigNum::from_word(90).mod_add(BigNum::from_word(10), m).to_le<1>() == (std::array<std::uint8_t, 1>{3}));
    BOOST_TEST(*BigNum::from_word(20).mod_mul(BigNum::from_word(5), m).to_le<1>() == (std::array<std::uint8_t, 1>{3}));
    BOOST_TEST(*BigNum::from_word(200).mod(m).to_le<1>() == (std::array<std::uint8_t, 1>{6}));
    BOOST_TEST(*BigNum::from_word(200).add(BigNum::from_word(56)).to_le<2>() == (std::array<std::uint8_t, 2>{0, 1}));
    BOOST_TEST(*BigNum::from_word(16).mul(BigNum::from_word(16)).to_le<2>() == (std::array<std::uint8_t, 2>{0, 1}));
    BOOST_TEST(BigNum::from_word(0).is_zero());
    BOOST_TEST(BigNum::from_word(7).clone().byte_size() == 1u);
}

BOOST_AUTO_TEST_CASE(failure_is_sticky)
{
    auto const failed = BigNum::from_word(5).mod(BigNum::from_word(0)); // division by zero
    BOOST_TEST(!failed.ok());
    BOOST_TEST(!failed.is_zero());
    auto const later = failed.mod_exp(BigNum::from_word(2), BigNum::from_word(7)).add(BigNum::from_word(1));
    BOOST_TEST(!later.ok());
    auto const bytes = later.to_le<4>();
    BOOST_REQUIRE(!bytes.has_value());
    BOOST_TEST(bytes.error() == CryptoError::library_failure);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(random_and_helpers)

BOOST_AUTO_TEST_CASE(system_random_fills)
{
    SystemRandom random;
    auto const a = random_array<32>(random);
    auto const b = random_array<32>(random);
    BOOST_REQUIRE(a.has_value());
    BOOST_REQUIRE(b.has_value());
    BOOST_TEST(to_hex(*a) != to_hex(*b));
}

BOOST_AUTO_TEST_CASE(seeded_random_is_reproducible)
{
    SeededRandom first{42};
    SeededRandom second{42};
    SeededRandom other{43};
    auto const a = random_array<45>(first);
    BOOST_TEST(to_hex(*a) == to_hex(*random_array<45>(second)));
    BOOST_TEST(to_hex(*a) != to_hex(*random_array<45>(other)));
    // The streams stay in step across calls of different sizes.
    BOOST_TEST(to_hex(*random_array<8>(first)) == to_hex(*random_array<8>(second)));
}

BOOST_AUTO_TEST_CASE(constant_time_compare)
{
    auto const a = from_hex("0102");
    auto const b = from_hex("0102");
    auto const c = from_hex("0103");
    auto const d = from_hex("010203");
    BOOST_TEST(equal_constant_time(a, b));
    BOOST_TEST(!equal_constant_time(a, c));
    BOOST_TEST(!equal_constant_time(a, d));
    BOOST_TEST(equal_constant_time({}, {}));

    std::array<std::uint8_t, 4> secret{1, 2, 3, 4};
    wipe(secret);
    BOOST_TEST(to_hex(secret) == "00000000");
}

BOOST_AUTO_TEST_SUITE_END()
