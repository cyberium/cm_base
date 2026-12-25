// SPDX-License-Identifier: MIT
#include <boost/test/unit_test.hpp>

#include <cm/link/Frame.h>

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <span>
#include <vector>

using namespace cm::link;

namespace
{

// Every frame of `bytes`, decoded.
std::vector<Frame> frames_of(std::span<const std::uint8_t> bytes)
{
    FrameDecoder decoder;
    decoder.feed(bytes);
    std::vector<Frame> all;
    for (;;)
    {
        auto next = decoder.next();
        BOOST_REQUIRE(next.has_value());
        if (!next->has_value())
            return all;
        all.push_back(std::move(**next));
    }
}

std::vector<std::uint8_t> pattern(std::size_t size)
{
    std::vector<std::uint8_t> out(size);
    for (std::size_t i = 0; i < size; ++i)
        out[i] = static_cast<std::uint8_t>(i * 7 + i / 251);
    return out;
}

Frame chunk_of(std::uint16_t opcode, std::uint16_t flags, std::size_t size)
{
    return Frame{opcode, flags, 0, std::vector<std::uint8_t>(size, 1)};
}

std::vector<std::uint8_t> frame_of(std::uint16_t opcode, std::uint16_t flags, std::uint32_t request_id,
                                   std::vector<std::uint8_t> const& payload)
{
    auto frame = encode_frame(opcode, flags, request_id, payload);
    BOOST_REQUIRE(frame.has_value());
    return *frame;
}

// A raw header, without any check: to build invalid frames.
std::vector<std::uint8_t> raw_header(std::uint32_t size, std::uint16_t opcode, std::uint16_t flags,
                                     std::uint32_t request_id)
{
    std::vector<std::uint8_t> out;
    auto put = [&](std::uint64_t value, int bytes) {
        for (int i = 0; i < bytes; ++i)
            out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    };
    put(size, 4);
    put(opcode, 2);
    put(flags, 2);
    put(request_id, 4);
    return out;
}

} // namespace

BOOST_AUTO_TEST_SUITE(frames)

