// SPDX-License-Identifier: MIT
// Drives the reader with operations chosen by the input itself: whatever the bytes, it must never read out of
// bounds (checked by AddressSanitizer) and must stop at the first error.
#include <cm/bytes/Reader.h>

#include <cstddef>
#include <cstdint>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    cm::bytes::Reader r{std::span<const std::uint8_t>{data, size}};
    std::size_t sink = 0;
    for (int step = 0; step < 64 && r.ok() && !r.at_end(); ++step)
    {
        switch (r.u8() % 9)
        {
        case 0: sink += r.u16(); break;
        case 1: sink += r.u32(); break;
        case 2: sink += static_cast<std::size_t>(r.u64()); break;
        case 3: sink += r.bytes(r.u8()).size(); break;
        case 4: sink += r.cstring(r.u8()).size(); break;
        case 5: sink += r.string_u8(r.u8()).size(); break;
        case 6: sink += r.string_u16(r.u16()).size(); break;
        case 7: r.skip(r.u8()); break;
        default: sink += r.array<20>()[0]; break;
        }
    }
    if (!r.ok() && r.remaining() != 0)
        __builtin_trap(); // a failed reader must expose nothing
    return sink == static_cast<std::size_t>(-1) ? 1 : 0;
}
