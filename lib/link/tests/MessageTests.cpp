// SPDX-License-Identifier: MIT
#include <boost/test/unit_test.hpp>

#include <cm/bytes/Writer.h>
#include <cm/link/Codec.h>
#include <cm/link/Frame.h>
#include <cm/link/Messages.h>
#include <cm/link/Registry.h>
#include <cm/link/Text.h>
#include <cm/link/Version.h>

#include <boost/core/demangle.hpp>
#include <boost/pfr.hpp>

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <type_traits>
#include <typeinfo>
#include <vector>

using namespace cm::link;

namespace
{

template <class T>
inline constexpr bool is_vector = false;
template <class T>
inline constexpr bool is_vector<std::vector<T>> = true;
template <class T>
inline constexpr bool is_std_array = false;
template <class T, std::size_t N>
inline constexpr bool is_std_array<std::array<T, N>> = true;
template <class T>
inline constexpr bool is_optional = false;
template <class T>
inline constexpr bool is_optional<std::optional<T>> = true;

// Sets every member of a payload, recursively, to a value that is not its default and is within every limit. Boost.PFR
// walks the struct's members, not fields(): a member that fields() forgets does not survive the round trip.
class Filler
{
public:
    template <class T>
    void fill(T& value)
    {
        if constexpr (std::is_same_v<T, std::string>)
            value = "s" + std::to_string(next());
        else if constexpr (std::is_same_v<T, bool>)
            value = true;
        else if constexpr (std::is_enum_v<T>)
            value = static_cast<T>(1); // every enum of the link has at least two values
        else if constexpr (std::is_floating_point_v<T>)
            value = static_cast<T>(next()) + T{0.5};
        else if constexpr (std::is_integral_v<T>)
            value = static_cast<T>(next() % 3 + 1); // 1 to 3: within every range (security 0-3, realm 1-255)
        else if constexpr (is_vector<T>)
        {
            value.resize(2);
            for (auto& element : value)
                fill(element);
        }
        else if constexpr (is_std_array<T>)
        {
            for (auto& element : value)
                fill(element);
        }
        else if constexpr (is_optional<T>)
            fill(value.emplace());
        else
            boost::pfr::for_each_field(value, [this](auto& field) { this->fill(field); });
    }

private:
    unsigned next() noexcept { return ++m_counter; }

    unsigned m_counter = 0;
};

template <class T>
T filled()
{
    T value{};
    Filler{}.fill(value);
    return value;
}

// A value of each payload with every field set, so that a field forgotten in fields() shows up.
template <class T>
T sample()
{
    return filled<T>();
}

template <class... T, class F>
void for_each_payload(TypeList<T...>, F&& f)
{
    (f(std::type_identity<T>{}), ...);
}

} // namespace

BOOST_AUTO_TEST_SUITE(messages)

BOOST_AUTO_TEST_CASE(every_payload_round_trips)
{
    for_each_payload(AllPayloads{}, []<class T>(std::type_identity<T>) {
        auto const original = sample<T>();
        auto const bytes = encode(original);
        BOOST_REQUIRE(bytes.has_value());
        auto const decoded = decode<T>(*bytes);
        BOOST_REQUIRE(decoded.has_value());
        BOOST_TEST((*decoded == original));
        auto const again = encode(*decoded);
        BOOST_REQUIRE(again.has_value());
        BOOST_TEST((*again == *bytes)); // canonical form
    });
}

BOOST_AUTO_TEST_CASE(every_member_is_encoded)
{
    for_each_payload(AllPayloads{}, []<class T>(std::type_identity<T>) {
        auto const original = filled<T>();
        if constexpr (boost::pfr::tuple_size_v<T> > 0)
            BOOST_TEST(!(original == T{})); // the filler reached the members
        auto const bytes = encode(original);
        BOOST_REQUIRE(bytes.has_value());
        auto const decoded = decode<T>(*bytes);
        BOOST_REQUIRE(decoded.has_value());
        BOOST_TEST_INFO(boost::core::demangle(typeid(T).name()));
        BOOST_TEST((*decoded == original));
    });
}

