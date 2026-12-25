// SPDX-License-Identifier: MIT
// Field-by-field encoding of message payloads, over the bounded Reader and Writer.
//
// A payload type lists its fields once, in a static function template that serves both directions:
//
//     struct Goodbye
//     {
//         static constexpr Opcode opcode = Opcode::goodbye;
//         GoodbyeReason reason = GoodbyeReason::shutdown;
//         std::string message;
//
//         static void fields(auto& self, auto& io)
//         {
//             io.enumeration(self.reason, GoodbyeReason::replaced); // valid values: 0 .. replaced
//             io.string(self.message, 1024);                        // at most 1024 bytes
//         }
//     };
//
// The Encoder sees `self` as const and writes; the Decoder sees it mutable and reads. Reading and writing can thus
// never disagree. Integers are little-endian; strings and blobs carry a u16 length, lists a u16 count (blob32 and
// list32: a u32 length or count, for the few fields that may exceed 64 KiB); a bool is one byte, 0 or 1. An unsigned
// integer may have a range, bounds included (u8, u16, u32, u64 with `min, max`; u8 also with `max` alone, min 0).
// Decoding fails on a short payload, a field above its limit, an invalid value (enum out of range, integer out of
// its range, bool not 0/1, a float that is not finite), a string that is not UTF-8 or holds a NUL,
// or trailing bytes, so a payload that decodes is in canonical form: encoding it again gives the same bytes. Floats
// are IEEE 754 single precision, finite only (NaN would not compare equal to itself). Every enumeration is closed: a
// value above the last one is an error. A new value is therefore a protocol change (Version.h): it is only sent on a
// link of its version.
//
// A rule the field types cannot say (a signed range, a text bounded in characters, a canonical bit field: the code
// generated from the database description, msg/gen/) is checked by `io.require(ok)` in fields(): false fails the
// encoding or the decoding like a field out of its range (only the first error counts).
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/bytes/Reader.h>
#include <cm/bytes/Writer.h>
#include <cm/link/Frame.h>
#include <cm/link/Text.h>
#include <cm/link/Version.h>

