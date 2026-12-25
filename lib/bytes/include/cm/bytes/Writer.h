// SPDX-License-Identifier: MIT
// Writer that appends fields to a growing byte buffer.
//
// Like the reader, its error is sticky: a field that cannot be written (string too long for its length prefix,
// string containing a NUL where a C string is expected, patch outside the buffer) marks the writer as failed; later
// writes are ignored. Check ok() before sending the buffer. Integers are little-endian unless named otherwise.
#pragma once

#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace cm::bytes
{

enum class WriteError : std::uint8_t
{
    none,
    too_long,      // a string or block does not fit its length prefix
    invalid,       // a C string containing a NUL
    out_of_range,  // a patch outside what was written
};

class Writer
{
public:
    Writer() = default;
    explicit Writer(std::size_t reserve) { m_buffer.reserve(reserve); }

    [[nodiscard]] bool ok() const noexcept { return m_error == WriteError::none; }
    [[nodiscard]] WriteError error() const noexcept { return m_error; }
    [[nodiscard]] std::size_t size() const noexcept { return m_buffer.size(); }
    [[nodiscard]] std::span<const std::uint8_t> view() const noexcept { return m_buffer; }
    [[nodiscard]] std::vector<std::uint8_t> take() && noexcept { return std::move(m_buffer); }

    // An integer is laid out apart, then appended in one piece: pushed byte by byte into a vector reserved to an
    // unknown size, GCC 14 at -O3 sees a false -Wfree-nonheap-object in the caller (GCC bug 115180).
    template <std::unsigned_integral T>
    void le(T value)
    {
        if (!ok())
            return;
        std::array<std::uint8_t, sizeof(T)> encoded{};
        for (std::size_t i = 0; i < sizeof(T); ++i)
            encoded[i] = static_cast<std::uint8_t>(value >> (8 * i));
        m_buffer.insert(m_buffer.end(), encoded.begin(), encoded.end());
    }

    template <std::unsigned_integral T>
    void be(T value)
    {
        if (!ok())
            return;
        std::array<std::uint8_t, sizeof(T)> encoded{};
        for (std::size_t i = 0; i < sizeof(T); ++i)
            encoded[i] = static_cast<std::uint8_t>(value >> (8 * (sizeof(T) - 1 - i)));
        m_buffer.insert(m_buffer.end(), encoded.begin(), encoded.end());
    }

    void u8(std::uint8_t value) { le(value); }
    void u16(std::uint16_t value) { le(value); }
    void u32(std::uint32_t value) { le(value); }
    void u64(std::uint64_t value) { le(value); }
    void i32(std::int32_t value) { le(static_cast<std::uint32_t>(value)); }
    void f32(float value) { le(std::bit_cast<std::uint32_t>(value)); }

    void bytes(std::span<const std::uint8_t> data)
    {
        if (ok())
            m_buffer.insert(m_buffer.end(), data.begin(), data.end());
    }

    // The characters followed by a NUL.
    void cstring(std::string_view text)
    {
        if (text.find('\0') != std::string_view::npos)
            return fail(WriteError::invalid);
        chars(text);
        u8(0);
    }

    void string_u8(std::string_view text) { prefixed<std::uint8_t>(text); }
    void string_u16(std::string_view text) { prefixed<std::uint16_t>(text); }

    // Overwrite a little-endian integer already written at `offset` (sizes known only after the body is written).
    template <std::unsigned_integral T>
    void patch_le(std::size_t offset, T value)
    {
        if (!ok())
            return;
        if (offset > m_buffer.size() || m_buffer.size() - offset < sizeof(T))
            return fail(WriteError::out_of_range);
        for (std::size_t i = 0; i < sizeof(T); ++i)
            m_buffer[offset + i] = static_cast<std::uint8_t>(value >> (8 * i));
    }

    void patch_u16(std::size_t offset, std::uint16_t value) { patch_le(offset, value); }
    void patch_u32(std::size_t offset, std::uint32_t value) { patch_le(offset, value); }

private:
    template <std::unsigned_integral Length>
    void prefixed(std::string_view text)
    {
        if (text.size() > std::numeric_limits<Length>::max())
            return fail(WriteError::too_long);
        le(static_cast<Length>(text.size()));
        chars(text);
    }

    // The characters' bytes, in one piece too (the reverse of Reader::as_chars).
    void chars(std::string_view text)
    {
        bytes({reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
    }

    void fail(WriteError error) noexcept
    {
        if (ok())
            m_error = error;
    }

    std::vector<std::uint8_t> m_buffer;
    WriteError m_error = WriteError::none;
};

} // namespace cm::bytes