BOOST_AUTO_TEST_CASE(opcodes_are_unique_and_named)
{
    std::set<std::uint16_t> seen;
    for_each_payload(AllPayloads{}, [&seen]<class T>(std::type_identity<T>) {
        if constexpr (Request<T> || Notification<T>)
        {
            BOOST_TEST_INFO(boost::core::demangle(typeid(T).name()));
            BOOST_TEST(seen.insert(raw(T::opcode)).second);
            BOOST_TEST(to_string(T::opcode) != "unknown");
        }
    });
    BOOST_TEST(seen.size() == 4u + 4u + 5u + 9u + 4u); // control, realm, sessions, accounts, bans
    BOOST_TEST(registered_messages.size() == seen.size());
}

// The registry: sorted, unique, named from the types, each message with its class and priority.
BOOST_AUTO_TEST_CASE(the_registry_names_and_classifies_every_message)
{
    static_assert(std::ranges::is_sorted(registered_messages, {}, &MessageInfo::opcode));
    BOOST_TEST(to_string(Opcode::hello) == "Hello");
    BOOST_TEST(to_string(msg::BanList::opcode) == "BanList");
    BOOST_TEST(to_string(static_cast<Opcode>(0x0009)) == "unknown");
    BOOST_TEST(find_message(static_cast<Opcode>(0x0009)) == nullptr);
    BOOST_TEST(find_message(Opcode::hello)->request);
    BOOST_TEST(!find_message(msg::SessionKick::opcode)->request);
    static_assert(priority_of<msg::Heartbeat>() == Priority::p0);
    static_assert(priority_of<msg::SessionKick>() == Priority::p0);
    static_assert(priority_of<msg::SessionOpen>() == Priority::p1); // never behind a long list
    static_assert(priority_of<msg::AccountSearch>() == Priority::p2);
}

BOOST_AUTO_TEST_CASE(floats_are_finite)
{
    for (float const bad : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                            -std::numeric_limits<float>::infinity()})
    {
        msg::RealmLoad load;
        load.population = bad;
        BOOST_TEST((encode(load).error() == CodecError::invalid_value));
        cm::bytes::Writer w;
        w.f32(bad);
        w.u32(0);
        w.u32(0);
        w.u32(0);
        BOOST_TEST((decode<msg::RealmLoad>(w.view()).error() == CodecError::invalid_value));
    }
}

BOOST_AUTO_TEST_CASE(every_prefix_is_truncated_and_extra_bytes_are_refused)
{
    for_each_payload(AllPayloads{}, []<class T>(std::type_identity<T>) {
        auto const bytes = *encode(sample<T>());
        for (std::size_t size = 0; size < bytes.size(); ++size)
        {
            auto const decoded = decode<T>(std::span{bytes}.first(size));
            BOOST_REQUIRE(!decoded.has_value());
            BOOST_TEST((decoded.error() == CodecError::truncated));
        }
        auto longer = bytes;
        longer.push_back(0);
        auto const decoded = decode<T>(longer);
        BOOST_REQUIRE(!decoded.has_value());
        BOOST_TEST((decoded.error() == CodecError::trailing_bytes));
    });
}

BOOST_AUTO_TEST_CASE(strings_above_their_limit)
{
    msg::Hello hello{protocol_version, "cm_node", 1, "token", std::string(limits::name + 1, 'x')};
    auto const encoded = encode(hello);
    BOOST_REQUIRE(!encoded.has_value());
    BOOST_TEST((encoded.error() == CodecError::too_long));

    cm::bytes::Writer w;
    w.u16(protocol_version);
    w.string_u16("cm_node");
    w.u16(1);
    w.string_u16("token");
    w.string_u16(std::string(limits::name + 1, 'x'));
    auto const decoded = decode<msg::Hello>(w.view());
    BOOST_REQUIRE(!decoded.has_value());
    BOOST_TEST((decoded.error() == CodecError::too_long));
}

