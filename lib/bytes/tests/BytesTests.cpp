// SPDX-License-Identifier: MIT
#define BOOST_TEST_MODULE cm_bytes
#include <boost/test/included/unit_test.hpp>

#include <cm/bytes/Expected.h>
#include <cm/bytes/Reader.h>
#include <cm/bytes/Writer.h>

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

using cm::bytes::Reader;
using cm::bytes::ReadError;
using cm::bytes::Writer;
using cm::bytes::WriteError;

namespace
{
std::vector<std::uint8_t> bytes_of(std::initializer_list<int> values)
{
    std::vector<std::uint8_t> out;
    for (int const v : values)
        out.push_back(static_cast<std::uint8_t>(v));
    return out;
}
} // namespace

BOOST_AUTO_TEST_SUITE(reader)

BOOST_AUTO_TEST_CASE(integers_little_and_big_endian)
{
    auto const data = bytes_of({0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A});
    Reader r{data};
    BOOST_TEST(r.u8() == 0x01);
    BOOST_TEST(r.u16() == 0x0302);
    BOOST_TEST(r.be<std::uint16_t>() == 0x0405);
    BOOST_TEST(r.u32() == 0x09080706u);
    BOOST_TEST(r.ok());
    BOOST_TEST(r.remaining() == 1u);
    BOOST_TEST(!r.at_end());
    BOOST_TEST(r.u8() == 0x0A);
    BOOST_TEST(r.at_end());
}

BOOST_AUTO_TEST_CASE(u64_and_signed_and_float)
{
    Writer w;
    w.u64(0x0123456789ABCDEFull);
    w.i32(-2);
    w.f32(1.5f);
    Reader r{w.view()};
    BOOST_TEST(r.u64() == 0x0123456789ABCDEFull);
    BOOST_TEST(r.i32() == -2);
    BOOST_TEST(r.f32() == 1.5f);
    BOOST_TEST(r.at_end());
}

BOOST_AUTO_TEST_CASE(out_of_data_is_sticky)
{
    auto const data = bytes_of({0x01, 0x02, 0x03});
    Reader r{data};
    BOOST_TEST(r.u16() == 0x0201);
    BOOST_TEST(r.u32() == 0u); // needs 4, only 1 left
    BOOST_TEST(!r.ok());
    BOOST_CHECK(r.error() == ReadError::out_of_data);
    BOOST_TEST(r.position() == 2u); // nothing consumed by the failed read
    BOOST_TEST(r.u8() == 0u);       // the last byte is no longer readable
    BOOST_TEST(r.remaining() == 0u);
    BOOST_TEST(r.bytes(1).empty());
    BOOST_TEST(r.cstring(10).empty());
    BOOST_TEST(!r.at_end());
}

BOOST_AUTO_TEST_CASE(bytes_view_and_array)
{
    auto const data = bytes_of({0xAA, 0xBB, 0xCC, 0xDD});
    Reader r{data};
    auto const view = r.bytes(2);
    BOOST_TEST(view.size() == 2u);
    BOOST_TEST(view[1] == 0xBB);
    auto const arr = r.array<2>();
    BOOST_TEST(arr[0] == 0xCC);
    BOOST_TEST(arr[1] == 0xDD);
    BOOST_TEST(r.at_end());

    Reader short_reader{data};
    auto const too_much = short_reader.array<5>();
    BOOST_TEST(!short_reader.ok());
    BOOST_TEST(too_much[0] == 0); // zero-filled, never garbage
}

BOOST_AUTO_TEST_CASE(cstring_found_missing_and_too_long)
{
    auto const data = bytes_of({'a', 'b', 0, 'c', 'd', 'e', 0});
    Reader r{data};
    BOOST_TEST(r.cstring(5) == "ab");
    BOOST_TEST(r.cstring(3) == "cde");
    BOOST_TEST(r.at_end());

    Reader too_long{data};
    too_long.skip(3);
    BOOST_TEST(too_long.cstring(2).empty()); // "cde" exceeds 2
    BOOST_CHECK(too_long.error() == ReadError::too_long);

    auto const unterminated = bytes_of({'x', 'y'});
    Reader missing{unterminated};
    BOOST_TEST(missing.cstring(10).empty());
    BOOST_CHECK(missing.error() == ReadError::out_of_data);

    auto const empty_string = bytes_of({0});
    Reader empty{empty_string};
    BOOST_TEST(empty.cstring(0).empty());
    BOOST_TEST(empty.at_end());
}

BOOST_AUTO_TEST_CASE(prefixed_strings)
{
    Writer w;
    w.string_u8("PLAYER");
    w.string_u16("hello");
    Reader r{w.view()};
    BOOST_TEST(r.string_u8(16) == "PLAYER");
    BOOST_TEST(r.string_u16(64) == "hello");
    BOOST_TEST(r.at_end());

    Reader limited{w.view()};
    BOOST_TEST(limited.string_u8(5).empty()); // 6 > 5
    BOOST_CHECK(limited.error() == ReadError::too_long);

    auto const lying = bytes_of({10, 'a', 'b'}); // claims 10 bytes, has 2
    Reader liar{lying};
    BOOST_TEST(liar.string_u8(16).empty());
    BOOST_CHECK(liar.error() == ReadError::out_of_data);
}

BOOST_AUTO_TEST_CASE(skip_past_end_fails)
{
    auto const data = bytes_of({1, 2});
    Reader r{data};
    r.skip(3);
    BOOST_TEST(!r.ok());
    BOOST_TEST(r.position() == 0u);
}

