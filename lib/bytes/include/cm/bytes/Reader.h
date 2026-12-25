// SPDX-License-Identifier: MIT
// Bounded reader over a byte buffer. It can never read past the end of its buffer.
//
// The error is sticky: the first failed read marks the reader as failed, and every later read returns zero or an
// empty view without touching the buffer. A decoder reads all its fields, then checks ok() once:
//
//     cm::bytes::Reader r{payload};
//     auto const build = r.u16();
//     auto const name = r.string_u8(16);
//     if (!r.ok())
//         return cm::unexpected(r.error());
//
// Integers are little-endian unless the function name says otherwise. Views returned by bytes() and the string
// functions point into the buffer: they live as long as the buffer, not as long as the reader.
#pragma once

#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace cm::bytes
{

enum class ReadError : std::uint8_t
{
    none,
    out_of_data, // fewer bytes left than the field needs
    too_long,    // a length (prefix or search for a terminator) exceeds the allowed maximum
};

class Reader
{
public:
    constexpr Reader() noexcept = default;
    constexpr explicit Reader(std::span<const std::uint8_t> data) noexcept : m_data(data) {}

    [[nodiscard]] constexpr bool ok() const noexcept { return m_error == ReadError::none; }
    [[nodiscard]] constexpr ReadError error() const noexcept { return m_error; }
    [[nodiscard]] constexpr std::size_t position() const noexcept { return m_pos; }
    [[nodiscard]] constexpr std::size_t remaining() const noexcept { return ok() ? m_data.size() - m_pos : 0; }
    // True when every byte was consumed without error: decoders use it to reject trailing garbage.
    [[nodiscard]] constexpr bool at_end() const noexcept { return ok() && m_pos == m_data.size(); }

    template <std::unsigned_integral T>
    constexpr T le() noexcept
    {
        if (!take(sizeof(T)))
            return 0;
        T value = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i)
            value = static_cast<T>(value | static_cast<T>(static_cast<T>(m_data[m_pos + i]) << (8 * i)));
        m_pos += sizeof(T);
        return value;
    }

    template <std::unsigned_integral T>
    constexpr T be() noexcept
    {
        if (!take(sizeof(T)))
            return 0;
        T value = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i)
            value = static_cast<T>(static_cast<T>(value << 8) | m_data[m_pos + i]);
        m_pos += sizeof(T);
        return value;
    }

    constexpr std::uint8_t u8() noexcept { return le<std::uint8_t>(); }
    constexpr std::uint16_t u16() noexcept { return le<std::uint16_t>(); }
    constexpr std::uint32_t u32() noexcept { return le<std::uint32_t>(); }
    constexpr std::uint64_t u64() noexcept { return le<std::uint64_t>(); }
    constexpr std::int32_t i32() noexcept { return static_cast<std::int32_t>(le<std::uint32_t>()); }
    constexpr float f32() noexcept { return std::bit_cast<float>(le<std::uint32_t>()); }

    // A view of the next `count` bytes.
    constexpr std::span<const std::uint8_t> bytes(std::size_t count) noexcept
    {
        if (!take(count))
            return {};
        auto const view = m_data.subspan(m_pos, count);
        m_pos += count;
        return view;
    }

    // A copy of the next N bytes (fixed-size fields: hashes, keys, salts).
    template <std::size_t N>
    constexpr std::array<std::uint8_t, N> array() noexcept
    {
        std::array<std::uint8_t, N> out{};
        auto const view = bytes(N);
        for (std::size_t i = 0; i < view.size(); ++i)
            out[i] = view[i];
        return out;
    }

    constexpr void skip(std::size_t count) noexcept
    {
        if (take(count))
            m_pos += count;
    }

    // A NUL-terminated string of at most `max_length` characters; the NUL is consumed, not returned.
    std::string_view cstring(std::size_t max_length) noexcept
    {
        if (!ok())
            return {};
        auto const available = m_data.size() - m_pos;
        auto const window = available < max_length + 1 ? available : max_length + 1;
        for (std::size_t i = 0; i < window; ++i)
        {
            if (m_data[m_pos + i] == 0)
            {
                auto const view = as_chars(m_data.subspan(m_pos, i));
                m_pos += i + 1;
                return view;
            }
        }
        fail(window == available ? ReadError::out_of_data : ReadError::too_long);
        return {};
    }

    // A string preceded by its length as one byte (e.g. the account name of the login protocol).
    std::string_view string_u8(std::size_t max_length) noexcept { return prefixed(u8(), max_length); }

    // A string preceded by its length as a little-endian u16 (the link protocol).
    std::string_view string_u16(std::size_t max_length) noexcept { return prefixed(u16(), max_length); }

private:
    constexpr bool take(std::size_t count) noexcept
    {
        if (!ok())
            return false;
        if (count > m_data.size() - m_pos)
        {
            fail(ReadError::out_of_data);
            return false;
        }
        return true;
    }

    constexpr void fail(ReadError error) noexcept
    {
        if (ok())
            m_error = error;
    }

    std::string_view prefixed(std::size_t length, std::size_t max_length) noexcept
    {
        if (!ok())
            return {};
        if (length > max_length)
        {
            fail(ReadError::too_long);
            return {};
        }
        return as_chars(bytes(length));
    }

    static std::string_view as_chars(std::span<const std::uint8_t> view) noexcept
    {
        return {reinterpret_cast<const char*>(view.data()), view.size()};
    }

    std::span<const std::uint8_t> m_data{};
    std::size_t m_pos = 0;
    ReadError m_error = ReadError::none;
};

} // namespace cm::bytes