#include <array>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace cm::link
{

enum class CodecError : std::uint8_t
{
    truncated,      // the payload ends inside a field
    too_long,       // a string, blob or list above its limit
    invalid_value,  // an enum or an integer out of its range, a bool that is not 0 or 1, a float not finite
    trailing_bytes, // bytes left after the last field
    too_large,      // the encoded payload would exceed max_payload_size (a message), or a frame max_frame_size
    invalid_text,   // a string that is not valid UTF-8, or holds a NUL
};

[[nodiscard]] std::string_view to_string(CodecError error) noexcept;

class Encoder
{
public:
    explicit Encoder(cm::bytes::Writer& out, std::uint16_t version = protocol_version) noexcept
        : m_out(out), m_version(version)
    {
    }

    // The protocol version of the link: fields() writes a field that came with version N only from N on.
    [[nodiscard]] std::uint16_t version() const noexcept { return m_version; }

    // The first error, if any.
    [[nodiscard]] std::optional<CodecError> error() const noexcept
    {
        if (m_error)
            return m_error;
        if (!m_out.ok())
            return CodecError::too_long;
        return std::nullopt;
    }

    void u8(std::uint8_t value) { m_out.u8(value); }
    void u16(std::uint16_t value) { m_out.u16(value); }
    void u32(std::uint32_t value) { m_out.u32(value); }
    void u64(std::uint64_t value) { m_out.u64(value); }
    void i32(std::int32_t value) { m_out.i32(value); }
    void i64(std::int64_t value) { m_out.u64(static_cast<std::uint64_t>(value)); }
    void boolean(bool value) { m_out.u8(value ? 1 : 0); }

    // A rule over the fields already written: false fails the encoding.
    void require(bool ok, CodecError error = CodecError::invalid_value)
    {
        if (!ok)
            fail(error);
    }

    // Integers with a range, bounds included: a value outside it is not encoded (invalid_value). u8(value, max) is
    // u8(value, 0, max).
    void u8(std::uint8_t value, std::uint8_t max) { bounded(value, std::uint8_t{0}, max); }
    void u8(std::uint8_t value, std::uint8_t min, std::uint8_t max) { bounded(value, min, max); }
    void u16(std::uint16_t value, std::uint16_t min, std::uint16_t max) { bounded(value, min, max); }
    void u32(std::uint32_t value, std::uint32_t min, std::uint32_t max) { bounded(value, min, max); }
    void u64(std::uint64_t value, std::uint64_t min, std::uint64_t max) { bounded(value, min, max); }

    void f32(float value)
    {
        if (!std::isfinite(value))
            return fail(CodecError::invalid_value);
        m_out.f32(value);
    }

    // A value in 0 .. last.
    template <class E>
        requires std::is_enum_v<E>
    void enumeration(E value, E last)
    {
        using U = std::underlying_type_t<E>;
        if (static_cast<U>(value) > static_cast<U>(last))
            return fail(CodecError::invalid_value);
        m_out.le(static_cast<U>(value));
    }

    // UTF-8 without NUL (see Text.h): anything else is not encoded (invalid_text).
    void string(const std::string& value, std::size_t max_length)
    {
        if (value.size() > max_length)
            return fail(CodecError::too_long);
        if (!is_valid_text(value))
            return fail(CodecError::invalid_text);
        m_out.string_u16(value);
    }

    // Raw bytes: no check of their content.
    void blob(const std::vector<std::uint8_t>& value, std::size_t max_length)
    {
        if (value.size() > max_length || value.size() > 0xFFFF)
            return fail(CodecError::too_long);
        m_out.u16(static_cast<std::uint16_t>(value.size()));
        m_out.bytes(value);
    }

    // Raw bytes with a u32 length (blocks, client data): no check of their content.
    void blob32(const std::vector<std::uint8_t>& value, std::size_t max_length)
    {
        if (value.size() > max_length || value.size() > 0xFFFFFFFFu)
            return fail(CodecError::too_long);
        m_out.u32(static_cast<std::uint32_t>(value.size()));
        m_out.bytes(value);
    }

    template <std::size_t N>
    void array(const std::array<std::uint8_t, N>& value)
    {
        m_out.bytes(value);
    }

    template <class T>
    void object(const T& value)
    {
        T::fields(value, *this);
    }

    // Integers or objects (types with fields()).
    template <class T>
    void list(const std::vector<T>& values, std::size_t max_count)
    {
        if (!count(values.size(), max_count))
            return;
        for (auto const& value : values)
            element(value);
    }

    // As list, with a u32 count.
    template <class T>
    void list32(const std::vector<T>& values, std::size_t max_count)
    {
        if (values.size() > max_count || values.size() > 0xFFFFFFFFu)
            return fail(CodecError::too_long);
        m_out.u32(static_cast<std::uint32_t>(values.size()));
        for (auto const& value : values)
            element(value);
    }

    void strings(const std::vector<std::string>& values, std::size_t max_count, std::size_t max_length)
    {
        if (!count(values.size(), max_count))
            return;
        for (auto const& value : values)
            string(value, max_length);
    }

private:
    template <std::unsigned_integral T>
    void bounded(T value, T min, T max)
    {
        if (value < min || value > max)
            return fail(CodecError::invalid_value);
        m_out.le(value);
    }

    bool count(std::size_t size, std::size_t max_count)
    {
        if (size > max_count || size > 0xFFFF)
        {
            fail(CodecError::too_long);
            return false;
        }
        m_out.u16(static_cast<std::uint16_t>(size));
        return true;
    }

    template <class T>
    void element(const T& value)
    {
        if constexpr (std::is_unsigned_v<T>)
            m_out.le(value);
        else
            object(value);
    }

    void fail(CodecError error) noexcept
    {
        if (!m_error)
            m_error = error;
    }

    cm::bytes::Writer& m_out;
    std::uint16_t m_version;
    std::optional<CodecError> m_error;
};

class Decoder
{
public:
    explicit Decoder(cm::bytes::Reader& in, std::uint16_t version = protocol_version) noexcept
        : m_in(in), m_version(version)
    {
    }

    [[nodiscard]] std::uint16_t version() const noexcept { return m_version; }

    // The first error, including bytes left over (unless `allow_trailing`: a frozen prefix of a payload, see
    // decode_prefix); nothing when the payload was read exactly.
    [[nodiscard]] std::optional<CodecError> finish(bool allow_trailing = false) const noexcept
    {
        if (m_error)
            return m_error;
        if (!m_in.ok())
            return m_in.error() == cm::bytes::ReadError::too_long ? CodecError::too_long : CodecError::truncated;
        if (!allow_trailing && !m_in.at_end())
            return CodecError::trailing_bytes;
        return std::nullopt;
    }

    void u8(std::uint8_t& value) { value = m_in.u8(); }
    void u16(std::uint16_t& value) { value = m_in.u16(); }
    void u32(std::uint32_t& value) { value = m_in.u32(); }
    void u64(std::uint64_t& value) { value = m_in.u64(); }
    void i32(std::int32_t& value) { value = m_in.i32(); }
    void i64(std::int64_t& value) { value = static_cast<std::int64_t>(m_in.u64()); }

    // Integers with a range, bounds included: a value outside it is invalid_value.
    void u8(std::uint8_t& value, std::uint8_t max) { bounded(value, std::uint8_t{0}, max); }
    void u8(std::uint8_t& value, std::uint8_t min, std::uint8_t max) { bounded(value, min, max); }
    void u16(std::uint16_t& value, std::uint16_t min, std::uint16_t max) { bounded(value, min, max); }
    void u32(std::uint32_t& value, std::uint32_t min, std::uint32_t max) { bounded(value, min, max); }
    void u64(std::uint64_t& value, std::uint64_t min, std::uint64_t max) { bounded(value, min, max); }

    void boolean(bool& value)
    {
        auto const raw = m_in.u8();
        if (raw > 1)
            fail(CodecError::invalid_value);
        value = raw == 1;
    }

    // A rule over the fields already read: false fails the decoding (unless the payload was already short).
    void require(bool ok, CodecError error = CodecError::invalid_value)
    {
        if (!ok)
            fail(error);
    }

    void f32(float& value)
    {
        auto const raw = m_in.f32();
        if (!std::isfinite(raw))
            return fail(CodecError::invalid_value);
        value = raw;
    }

    template <class E>
        requires std::is_enum_v<E>
    void enumeration(E& value, E last)
    {
        using U = std::underlying_type_t<E>;
        auto const raw = m_in.le<U>();
        if (raw > static_cast<U>(last))
            return fail(CodecError::invalid_value);
        value = static_cast<E>(raw);
    }

    void string(std::string& value, std::size_t max_length)
    {
        value.assign(m_in.string_u16(max_length));
        if (!is_valid_text(value))
            fail(CodecError::invalid_text);
    }

    void blob(std::vector<std::uint8_t>& value, std::size_t max_length)
    {
        auto const text = m_in.string_u16(max_length);
        value.assign(text.begin(), text.end());
    }

    void blob32(std::vector<std::uint8_t>& value, std::size_t max_length)
    {
        value.clear();
        std::size_t const length = m_in.u32();
        if (length > max_length)
            return fail(CodecError::too_long);
        auto const bytes = m_in.bytes(length); // empty, and the reader failed, if the payload is shorter
        value.assign(bytes.begin(), bytes.end());
    }

    template <std::size_t N>
    void array(std::array<std::uint8_t, N>& value)
    {
        value = m_in.array<N>();
    }

    template <class T>
    void object(T& value)
    {
        T::fields(value, *this);
    }

    template <class T>
    void list(std::vector<T>& values, std::size_t max_count)
    {
        values.clear();
        auto const size = count(max_count);
        for (std::size_t i = 0; i < size && healthy(); ++i)
            element(values.emplace_back());
    }

    template <class T>
    void list32(std::vector<T>& values, std::size_t max_count)
    {
        values.clear();
        std::size_t const size = m_in.u32();
        if (size > max_count)
            return fail(CodecError::too_long);
        for (std::size_t i = 0; i < size && healthy(); ++i)
            element(values.emplace_back());
    }

    void strings(std::vector<std::string>& values, std::size_t max_count, std::size_t max_length)
    {
        values.clear();
        auto const size = count(max_count);
        for (std::size_t i = 0; i < size && healthy(); ++i)
            string(values.emplace_back(), max_length);
    }

private:
    [[nodiscard]] bool healthy() const noexcept { return !m_error && m_in.ok(); }

    template <std::unsigned_integral T>
    void bounded(T& value, T min, T max)
    {
        value = m_in.le<T>();
        if (value < min || value > max)
            fail(CodecError::invalid_value);
    }

    std::size_t count(std::size_t max_count)
    {
        std::size_t const size = m_in.u16();
        if (size > max_count)
        {
            fail(CodecError::too_long);
            return 0;
        }
        return size;
    }

    template <class T>
    void element(T& value)
    {
        if constexpr (std::is_unsigned_v<T>)
            value = m_in.le<T>();
        else
            object(value);
    }

    // Only the first error counts: a later one is a consequence.
    void fail(CodecError error) noexcept
    {
        if (!m_error && m_in.ok())
            m_error = error;
    }

    cm::bytes::Reader& m_in;
    std::uint16_t m_version;
    std::optional<CodecError> m_error;
};

// Counts the bytes a payload takes once encoded, without encoding it (no check either: encode() does them).
class Sizer
{
public:
    explicit Sizer(std::uint16_t version = protocol_version) noexcept : m_version(version) {}

    [[nodiscard]] std::size_t size() const noexcept { return m_size; }
    [[nodiscard]] std::uint16_t version() const noexcept { return m_version; }

    void u8(std::uint8_t) { m_size += 1; }
    void u16(std::uint16_t) { m_size += 2; }
    void u32(std::uint32_t) { m_size += 4; }
    void u64(std::uint64_t) { m_size += 8; }
    void i32(std::int32_t) { m_size += 4; }
    void i64(std::int64_t) { m_size += 8; }
    void boolean(bool) { m_size += 1; }
    void require(bool, CodecError = CodecError::invalid_value) {}
    void u8(std::uint8_t, std::uint8_t) { m_size += 1; }
    void u8(std::uint8_t, std::uint8_t, std::uint8_t) { m_size += 1; }
    void u16(std::uint16_t, std::uint16_t, std::uint16_t) { m_size += 2; }
    void u32(std::uint32_t, std::uint32_t, std::uint32_t) { m_size += 4; }
    void u64(std::uint64_t, std::uint64_t, std::uint64_t) { m_size += 8; }
    void f32(float) { m_size += 4; }

    template <class E>
        requires std::is_enum_v<E>
    void enumeration(E, E)
    {
        m_size += sizeof(std::underlying_type_t<E>);
    }

    void string(const std::string& value, std::size_t) { m_size += 2 + value.size(); }
    void blob(const std::vector<std::uint8_t>& value, std::size_t) { m_size += 2 + value.size(); }
    void blob32(const std::vector<std::uint8_t>& value, std::size_t) { m_size += 4 + value.size(); }

    template <std::size_t N>
    void array(const std::array<std::uint8_t, N>&)
    {
        m_size += N;
    }

    template <class T>
    void object(const T& value)
    {
        T::fields(value, *this);
    }

    template <class T>
    void list(const std::vector<T>& values, std::size_t)
    {
        m_size += 2;
        elements(values);
    }

    template <class T>
    void list32(const std::vector<T>& values, std::size_t)
    {
        m_size += 4;
        elements(values);
    }

    void strings(const std::vector<std::string>& values, std::size_t, std::size_t)
    {
        m_size += 2;
        for (auto const& value : values)
            m_size += 2 + value.size();
    }

private:
    template <class T>
    void elements(const std::vector<T>& values)
    {
        for (auto const& value : values)
        {
            if constexpr (std::is_unsigned_v<T>)
                m_size += sizeof(T);
            else
                object(value);
        }
    }

    std::size_t m_size = 0;
    std::uint16_t m_version;
};

template <class T>
concept Payload = std::default_initializable<T> && requires(const T& in, T& out, Encoder& encoder, Decoder& decoder) {
    T::fields(in, encoder);
    T::fields(out, decoder);
};

template <Payload T>
[[nodiscard]] cm::expected<std::vector<std::uint8_t>, CodecError> encode(const T& payload,
                                                                       std::uint16_t version = protocol_version)
{
    cm::bytes::Writer out;
    Encoder encoder{out, version};
    T::fields(payload, encoder);
    if (auto const error = encoder.error())
        return cm::unexpected(*error);
    if (out.size() > max_payload_size)
        return cm::unexpected(CodecError::too_large);
    return std::move(out).take();
}

template <Payload T>
[[nodiscard]] cm::expected<T, CodecError> decode(std::span<const std::uint8_t> payload,
                                                 std::uint16_t version = protocol_version)
{
    cm::bytes::Reader in{payload};
    Decoder decoder{in, version};
    T value{};
    T::fields(value, decoder);
    if (auto const error = decoder.finish())
        return cm::unexpected(*error);
    return value;
}

// Decodes the fields of T from the start of `payload` and ignores what follows: only for a prefix the protocol keeps
// frozen across versions (the start of Hello and Welcome), read before the version is known to match.
template <Payload T>
[[nodiscard]] cm::expected<T, CodecError> decode_prefix(std::span<const std::uint8_t> payload)
{
    cm::bytes::Reader in{payload};
    Decoder decoder{in};
    T value{};
    T::fields(value, decoder);
    if (auto const error = decoder.finish(true))
        return cm::unexpected(*error);
    return value;
}

// The size of `payload` once encoded.
template <Payload T>
[[nodiscard]] std::size_t encoded_size(const T& payload)
{
    Sizer sizer;
    T::fields(payload, sizer);
    return sizer.size();
}

// Drops the last items of `items` (a list inside `payload`) until `payload` encodes in `budget` bytes. True when it
// had to: the sender then says so (a `truncated` flag). A server builds its list replies with this, so that a reply
// never exceeds a message (or a smaller budget of its choice) whatever the rows hold.
template <Payload T, class Item>
bool fit_list(const T& payload, std::vector<Item>& items, std::size_t budget = max_payload_size)
{
    auto const whole = encoded_size(payload);
    if (whole <= budget)
        return false;
    std::size_t all_items = 0;
    std::vector<std::size_t> sizes;
    sizes.reserve(items.size());
    for (auto const& item : items)
    {
        if constexpr (std::is_unsigned_v<Item>)
        {
            (void)item;
            sizes.push_back(sizeof(Item));
        }
        else
        {
            Sizer sizer;
            Item::fields(item, sizer);
            sizes.push_back(sizer.size());
        }
        all_items += sizes.back();
    }
    std::size_t used = whole - all_items; // the payload with an empty list
    std::size_t keep = 0;
    while (keep < items.size() && used + sizes[keep] <= budget)
        used += sizes[keep++];
    items.resize(keep);
    return true;
}

// One frame carrying `payload`, written in one buffer: for a payload that fits in one frame (tests, raw peers). A
// Connection chunks larger messages itself.
template <Payload T>
[[nodiscard]] cm::expected<std::vector<std::uint8_t>, CodecError> make_frame(std::uint16_t opcode,
                                                                            std::uint16_t flags,
                                                                            std::uint32_t request_id,
                                                                            const T& payload)
{
    cm::bytes::Writer out{64};
    out.u32(0); // size, patched below
    out.u16(opcode);
    out.u16(flags);
    out.u32(request_id);
    Encoder encoder{out};
    T::fields(payload, encoder);
    if (auto const error = encoder.error())
        return cm::unexpected(*error);
    if (out.size() > max_frame_size)
        return cm::unexpected(CodecError::too_large);
    auto frame = std::move(out).take();
    auto const size = static_cast<std::uint32_t>(frame.size() - frame_header_size);
    for (std::size_t i = 0; i < 4; ++i)
        frame[i] = static_cast<std::uint8_t>(size >> (8 * i));
    return frame;
}

} // namespace cm::link