BOOST_AUTO_TEST_CASE(empty_reader)
{
    Reader r;
    BOOST_TEST(r.at_end());
    BOOST_TEST(r.u8() == 0u);
    BOOST_TEST(!r.ok());
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(writer)

BOOST_AUTO_TEST_CASE(endianness)
{
    Writer w;
    w.u16(0x0102);
    w.be<std::uint32_t>(0x03040506u);
    auto const expected = bytes_of({0x02, 0x01, 0x03, 0x04, 0x05, 0x06});
    BOOST_TEST(std::vector<std::uint8_t>(w.view().begin(), w.view().end()) == expected,
               boost::test_tools::per_element());
}

// The exact bytes of every field (each integer and each string is appended in one piece): little-endian unless named
// otherwise, the characters as they are (bytes above 0x7F too).
BOOST_AUTO_TEST_CASE(exact_bytes_of_every_field)
{
    Writer w{4}; // less than what is written: the buffer grows
    w.u8(0x01);
    w.u16(0x0302);
    w.u32(0x07060504u);
    w.u64(0x0F0E0D0C0B0A0908ull);
    w.i32(-2);
    w.f32(1.5f); // 0x3FC00000
    w.be<std::uint16_t>(0x1011);
    w.be<std::uint64_t>(0x1213141516171819ull);
    w.cstring("ab");
    w.cstring("\xC3\xA9");
    w.string_u8("cd");
    w.string_u16("e");
    w.cstring("");
    w.string_u16("");
    BOOST_TEST(w.ok());
    auto const expected = bytes_of({
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F,
        0xFE, 0xFF, 0xFF, 0xFF,
        0x00, 0x00, 0xC0, 0x3F,
        0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19,
        'a', 'b', 0, 0xC3, 0xA9, 0,
        2, 'c', 'd', 1, 0, 'e',
        0, 0, 0,
    });
    BOOST_TEST(std::vector<std::uint8_t>(w.view().begin(), w.view().end()) == expected,
               boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(cstring_and_errors)
{
    Writer w;
    w.cstring("ok");
    BOOST_TEST(w.size() == 3u);
    w.cstring(std::string_view{"a\0b", 3});
    BOOST_TEST(!w.ok());
    BOOST_CHECK(w.error() == WriteError::invalid);
    w.u8(1); // ignored after an error
    BOOST_TEST(w.size() == 3u);

    Writer big;
    big.string_u8(std::string(256, 'x'));
    BOOST_CHECK(big.error() == WriteError::too_long);
}

BOOST_AUTO_TEST_CASE(patch_size_field)
{
    Writer w;
    w.u8(0x10);
    w.u16(0); // size, unknown yet
    w.cstring("body");
    w.patch_u16(1, static_cast<std::uint16_t>(w.size() - 3));
    Reader r{w.view()};
    BOOST_TEST(r.u8() == 0x10);
    BOOST_TEST(r.u16() == 5u);

    w.patch_u16(w.size() - 1, 1); // would write past the end
    BOOST_CHECK(w.error() == WriteError::out_of_range);
}

BOOST_AUTO_TEST_CASE(patch_u32_size_field)
{
    Writer w;
    w.u32(0);
    w.u16(7);
    w.patch_u32(0, 0xA1B2C3D4u);
    Reader r{w.view()};
    BOOST_TEST(r.u32() == 0xA1B2C3D4u);
    BOOST_TEST(r.u16() == 7u);

    w.patch_u32(3, 1); // only 3 bytes left from offset 3
    BOOST_CHECK(w.error() == WriteError::out_of_range);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(expected)

namespace
{
enum class Err
{
    bad
};

cm::expected<int, Err> parse(bool good)
{
    if (!good)
        return cm::unexpected(Err::bad);
    return 42;
}

cm::expected<void, Err> check(bool good)
{
    if (!good)
        return cm::unexpected(Err::bad);
    return {};
}
} // namespace

BOOST_AUTO_TEST_CASE(value_and_error)
{
    auto const good = parse(true);
    BOOST_TEST(good.has_value());
    BOOST_TEST(*good == 42);
    BOOST_TEST(good.value_or(0) == 42);

    auto const bad = parse(false);
    BOOST_TEST(!bad);
    BOOST_CHECK(bad.error() == Err::bad);
    BOOST_TEST(bad.value_or(7) == 7);
}

BOOST_AUTO_TEST_CASE(void_value)
{
    BOOST_TEST(check(true).has_value());
    BOOST_CHECK(check(false).error() == Err::bad);
}

BOOST_AUTO_TEST_CASE(same_value_and_error_type)
{
    cm::expected<int, int> const value = 1;
    cm::expected<int, int> const error = cm::unexpected(2);
    BOOST_TEST(*value == 1);
    BOOST_TEST(error.error() == 2);
}

BOOST_AUTO_TEST_CASE(move_only_value)
{
    struct MoveOnly
    {
        explicit MoveOnly(int v) : value(v) {}
        MoveOnly(MoveOnly&&) = default;
        MoveOnly& operator=(MoveOnly&&) = default;
        int value;
    };
    cm::expected<MoveOnly, Err> result{MoveOnly{3}};
    MoveOnly const taken = *std::move(result);
    BOOST_TEST(taken.value == 3);
}

BOOST_AUTO_TEST_SUITE_END()