// Every string field is UTF-8 without NUL: the names, patterns and reasons end in C APIs of the cores.
BOOST_AUTO_TEST_CASE(strings_are_utf8_without_nul)
{
    using namespace std::string_literals;
    using namespace std::string_view_literals;
    for (auto const& good : {""s, "abc"s, "\xc3\xa9t\xc3\xa9"s, "\xe2\x82\xac"s, "\xf0\x9f\x98\x80"s, "\xed\x9f\xbf"s,
                             "\xf4\x8f\xbf\xbf"s, "line\nnext\ttab"s})
    {
        BOOST_TEST_INFO(good);
        BOOST_TEST(is_valid_text(good));
        auto const encoded = encode(msg::Greeting{1, good});
        BOOST_TEST(encoded.has_value());
    }
    for (auto const& bad : {"a\0b"s, "\0"s, "\xc3"s, "\xc3("s, "\x80"s, "\xc0\xaf"s, "\xe0\x80\xaf"s, "\xed\xa0\x80"s,
                            "\xf4\x90\x80\x80"s, "\xf5\x80\x80\x80"s, "\xff"s, "\xf0\x9f\x98"s})
    {
        BOOST_TEST_INFO(bad);
        BOOST_TEST(!is_valid_text(bad));
        auto const encoded = encode(msg::Greeting{1, bad});
        BOOST_REQUIRE(!encoded.has_value());
        BOOST_TEST((encoded.error() == CodecError::invalid_text));

        cm::bytes::Writer w;
        w.u16(1);
        w.string_u16(bad);
        auto const decoded = decode<msg::Greeting>(w.view());
        BOOST_REQUIRE(!decoded.has_value());
        BOOST_TEST((decoded.error() == CodecError::invalid_text));
    }
    // Free text is repaired, and cut on a character boundary.
    BOOST_TEST(sanitize_text("a\0b\xff" "c"sv, 64) == "a?b?c");
    BOOST_TEST(sanitize_text("\xc3\xa9\xc3\xa9", 3) == "\xc3\xa9");
    BOOST_TEST(sanitize_text("abcdef", 4) == "abcd");
    BOOST_TEST(is_valid_text(sanitize_text("\xe2\x82\xac\xe2\x82", 64)));
}

// Integers with a range: security 0-3, realm ids 1-255.
BOOST_AUTO_TEST_CASE(integers_out_of_their_range)
{
    msg::RealmInfo info;
    info.allowed_security = 4;
    BOOST_TEST((encode(info).error() == CodecError::invalid_value));
    std::array<std::uint8_t, 3> const raw_info{0, 0, 4};
    BOOST_TEST((decode<msg::RealmInfo>(raw_info).error() == CodecError::invalid_value));
    for (std::uint32_t const realm : {0u, 256u, 0xFFFFFFFFu})
    {
        msg::RealmRegister request;
        request.realm = realm;
        BOOST_TEST_INFO(realm);
        BOOST_TEST(!encode(request).has_value());
    }
    msg::AccountUpdate update;
    update.changes = 0x0080; // no such field
    BOOST_TEST(!encode(update).has_value());
}

namespace
{
struct Bounded
{
    std::uint8_t a = 1;   // 1 .. 12
    std::uint16_t b = 10; // 10 .. 1000
    std::uint32_t c = 5;  // 5 .. 70000
    std::uint64_t d = 2;  // 2 .. 2^40
    std::uint8_t e = 0;   // 0 .. 3 (the maximum alone)

    static void fields(auto& self, auto& io)
    {
        io.u8(self.a, 1, 12);
        io.u16(self.b, 10, 1000);
        io.u32(self.c, 5, 70000);
        io.u64(self.d, 2, std::uint64_t{1} << 40);
        io.u8(self.e, 3);
    }
    friend bool operator==(Bounded const&, Bounded const&) = default;
};
} // namespace