BOOST_AUTO_TEST_CASE(header_layout_is_little_endian)
{
    auto const frame = frame_of(0x0102, frame_flags::reply, 0x0A0B0C0D, {0xEE, 0xFF});
    std::vector<std::uint8_t> const expected{0x02, 0x00, 0x00, 0x00, 0x02, 0x01, 0x01, 0x00,
                                             0x0D, 0x0C, 0x0B, 0x0A, 0xEE, 0xFF};
    BOOST_TEST(frame == expected, boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(one_byte_at_a_time)
{
    auto const bytes = frame_of(7, 0, 42, {1, 2, 3, 4, 5});
    FrameDecoder decoder;
    for (std::size_t i = 0; i < bytes.size(); ++i)
    {
        decoder.feed(std::span{bytes}.subspan(i, 1));
        auto next = decoder.next();
        BOOST_REQUIRE(next.has_value());
        if (i + 1 < bytes.size())
        {
            BOOST_TEST(!next->has_value());
            continue;
        }
        BOOST_REQUIRE(next->has_value());
        auto const& frame = **next;
        BOOST_TEST(frame.opcode == 7);
        BOOST_TEST(frame.request_id == 42u);
        BOOST_TEST(frame.is_request());
        BOOST_TEST((frame.payload == std::vector<std::uint8_t>{1, 2, 3, 4, 5}));
    }
    BOOST_TEST(decoder.buffered() == 0u);
}

BOOST_AUTO_TEST_CASE(several_frames_in_one_chunk_and_a_split_one)
{
    auto a = frame_of(1, 0, 0, {});
    auto const b = frame_of(2, frame_flags::reply | frame_flags::error, 9, {0xAA});
    auto const c = frame_of(3, 0, 0, std::vector<std::uint8_t>(300, 0x55));
    std::vector<std::uint8_t> stream;
    stream.insert(stream.end(), a.begin(), a.end());
    stream.insert(stream.end(), b.begin(), b.end());
    stream.insert(stream.end(), c.begin(), c.begin() + 100);

    FrameDecoder decoder;
    decoder.feed(stream);
    auto first = decoder.next();
    BOOST_REQUIRE(first.has_value() && first->has_value());
    BOOST_TEST((*first)->opcode == 1);
    BOOST_TEST((*first)->is_notification());
    BOOST_TEST((*first)->payload.empty());
    auto second = decoder.next();
    BOOST_REQUIRE(second.has_value() && second->has_value());
    BOOST_TEST((*second)->is_reply());
    BOOST_TEST((*second)->is_error());
    auto third = decoder.next();
    BOOST_REQUIRE(third.has_value());
    BOOST_TEST(!third->has_value());

    decoder.feed(std::span{c}.subspan(100));
    third = decoder.next();
    BOOST_REQUIRE(third.has_value() && third->has_value());
    BOOST_TEST((*third)->payload.size() == 300u);
    auto none = decoder.next();
    BOOST_REQUIRE(none.has_value());
    BOOST_TEST(!none->has_value());
}

BOOST_AUTO_TEST_CASE(too_large_is_refused_from_the_header_alone)
{
    FrameDecoder decoder;
    decoder.feed(raw_header(static_cast<std::uint32_t>(max_chunk_payload + 1), 1, 0, 0));
    auto next = decoder.next();
    BOOST_REQUIRE(!next.has_value());
    BOOST_TEST((next.error() == FrameError::too_large));

    // The largest allowed frame is accepted.
    FrameDecoder big;
    auto const payload = std::vector<std::uint8_t>(max_chunk_payload, 1);
    big.feed(frame_of(1, 0, 0, payload));
    auto frame = big.next();
    BOOST_REQUIRE(frame.has_value() && frame->has_value());
    BOOST_TEST((*frame)->payload.size() == max_chunk_payload);
}

BOOST_AUTO_TEST_CASE(stricter_limit_before_authentication)
{
    FrameDecoder decoder{4096};
    decoder.feed(raw_header(4097, 1, 0, 0));
    auto next = decoder.next();
    BOOST_REQUIRE(!next.has_value());
    BOOST_TEST((next.error() == FrameError::too_large));
}

BOOST_AUTO_TEST_CASE(bad_headers)
{
    struct Case
    {
        std::uint16_t opcode;
        std::uint16_t flags;
        std::uint32_t request_id;
        FrameError error;
    };
    Case const cases[] = {
        {0, 0, 0, FrameError::bad_opcode},
        {1, 0x0020, 0, FrameError::bad_flags},             // unknown bit
        {1, 0x8000, 0, FrameError::bad_flags},             // unknown bit
        {1, frame_flags::error, 5, FrameError::bad_flags}, // error without reply
        {1, frame_flags::reply, 0, FrameError::bad_request_id},
    };
    for (auto const& c : cases)
    {
        FrameDecoder decoder;
        decoder.feed(raw_header(0, c.opcode, c.flags, c.request_id));
        auto next = decoder.next();
        BOOST_REQUIRE(!next.has_value());
        BOOST_TEST((next.error() == c.error));
        BOOST_TEST(!encode_frame(c.opcode, c.flags, c.request_id, {}).has_value());
    }
}

BOOST_AUTO_TEST_CASE(errors_are_sticky)
{
    FrameDecoder decoder;
    decoder.feed(std::vector<std::uint8_t>(12, 0xFF)); // garbage
    BOOST_TEST(!decoder.next().has_value());
    BOOST_TEST(decoder.failed());
    decoder.feed(frame_of(1, 0, 0, {})); // a valid frame afterwards changes nothing
    BOOST_TEST(!decoder.next().has_value());
    BOOST_TEST(decoder.buffered() == 0u);
}

BOOST_AUTO_TEST_CASE(encode_refuses_an_oversized_payload)
{
    auto const payload = std::vector<std::uint8_t>(max_chunk_payload + 1, 0);
    auto const frame = encode_frame(1, 0, 0, payload);
    BOOST_REQUIRE(!frame.has_value());
    BOOST_TEST((frame.error() == FrameError::too_large));
}

BOOST_AUTO_TEST_CASE(priority_and_more_bits)
{
    auto const bytes = frame_of(9, frame_flags::more | priority_flags(Priority::p3), 0, {1});
    auto const frames = frames_of(bytes);
    BOOST_REQUIRE(frames.size() == 1u);
    BOOST_TEST((frames[0].priority() == Priority::p3));
    BOOST_TEST(frames[0].more());
    BOOST_TEST(bytes[6] == 0x1C); // flags: more (0x10) | P3 (0x0C)
    static_assert(priority_of_flags(priority_flags(Priority::p2)) == Priority::p2);
    static_assert(frame_flags::all == 0x001F);
}

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(chunks)

// Canonical chunking: full chunks with `more`, then a last one of 1 to 64 KiB; 64 KiB or less is one frame.
BOOST_AUTO_TEST_CASE(a_message_is_cut_in_full_chunks)
{
    struct Case
    {
        std::size_t size;
        std::size_t frames;
        std::size_t last;
    };
    for (auto const c : {Case{0, 1, 0}, Case{1, 1, 1}, Case{max_chunk_payload, 1, max_chunk_payload},
                         Case{max_chunk_payload + 1, 2, 1}, Case{2 * max_chunk_payload, 2, max_chunk_payload},
                         Case{200'000, 4, 200'000 - 3 * max_chunk_payload}})
    {
        auto const payload = pattern(c.size);
        auto const bytes = encode_message(7, priority_flags(Priority::p3), 0, payload);
        BOOST_REQUIRE(bytes.has_value());
        BOOST_TEST(bytes->size() == c.size + c.frames * frame_header_size);
        auto const frames = frames_of(*bytes);
        BOOST_REQUIRE(frames.size() == c.frames);
        for (std::size_t i = 0; i + 1 < frames.size(); ++i)
        {
            BOOST_TEST(frames[i].more());
            BOOST_TEST(frames[i].payload.size() == max_chunk_payload);
        }
        BOOST_TEST(!frames.back().more());
        BOOST_TEST(frames.back().payload.size() == c.last);

        MessageAssembler assembler;
        std::optional<Frame> whole;
        for (auto const& frame : frames)
        {
            auto next = assembler.push(frame);
            BOOST_REQUIRE(next.has_value());
            BOOST_TEST(next->has_value() == (&frame == &frames.back()));
            if (next->has_value())
                whole = std::move(**next);
        }
        BOOST_REQUIRE(whole.has_value());
        BOOST_TEST(whole->payload == payload, boost::test_tools::per_element());
        BOOST_TEST(!whole->more());
        BOOST_TEST((whole->priority() == Priority::p3));
        BOOST_TEST(assembler.buffered() == 0u);
    }
}

BOOST_AUTO_TEST_CASE(encode_message_checks_its_input)
{
    BOOST_TEST((encode_message(1, frame_flags::more, 0, {}).error() == FrameError::bad_flags));
    BOOST_TEST((encode_message(0, 0, 0, {}).error() == FrameError::bad_opcode));
    BOOST_TEST((encode_message(1, 0, 0, pattern(1000), 999).error() == FrameError::too_large));
    BOOST_TEST(encode_message(1, 0, 0, pattern(1000), 1000).has_value());
}

// A 2 MB character, in any slicing of the bytes, comes back whole.
BOOST_AUTO_TEST_CASE(a_two_megabyte_message)
{
    auto const payload = pattern(2'000'000);
    auto const bytes = encode_message(0x1003, frame_flags::reply | priority_flags(Priority::p3), 77, payload);
    BOOST_REQUIRE(bytes.has_value());
    FrameDecoder decoder;
    MessageAssembler assembler;
    std::optional<Frame> whole;
    for (std::size_t at = 0; at < bytes->size(); at += 9'973)
    {
        decoder.feed(std::span{*bytes}.subspan(at, std::min<std::size_t>(9'973, bytes->size() - at)));
        for (;;)
        {
            auto next = decoder.next();
            BOOST_REQUIRE(next.has_value());
            if (!next->has_value())
                break;
            auto message = assembler.push(std::move(**next));
            BOOST_REQUIRE(message.has_value());
            if (message->has_value())
                whole = std::move(**message);
        }
    }
    BOOST_REQUIRE(whole.has_value());
    BOOST_TEST(whole->is_reply());
    BOOST_TEST(whole->request_id == 77u);
    BOOST_TEST((whole->payload == payload));
}

// Priorities interleave at chunk boundaries: one partial message per priority.
BOOST_AUTO_TEST_CASE(priorities_interleave_between_chunks)
{
    auto const big = pattern(3 * max_chunk_payload);
    auto const p3 = frames_of(*encode_message(3, priority_flags(Priority::p3), 0, big));
    auto const p1 = frames_of(*encode_message(1, priority_flags(Priority::p1), 0, pattern(2 * max_chunk_payload)));
    auto const p0 = frames_of(*encode_message(9, priority_flags(Priority::p0), 0, pattern(10)));
    BOOST_REQUIRE(p3.size() == 3u);
    BOOST_REQUIRE(p1.size() == 2u);
    std::vector<Frame> const wire{p3[0], p1[0], p0[0], p3[1], p1[1], p3[2]};
    MessageAssembler assembler;
    std::vector<std::uint16_t> order;
    for (auto const& frame : wire)
    {
        auto next = assembler.push(frame);
        BOOST_REQUIRE(next.has_value());
        if (next->has_value())
            order.push_back((*next)->opcode);
        if (&frame == &wire[2])
            BOOST_TEST(assembler.buffered() == 2 * max_chunk_payload); // a chunk of P3 and one of P1 wait
    }
    BOOST_TEST(order == (std::vector<std::uint16_t>{9, 1, 3}), boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(bad_chunks_are_refused)
{
    auto const p2 = priority_flags(Priority::p2);
    auto const more = static_cast<std::uint16_t>(p2 | frame_flags::more);
    struct Case
    {
        std::vector<Frame> frames;
        FrameError error;
    };
    std::vector<Case> const cases{
        {{chunk_of(1, more, 100)}, FrameError::bad_chunk},                                 // a short first chunk
        {{chunk_of(1, more, max_chunk_payload), chunk_of(2, p2, 1)}, FrameError::bad_chunk}, // another opcode
        {{chunk_of(1, more, max_chunk_payload), chunk_of(1, static_cast<std::uint16_t>(p2 | frame_flags::reply), 1)},
         FrameError::bad_chunk}, // other flags
        {{chunk_of(1, more, max_chunk_payload), chunk_of(1, more, 10)}, FrameError::bad_chunk}, // a short middle one
        {{chunk_of(1, more, max_chunk_payload), chunk_of(1, p2, 0)}, FrameError::bad_chunk},   // an empty last one
    };
    for (auto const& c : cases)
    {
        MessageAssembler assembler;
        cm::expected<std::optional<Frame>, FrameError> last = std::optional<Frame>{};
        for (auto const& frame : c.frames)
            last = assembler.push(frame);
        BOOST_REQUIRE(!last.has_value());
        BOOST_TEST((last.error() == c.error));
        BOOST_TEST(assembler.failed());
        BOOST_TEST(assembler.buffered() == 0u);
        BOOST_TEST(!assembler.push(chunk_of(1, p2, 1)).has_value()); // sticky
    }
    // A continuation with another request id.
    MessageAssembler assembler;
    BOOST_TEST(assembler.push(Frame{1, more, 5, std::vector<std::uint8_t>(max_chunk_payload)}).has_value());
    BOOST_TEST(!assembler.push(Frame{1, p2, 6, std::vector<std::uint8_t>(1)}).has_value());
}

BOOST_AUTO_TEST_CASE(the_reassembled_size_is_bounded)
{
    auto const p2 = priority_flags(Priority::p2);
    auto const more = static_cast<std::uint16_t>(p2 | frame_flags::more);
    MessageAssembler assembler{2 * max_chunk_payload};
    BOOST_TEST(assembler.push(chunk_of(1, more, max_chunk_payload)).has_value());
    BOOST_TEST(assembler.push(chunk_of(1, more, max_chunk_payload)).has_value());
    auto const over = assembler.push(chunk_of(1, p2, 1));
    BOOST_REQUIRE(!over.has_value());
    BOOST_TEST((over.error() == FrameError::too_large));

    MessageAssembler small{1000};
    BOOST_TEST((small.push(chunk_of(1, p2, 1001)).error() == FrameError::too_large));
    MessageAssembler tiny{1000};
    BOOST_TEST((tiny.push(chunk_of(1, more, max_chunk_payload)).error() == FrameError::too_large));
}

BOOST_AUTO_TEST_SUITE_END()
