// SPDX-License-Identifier: MIT
// Frames of the link: u32 size | u16 opcode | u16 flags | u32 request_id | payload, little-endian.
//
// `size` counts the payload only; a frame carries at most 64 KiB of payload (max_chunk_payload). request_id is 0 for a
// notification; a request carries a non-zero id, which its reply echoes with the reply flag (plus the error flag when
// the payload is a msg::Error). Opcode 0 is reserved. Two bits of the flags give the message's priority (P0 to P3,
// fixed by its class: Message.h), and the `more` bit says that the frame is a chunk of a larger message.
//
// Chunking (protocol 3). A message whose payload exceeds 64 KiB travels as consecutive chunks of the same opcode,
// request_id and priority: every chunk but the last carries `more` and exactly 64 KiB; the last one carries 1 to
// 64 KiB. A message of 64 KiB or less is never chunked. So the frames of a message are canonical: a message has one
// encoding (encode_message), and MessageAssembler refuses any other. Within one priority, the chunks of a message are
// contiguous; a sender interleaves only messages of different priorities, at chunk boundaries. A receiver thus holds
// at most one partial message per priority (MessageAssembler), bounded by the largest message it accepts (16 MiB by
// default, max_message_size).
//
// The decoder is incremental: feed it whatever the socket delivered, in any slicing, then take the complete frames
// out. It rejects a bad header as soon as the 12 header bytes are in, without waiting for the payload, and its error
// is sticky: after one, the byte stream cannot be trusted any more. The assembler's errors are sticky too.
#pragma once

