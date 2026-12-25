// SPDX-License-Identifier: MIT
#include <boost/test/unit_test.hpp>

#include "TestHex.h"

#include <cm/crypto/Totp.h>

#include <algorithm>
#include <array>
#include <span>
#include <cstdint>
#include <string>
#include <string_view>

using namespace cm::crypto;
using cm::test::to_hex;

namespace
{
std::string decoded_text(std::string_view base32)
{
    auto const bytes = base32_decode(base32);
    if (!bytes)
        return "<error>";
    return {bytes->begin(), bytes->end()};
}
} // namespace

BOOST_AUTO_TEST_SUITE(one_time_codes)

// RFC 4648 §10.
BOOST_AUTO_TEST_CASE(base32_rfc4648_vectors)
{
    BOOST_TEST(decoded_text("MY======") == "f");
    BOOST_TEST(decoded_text("MZXQ====") == "fo");
    BOOST_TEST(decoded_text("MZXW6===") == "foo");
    BOOST_TEST(decoded_text("MZXW6YQ=") == "foob");
    BOOST_TEST(decoded_text("MZXW6YTB") == "fooba");
    BOOST_TEST(decoded_text("MZXW6YTBOI======") == "foobar");
    BOOST_TEST(decoded_text("mzxw 6ytb oi") == "foobar"); // lower case and spaces, as apps display it
}

// RFC 4648 §10, without the padding.
BOOST_AUTO_TEST_CASE(base32_encode_vectors_and_round_trip)
{
    auto const encode = [](std::string_view text) {
        return base32_encode(std::span{reinterpret_cast<std::uint8_t const*>(text.data()), text.size()});
    };
    BOOST_TEST(encode("") == "");
    BOOST_TEST(encode("f") == "MY");
    BOOST_TEST(encode("fo") == "MZXQ");
    BOOST_TEST(encode("foo") == "MZXW6");
    BOOST_TEST(encode("foob") == "MZXW6YQ");
    BOOST_TEST(encode("fooba") == "MZXW6YTB");
    BOOST_TEST(encode("foobar") == "MZXW6YTBOI");
    BOOST_TEST(encode("12345678901234567890") == "GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ");
    std::array<std::uint8_t, 37> bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<std::uint8_t>(i * 97 + 13);
    for (std::size_t size = 1; size <= bytes.size(); ++size)
    {
        auto const decoded = base32_decode(base32_encode(std::span{bytes.data(), size}));
        BOOST_REQUIRE(decoded.has_value());
        BOOST_TEST(std::equal(decoded->begin(), decoded->end(), bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(size)));
        BOOST_TEST(decoded->size() == size);
    }
}

BOOST_AUTO_TEST_CASE(base32_rejects_garbage)
{
    BOOST_TEST(!base32_decode("").has_value());
    BOOST_TEST(!base32_decode("====").has_value());
    BOOST_TEST(!base32_decode("MZ1W").has_value());   // '1' is not in the alphabet
    BOOST_TEST(!base32_decode("MY==MY==").has_value()); // data after padding
    BOOST_TEST(!base32_decode("MZ\xc3\xa9").has_value());
}

// RFC 4226 appendix D: secret "12345678901234567890", counters 0 to 9.
BOOST_AUTO_TEST_CASE(hotp_rfc4226_vectors)
{
    auto const key = base32_decode("GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ");
    BOOST_REQUIRE(key.has_value());
    BOOST_TEST(std::string(key->begin(), key->end()) == "12345678901234567890");

    constexpr std::array<std::uint32_t, 10> expected{
        755224, 287082, 359152, 969429, 338314, 254676, 287922, 162583, 399871, 520489};
    for (std::uint64_t counter = 0; counter < expected.size(); ++counter)
        BOOST_TEST(*hotp(*key, counter) == expected[counter]);
}

// RFC 6238 appendix B, SHA1 column: 8 digits, 30-second steps.
BOOST_AUTO_TEST_CASE(totp_rfc6238_vectors)
{
    std::string_view const secret = "12345678901234567890";
    std::span<const std::uint8_t> const key{reinterpret_cast<const std::uint8_t*>(secret.data()), secret.size()};

    struct Vector
    {
        std::int64_t time;
        std::string_view code;
    };
    constexpr std::array<Vector, 6> vectors{{
        {59, "94287082"},
        {1111111109, "07081804"},
        {1111111111, "14050471"},
        {1234567890, "89005924"},
        {2000000000, "69279037"},
        {20000000000, "65353130"},
    }};
    for (auto const& v : vectors)
    {
        auto const code = totp(key, v.time, 30, 8);
        BOOST_REQUIRE(code.has_value());
        BOOST_TEST(format_code(*code, 8) == v.code);
    }
}

BOOST_AUTO_TEST_CASE(totp_rejects_bad_parameters)
{
    std::array<std::uint8_t, 4> const key{1, 2, 3, 4};
    BOOST_TEST(!totp(key, -1).has_value());
    BOOST_TEST(!totp(key, 100, 0).has_value());
    BOOST_TEST(!totp(key, 100, 30, 0).has_value());
    BOOST_TEST(!totp(key, 100, 30, 10).has_value());
    BOOST_TEST(!totp({}, 100).has_value());
    BOOST_TEST(format_code(42) == "000042");
    BOOST_TEST(format_code(123456) == "123456");
}

BOOST_AUTO_TEST_SUITE_END()
