// SPDX-License-Identifier: MIT
#include <cm/link/Frame.h>

#include <cm/bytes/Reader.h>
#include <cm/bytes/Writer.h>

namespace cm::link
{

cm::expected<void, FrameError> check_frame_fields(std::uint16_t opcode, std::uint16_t flags,
                                                  std::uint32_t request_id) noexcept
{
    if (opcode == 0)
        return cm::unexpected(FrameError::bad_opcode);
    if ((flags & ~frame_flags::all) != 0)
        return cm::unexpected(FrameError::bad_flags);
    bool const reply = (flags & frame_flags::reply) != 0;
    if ((flags & frame_flags::error) != 0 && !reply)
        return cm::unexpected(FrameError::bad_flags);
    if (reply && request_id == 0)
        return cm::unexpected(FrameError::bad_request_id);
    return {};
}

cm::expected<FrameHeader, FrameError> parse_frame_header(std::span<const std::uint8_t, frame_header_size> bytes,
                                                         std::size_t max_payload) noexcept
{
    cm::bytes::Reader in{bytes};
    FrameHeader header;
    header.size = in.u32();
    header.opcode = in.u16();
    header.flags = in.u16();
    header.request_id = in.u32();
    if (header.size > max_payload || header.size > max_chunk_payload)
        return cm::unexpected(FrameError::too_large);
    if (auto const fields = check_frame_fields(header.opcode, header.flags, header.request_id); !fields)
        return cm::unexpected(fields.error());
    return header;
}

cm::expected<std::vector<std::uint8_t>, FrameError> encode_frame(std::uint16_t opcode, std::uint16_t flags,
                                                                 std::uint32_t request_id,
                                                                 std::span<const std::uint8_t> payload)
{
    if (payload.size() > max_chunk_payload)
        return cm::unexpected(FrameError::too_large);
    if (auto const fields = check_frame_fields(opcode, flags, request_id); !fields)
        return cm::unexpected(fields.error());
    cm::bytes::Writer out{frame_header_size + payload.size()};
    out.u32(static_cast<std::uint32_t>(payload.size()));
    out.u16(opcode);
    out.u16(flags);
    out.u32(request_id);
    out.bytes(payload);
    return std::move(out).take();
}

std::size_t append_chunk(std::vector<std::uint8_t>& out, std::uint16_t opcode, std::uint16_t flags,
                         std::uint32_t request_id, std::span<const std::uint8_t> payload, std::size_t offset)
{
    auto const size = next_chunk_size(payload.size(), offset);
    bool const more = offset + size < payload.size();
    auto const all_flags = static_cast<std::uint16_t>(flags | (more ? frame_flags::more : 0));
    auto const put = [&out](auto value, std::size_t bytes) {
        for (std::size_t i = 0; i < bytes; ++i)
            out.push_back(static_cast<std::uint8_t>(static_cast<std::uint64_t>(value) >> (8 * i)));
    };
    put(size, 4);
    put(opcode, 2);
    put(all_flags, 2);
    put(request_id, 4);
    auto const chunk = payload.subspan(offset, size);
    out.insert(out.end(), chunk.begin(), chunk.end());
    return size;
}

cm::expected<std::vector<std::uint8_t>, FrameError> encode_message(std::uint16_t opcode, std::uint16_t flags,
                                                                   std::uint32_t request_id,
                                                                   std::span<const std::uint8_t> payload,
                                                                   std::size_t max_message)
{
    if (payload.size() > max_message || payload.size() > max_message_size)
        return cm::unexpected(FrameError::too_large);
    if ((flags & frame_flags::more) != 0)
        return cm::unexpected(FrameError::bad_flags);
    if (auto const fields = check_frame_fields(opcode, flags, request_id); !fields)
        return cm::unexpected(fields.error());
    std::vector<std::uint8_t> out;
    auto const chunks = payload.empty() ? 1 : (payload.size() + max_chunk_payload - 1) / max_chunk_payload;
    out.reserve(payload.size() + chunks * frame_header_size);
    std::size_t offset = 0;
    do
        offset += append_chunk(out, opcode, flags, request_id, payload, offset);
    while (offset < payload.size());
    return out;
}

void FrameDecoder::feed(std::span<const std::uint8_t> data)
{
    if (m_error)
        return;
    m_buffer.insert(m_buffer.end(), data.begin(), data.end());
}

cm::expected<std::optional<Frame>, FrameError> FrameDecoder::next()
{
    if (m_error)
        return cm::unexpected(*m_error);
    auto const available = m_buffer.size() - m_start;
    if (available < frame_header_size)
    {
        compact();
        return std::optional<Frame>{};
    }
    auto const header =
        parse_frame_header(std::span<const std::uint8_t, frame_header_size>{m_buffer.data() + m_start,
                                                                             frame_header_size},
                           m_max_payload);
    if (!header)
    {
        m_error = header.error();
        m_buffer.clear();
        m_buffer.shrink_to_fit();
        m_start = 0;
        return cm::unexpected(*m_error);
    }
    if (available - frame_header_size < header->size)
    {
        compact();
        return std::optional<Frame>{};
    }
    auto const begin = m_buffer.begin() + static_cast<std::ptrdiff_t>(m_start + frame_header_size);
    Frame frame;
    frame.opcode = header->opcode;
    frame.flags = header->flags;
    frame.request_id = header->request_id;
    frame.payload.assign(begin, begin + static_cast<std::ptrdiff_t>(header->size));
    m_start += frame_header_size + header->size;
    if (m_start == m_buffer.size())
    {
        m_buffer.clear();
        m_start = 0;
    }
    return std::optional<Frame>{std::move(frame)};
}

void FrameDecoder::compact()
{
    if (m_start == 0)
        return;
    m_buffer.erase(m_buffer.begin(), m_buffer.begin() + static_cast<std::ptrdiff_t>(m_start));
    m_start = 0;
}

cm::unexpected<FrameError> MessageAssembler::fail(FrameError error)
{
    m_error = error;
    for (auto& partial : m_partial)
        partial.reset();
    return cm::unexpected(error);
}

cm::expected<std::optional<Frame>, FrameError> MessageAssembler::push(Frame frame)
{
    if (m_error)
        return cm::unexpected(*m_error);
    auto& partial = m_partial[index(frame.priority())];
    bool const more = frame.more();
    if (!partial)
    {
        if (!more)
        {
            if (frame.payload.size() > m_max_message)
                return fail(FrameError::too_large);
            return std::optional<Frame>{std::move(frame)};
        }
        // The first chunk of a message: always a full one.
        if (frame.payload.size() != max_chunk_payload)
            return fail(FrameError::bad_chunk);
        if (frame.payload.size() >= m_max_message) // a message that is chunked is larger than one chunk
            return fail(FrameError::too_large);
        frame.flags = static_cast<std::uint16_t>(frame.flags & ~frame_flags::more);
        partial = std::move(frame);
        return std::optional<Frame>{};
    }
    // A continuation: same message, a full chunk while more follow, a non-empty last one.
    auto const flags = static_cast<std::uint16_t>(frame.flags & ~frame_flags::more);
    if (frame.opcode != partial->opcode || flags != partial->flags || frame.request_id != partial->request_id)
        return fail(FrameError::bad_chunk);
    if (more ? frame.payload.size() != max_chunk_payload : frame.payload.empty())
        return fail(FrameError::bad_chunk);
    if (partial->payload.size() + frame.payload.size() > m_max_message)
        return fail(FrameError::too_large);
    partial->payload.insert(partial->payload.end(), frame.payload.begin(), frame.payload.end());
    if (more)
        return std::optional<Frame>{};
    auto whole = std::move(*partial);
    partial.reset();
    return std::optional<Frame>{std::move(whole)};
}

std::size_t MessageAssembler::buffered() const noexcept
{
    std::size_t total = 0;
    for (auto const& partial : m_partial)
        if (partial)
            total += partial->payload.size();
    return total;
}

} // namespace cm::link