BOOST_AUTO_TEST_CASE(integers_with_both_bounds)
{
    Bounded const low{1, 10, 5, 2, 0};
    Bounded const high{12, 1000, 70000, std::uint64_t{1} << 40, 3};
    for (auto const& value : {low, high})
    {
        auto const bytes = encode(value);
        BOOST_REQUIRE(bytes.has_value());
        BOOST_TEST(bytes->size() == 1U + 2U + 4U + 8U + 1U);
        BOOST_TEST(encoded_size(value) == bytes->size());
        auto const back = decode<Bounded>(*bytes);
        BOOST_REQUIRE(back.has_value());
        BOOST_TEST((*back == value));
    }
    // Each field out of its range, one at a time, below then above.
    auto const spoiled = [&](auto&& spoil) {
        Bounded value = low;
        spoil(value);
        auto const encoded = encode(value);
        BOOST_TEST((!encoded.has_value() && encoded.error() == CodecError::invalid_value));
        // The same bytes written raw: the decoder refuses them too.
        cm::bytes::Writer w;
        w.u8(value.a);
        w.u16(value.b);
        w.u32(value.c);
        w.u64(value.d);
        w.u8(value.e);
        auto const decoded = decode<Bounded>(w.view());
        BOOST_TEST((!decoded.has_value() && decoded.error() == CodecError::invalid_value));
    };
    spoiled([](Bounded& v) { v.a = 0; });
    spoiled([](Bounded& v) { v.a = 13; });
    spoiled([](Bounded& v) { v.b = 9; });
    spoiled([](Bounded& v) { v.b = 1001; });
    spoiled([](Bounded& v) { v.c = 4; });
    spoiled([](Bounded& v) { v.c = 70001; });
    spoiled([](Bounded& v) { v.d = 1; });
    spoiled([](Bounded& v) { v.d = (std::uint64_t{1} << 40) + 1; });
    spoiled([](Bounded& v) { v.e = 4; });
    // The first byte out of range, and the payload cut right after it: invalid_value, not truncated.
    std::array<std::uint8_t, 1> const zero{0};
    auto const cut = decode<Bounded>(zero);
    BOOST_TEST((!cut.has_value() && cut.error() == CodecError::invalid_value));
}