#include <cm/bytes/Expected.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace cm::link
{

inline constexpr std::size_t frame_header_size = 12;
// The payload of one frame (one chunk).
inline constexpr std::size_t max_chunk_payload = 64 * 1024;
// One frame on the wire, header included.
inline constexpr std::size_t max_frame_size = frame_header_size + max_chunk_payload;
// The payload of one message, once its chunks are reassembled.
inline constexpr std::size_t max_message_size = 16 * 1024 * 1024;
// The largest payload a message may have: what encode() accepts and what a receiver reassembles by default.
inline constexpr std::size_t max_payload_size = max_message_size;

// The send priority of a message: P0 first. Fixed per message type by its class (Message.h).
enum class Priority : std::uint8_t
{
    p0, // control, commands and their acks
    p1, // durable writes and their acks
    p2, // reads, resyncs, state, streams
    p3, // volume: character loads, snapshots, addon messages
};

inline constexpr std::size_t priority_count = 4;

[[nodiscard]] constexpr std::size_t index(Priority priority) noexcept
{
    return static_cast<std::size_t>(priority);
}

namespace frame_flags
{
inline constexpr std::uint16_t reply = 0x0001;    // answers the request with the same request_id
inline constexpr std::uint16_t error = 0x0002;    // with reply only: the payload is a msg::Error
inline constexpr std::uint16_t priority = 0x000C; // 2 bits: the priority, 0 = P0 ... 3 = P3
inline constexpr std::uint16_t more = 0x0010;     // a chunk, and more chunks of the same message follow
inline constexpr std::uint16_t all = reply | error | priority | more;
inline constexpr unsigned priority_shift = 2;
} // namespace frame_flags

[[nodiscard]] constexpr std::uint16_t priority_flags(Priority priority) noexcept
{
    return static_cast<std::uint16_t>(static_cast<unsigned>(priority) << frame_flags::priority_shift);
}

[[nodiscard]] constexpr Priority priority_of_flags(std::uint16_t flags) noexcept
{
    return static_cast<Priority>((flags & frame_flags::priority) >> frame_flags::priority_shift);
}

enum class FrameError : std::uint8_t
{
    too_large,      // payload size above the limit
    bad_opcode,     // opcode 0
    bad_flags,      // unknown flag bits, or error without reply
    bad_request_id, // a reply to request 0
    bad_chunk,      // a chunk that does not continue its message, a short middle chunk, an empty last chunk
    chunked,        // a chunk where none is accepted (before the handshake is over)
};

[[nodiscard]] std::string_view to_string(FrameError error) noexcept;

struct FrameHeader
{
    std::uint32_t size = 0;
    std::uint16_t opcode = 0;
    std::uint16_t flags = 0;
    std::uint32_t request_id = 0;
};

// A frame, or a whole message once reassembled (its flags then never carry `more`).
struct Frame
{
    std::uint16_t opcode = 0;
    std::uint16_t flags = 0;
    std::uint32_t request_id = 0;
    std::vector<std::uint8_t> payload;

    [[nodiscard]] bool is_reply() const noexcept { return (flags & frame_flags::reply) != 0; }
    [[nodiscard]] bool is_error() const noexcept { return (flags & frame_flags::error) != 0; }
    [[nodiscard]] bool is_request() const noexcept { return !is_reply() && request_id != 0; }
    [[nodiscard]] bool is_notification() const noexcept { return !is_reply() && request_id == 0; }
    [[nodiscard]] bool more() const noexcept { return (flags & frame_flags::more) != 0; }
    [[nodiscard]] Priority priority() const noexcept { return priority_of_flags(flags); }
};

// Reads and checks a header. `max_payload` lets a side be stricter than the protocol (before authentication).
[[nodiscard]] cm::expected<FrameHeader, FrameError> parse_frame_header(
    std::span<const std::uint8_t, frame_header_size> bytes, std::size_t max_payload = max_chunk_payload) noexcept;

// Checks the fields of a header (everything but the size).
[[nodiscard]] cm::expected<void, FrameError> check_frame_fields(std::uint16_t opcode, std::uint16_t flags,
                                                                std::uint32_t request_id) noexcept;

// One frame, header then payload (at most max_chunk_payload).
[[nodiscard]] cm::expected<std::vector<std::uint8_t>, FrameError> encode_frame(
    std::uint16_t opcode, std::uint16_t flags, std::uint32_t request_id, std::span<const std::uint8_t> payload);

// The size of the next chunk of a message of `total` payload bytes whose first `offset` bytes are already framed.
[[nodiscard]] constexpr std::size_t next_chunk_size(std::size_t total, std::size_t offset) noexcept
{
    auto const left = total - offset;
    return left < max_chunk_payload ? left : max_chunk_payload;
}

// Appends to `out` the frame of the chunk of `payload` that starts at `offset`, with `more` when another follows, and
// returns the payload bytes it carries. `flags` must not carry `more` (it is added here). The fields are not checked:
// encode_message does that once for the whole message.
std::size_t append_chunk(std::vector<std::uint8_t>& out, std::uint16_t opcode, std::uint16_t flags,
                         std::uint32_t request_id, std::span<const std::uint8_t> payload, std::size_t offset);

// A whole message as it goes on the wire: one frame, or its chunks (see above). `flags` must not carry `more`.
[[nodiscard]] cm::expected<std::vector<std::uint8_t>, FrameError> encode_message(
    std::uint16_t opcode, std::uint16_t flags, std::uint32_t request_id, std::span<const std::uint8_t> payload,
    std::size_t max_message = max_message_size);

class FrameDecoder
{
public:
    explicit FrameDecoder(std::size_t max_payload = max_chunk_payload) noexcept { set_max_payload(max_payload); }

    // Applies to the frames not yet started. Capped at max_chunk_payload.
    void set_max_payload(std::size_t max_payload) noexcept
    {
        m_max_payload = max_payload < max_chunk_payload ? max_payload : max_chunk_payload;
    }

    // Appends received bytes (ignored once the decoder failed).
    void feed(std::span<const std::uint8_t> data);

    // The next complete frame, nothing when more bytes are needed, or the error.
    [[nodiscard]] cm::expected<std::optional<Frame>, FrameError> next();

    [[nodiscard]] std::size_t buffered() const noexcept { return m_buffer.size() - m_start; }
    [[nodiscard]] bool failed() const noexcept { return m_error.has_value(); }

private:
    void compact();

    std::vector<std::uint8_t> m_buffer;
    std::size_t m_start = 0;
    std::size_t m_max_payload = max_chunk_payload;
    std::optional<FrameError> m_error;
};

// Turns frames into messages: one partial message per priority, bounded by `max_message` bytes of payload.
class MessageAssembler
{
public:
    explicit MessageAssembler(std::size_t max_message = max_message_size) noexcept : m_max_message(max_message) {}

    void set_max_message(std::size_t max_message) noexcept { m_max_message = max_message; }

    // A complete message (its flags without `more`), nothing while chunks of it are still to come, or the error.
    [[nodiscard]] cm::expected<std::optional<Frame>, FrameError> push(Frame frame);

    // Payload bytes held in partial messages.
    [[nodiscard]] std::size_t buffered() const noexcept;
    [[nodiscard]] bool failed() const noexcept { return m_error.has_value(); }

private:
    cm::unexpected<FrameError> fail(FrameError error);

    std::array<std::optional<Frame>, priority_count> m_partial;
    std::size_t m_max_message = max_message_size;
    std::optional<FrameError> m_error;
};

} // namespace cm::link
