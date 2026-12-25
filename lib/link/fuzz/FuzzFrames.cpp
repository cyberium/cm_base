// SPDX-License-Identifier: MIT
// Feeds the frame decoder, then the message assembler, with the input, cut in chunks whose size the input chooses.
// Whatever the bytes:
//   - no read out of bounds (AddressSanitizer);
//   - every frame it returns re-encodes to exactly the bytes it was read from;
//   - every message the assembler returns re-encodes (encode_message) to exactly the frames it was made of: chunking
//     is canonical;
//   - after an error, nothing is buffered; without one, every byte is either framed or still buffered.
// Run with -max_len=262144 or so: a chunked message needs full chunks of 64 KiB.
#include <cm/link/Frame.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (size == 0)
        return 0;
    auto const control = data[0];
    std::size_t const chunk = static_cast<std::size_t>(control & 0x3F) * 1021 + 1;
    cm::link::FrameDecoder decoder{(control & 0x80) != 0 ? 4096 : cm::link::max_chunk_payload};
    cm::link::MessageAssembler assembler{(control & 0x40) != 0 ? 3 * cm::link::max_chunk_payload
                                                               : cm::link::max_message_size};
    std::span<const std::uint8_t> const stream{data + 1, size - 1};

    // The frames of the partial message of each priority, as they were read.
    std::array<std::vector<std::uint8_t>, cm::link::priority_count> partial;
    std::size_t fed = 0;
    std::size_t framed = 0;
    while (fed < stream.size())
    {
        auto const piece = stream.subspan(fed, std::min(chunk, stream.size() - fed));
        fed += piece.size();
        decoder.feed(piece);
        while (true)
        {
            auto next = decoder.next();
            if (!next)
            {
                if (decoder.buffered() != 0)
                    __builtin_trap();
                return 0;
            }
            if (!next->has_value())
                break;
            auto const& frame = **next;
            auto const again = cm::link::encode_frame(frame.opcode, frame.flags, frame.request_id, frame.payload);
            if (!again || again->size() > fed - framed)
                __builtin_trap();
            if (!std::equal(again->begin(), again->end(), stream.begin() + static_cast<std::ptrdiff_t>(framed)))
                __builtin_trap();
            framed += again->size();

            auto& lane = partial[cm::link::index(frame.priority())];
            lane.insert(lane.end(), again->begin(), again->end());
            auto message = assembler.push(std::move(**next));
            if (!message)
            {
                if (assembler.buffered() != 0)
                    __builtin_trap();
                return 0;
            }
            if (!message->has_value())
                continue;
            auto const& whole = **message;
            if (whole.more())
                __builtin_trap();
            auto const canonical =
                cm::link::encode_message(whole.opcode, whole.flags, whole.request_id, whole.payload);
            if (!canonical || *canonical != lane)
                __builtin_trap();
            lane.clear();
        }
    }
    if (decoder.buffered() != fed - framed)
        __builtin_trap();
    return 0;
}