// A list cut to a budget (fit_list): items go from the end until the message fits, as many as fit.
BOOST_AUTO_TEST_CASE(lists_fit_in_a_budget)
{
    constexpr std::size_t budget = 64 * 1024;
    msg::AccountList list;
    msg::AccountView account;
    account.email = std::string(limits::email, 'e');
    list.accounts.assign(4'000, account);
    BOOST_TEST(encoded_size(list) > budget);
    BOOST_TEST(fit_list(list, list.accounts, budget));
    auto const encoded = encode(list);
    BOOST_REQUIRE(encoded.has_value());
    BOOST_TEST(encoded->size() <= budget);
    BOOST_TEST(encoded->size() + encoded_size(account) > budget); // as many as fit
    msg::AccountList few;
    few.accounts.assign(3, account);
    BOOST_TEST(!fit_list(few, few.accounts, budget));
    BOOST_TEST(few.accounts.size() == 3u);
}

namespace
{

// The wide field types: i64, blob32, list32.
struct Wide
{
    std::int64_t value = 0;
    std::vector<std::uint8_t> block;
    std::vector<std::uint32_t> ids;

    static void fields(auto& self, auto& io)
    {
        io.i64(self.value);
        io.blob32(self.block, 100'000);
        io.list32(self.ids, 70'000);
    }
    bool operator==(const Wide&) const = default;
};

} // namespace

BOOST_AUTO_TEST_CASE(wide_fields)
{
    Wide wide;
    wide.value = -0x0102030405060708ll;
    wide.block.assign(70'000, 0xAB); // above a u16 length
    wide.ids.assign(66'000, 7);       // above a u16 count
    auto const bytes = encode(wide);
    BOOST_REQUIRE(bytes.has_value());
    BOOST_TEST(bytes->size() == 8 + 4 + 70'000 + 4 + 66'000 * 4);
    BOOST_TEST(encoded_size(wide) == bytes->size());
    auto const back = decode<Wide>(*bytes);
    BOOST_REQUIRE(back.has_value());
    BOOST_TEST((*back == wide));
    BOOST_TEST((*bytes)[0] == 0xF8); // little-endian two's complement

    auto too_long = wide;
    too_long.block.assign(100'001, 0);
    BOOST_TEST((encode(too_long).error() == CodecError::too_long));
    too_long = wide;
    too_long.ids.assign(70'001, 0);
    BOOST_TEST((encode(too_long).error() == CodecError::too_long));

    // A length above the bound is refused before reading the bytes; a length beyond the payload is truncated.
    cm::bytes::Writer w;
    w.u64(0);
    w.u32(100'001);
    BOOST_TEST((decode<Wide>(w.view()).error() == CodecError::too_long));
    cm::bytes::Writer short_block;
    short_block.u64(0);
    short_block.u32(10);
    short_block.u8(1);
    BOOST_TEST((decode<Wide>(short_block.view()).error() == CodecError::truncated));
    cm::bytes::Writer many;
    many.u64(0);
    many.u32(0);
    many.u32(70'001);
    BOOST_TEST((decode<Wide>(many.view()).error() == CodecError::too_long));
}

BOOST_AUTO_TEST_CASE(lists_above_their_limit)
{
    msg::RealmWelcome welcome;
    welcome.deleted_accounts.assign(limits::rows + 1, 1);
    BOOST_TEST(!encode(welcome).has_value());

    cm::bytes::Writer w;
    w.string_u16("");
    w.u16(static_cast<std::uint16_t>(limits::rows + 1)); // count only: refused before reading the elements
    BOOST_TEST((decode<msg::RealmWelcome>(w.view()).error() == CodecError::too_long));
}

BOOST_AUTO_TEST_CASE(invalid_values)
{
    {
        cm::bytes::Writer w;
        w.u8(5); // GoodbyeReason has 0..4
        w.string_u16("");
        auto const decoded = decode<msg::Goodbye>(w.view());
        BOOST_REQUIRE(!decoded.has_value());
        BOOST_TEST((decoded.error() == CodecError::invalid_value));
    }
    {
        cm::bytes::Writer w;
        w.u8(2); // a bool is 0 or 1
        auto const decoded = decode<msg::PasswordChecked>(w.view());
        BOOST_REQUIRE(!decoded.has_value());
        BOOST_TEST((decoded.error() == CodecError::invalid_value));
    }
    {
        msg::Goodbye goodbye{static_cast<GoodbyeReason>(9), ""};
        auto const encoded = encode(goodbye);
        BOOST_REQUIRE(!encoded.has_value());
        BOOST_TEST((encoded.error() == CodecError::invalid_value));
    }
}

// Closed like every enumeration: a code above the last is an error.
BOOST_AUTO_TEST_CASE(error_codes_are_closed)
{
    for (std::uint16_t const code : {std::uint16_t{0x000A}, std::uint16_t{0x0100}, std::uint16_t{0x7777}})
    {
        cm::bytes::Writer w;
        w.u16(code);
        w.string_u16("from elsewhere");
        w.u32(0);
        auto const decoded = decode<msg::Error>(w.view());
        BOOST_REQUIRE(!decoded.has_value());
        BOOST_TEST((decoded.error() == CodecError::invalid_value));
    }
    BOOST_TEST(!encode(msg::Error{Errc::timeout, "local"}).has_value()); // local codes never travel...
    BOOST_TEST((wire_code(Errc::timeout) == Errc::internal));          // ... they are sent as `internal`
    BOOST_TEST((wire_code(Errc::refused) == Errc::refused));
}

BOOST_AUTO_TEST_CASE(frame_then_payload)
{
    auto const status = sample<msg::RealmState>();
    auto const bytes = make_frame(raw(msg::RealmState::opcode), 0, 0, status);
    BOOST_REQUIRE(bytes.has_value());
    FrameDecoder decoder;
    decoder.feed(*bytes);
    auto frame = decoder.next();
    BOOST_REQUIRE(frame.has_value() && frame->has_value());
    BOOST_TEST((*frame)->opcode == raw(msg::RealmState::opcode));
    auto const decoded = decode<msg::RealmState>((*frame)->payload);
    BOOST_REQUIRE(decoded.has_value());
    BOOST_TEST((*decoded == status));
}

BOOST_AUTO_TEST_CASE(message_kinds)
{
    static_assert(Request<msg::Hello> && Request<msg::RealmRegister> && Request<msg::SessionOpen>);
    static_assert(Notification<msg::Heartbeat> && Notification<msg::SessionKick>);
    static_assert(!Request<msg::Welcome> && !Notification<msg::Welcome>); // a reply
    static_assert(!Message<msg::Greeting> && !Message<msg::BanEntry>);    // records
    static_assert(!Classified<Wide>);
    BOOST_TEST(is_wire_code(Errc::refused));
}

BOOST_AUTO_TEST_SUITE_END()
