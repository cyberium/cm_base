// SPDX-License-Identifier: MIT
// Only what a zip of a database needs: files under 4 GB, stored or deflated.
#include "Zip.h"

#include "Base.h"

#include <zlib.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <optional>
#include <vector>

namespace cm::content
{

namespace
{

std::uint32_t number(std::string_view bytes, std::size_t at, int size)
{
    std::uint32_t value = 0;
    for (int i = size - 1; i >= 0; --i)
        value = value << 8U | static_cast<unsigned char>(bytes[at + static_cast<std::size_t>(i)]);
    return value;
}

struct Entry
{
    std::uint32_t flags = 0, method = 0, crc = 0, packed = 0, size = 0, header = 0;
};

bool read_at(std::ifstream& in, std::uint64_t at, std::string& bytes)
{
    in.clear();
    in.seekg(static_cast<std::streamoff>(at));
    in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<std::size_t>(in.gcount()) == bytes.size();
}

bool is_database(std::string name)
{
    std::ranges::transform(name, name.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
    return name.ends_with(".sqlite") || name.ends_with(".db");
}

} // namespace

cm::expected<void, std::string> unzip_database(std::filesystem::path const& zip, std::filesystem::path const& target)
{
    auto const wrong = [&](std::string const& why) { return cm::unexpected(utf8(zip) + " cannot be used: " + why); };

    std::error_code failure;
    auto const length = std::filesystem::file_size(zip, failure);
    std::ifstream in{zip, std::ios::binary};
    if (failure || !in)
        return wrong("it cannot be read");

    // The end of the file says where the list of its files is; a comment may follow.
    std::string tail(static_cast<std::size_t>(std::min<std::uint64_t>(length, 65557)), '\0');
    if (tail.size() < 22 || !read_at(in, length - tail.size(), tail))
        return wrong("it is not a zip, or not a whole one");
    auto const end = tail.rfind(std::string_view{"PK\5\6", 4});
    if (end == std::string::npos || end + 22 > tail.size())
        return wrong("it is not a zip, or not a whole one");
    std::string list(number(tail, end + 12, 4), '\0');
    if (std::uint64_t{number(tail, end + 16, 4)} + list.size() > length || !read_at(in, number(tail, end + 16, 4), list))
        return wrong("it is damaged");

    std::optional<Entry> found;
    for (std::size_t at = 0; at < list.size();)
    {
        if (at + 46 > list.size() || !std::string_view{list}.substr(at).starts_with("PK\1\2"))
            return wrong("it is damaged");
        auto const name_size = number(list, at + 28, 2);
        auto const next = at + 46 + name_size + number(list, at + 30, 2) + number(list, at + 32, 2);
        if (next > list.size())
            return wrong("it is damaged");
        if (is_database(list.substr(at + 46, name_size)))
        {
            if (found)
                return wrong("there are several databases in it");
            found = Entry{number(list, at + 8, 2), number(list, at + 10, 2), number(list, at + 16, 4), number(list, at + 20, 4),
                number(list, at + 24, 4), number(list, at + 42, 4)};
        }
        at = next;
    }
    if (!found)
        return wrong("there is no database in it");
    if ((found->flags & 1U) != 0 || (found->method != 0 && found->method != 8) || found->size == 0xFFFFFFFF || found->packed == 0xFFFFFFFF)
        return wrong("this kind of zip is not known");

    std::string header(30, '\0');
    if (!read_at(in, found->header, header) || !header.starts_with("PK\3\4"))
        return wrong("it is damaged");
    in.seekg(static_cast<std::streamoff>(std::uint64_t{found->header} + 30 + number(header, 26, 2) + number(header, 28, 2)));

    std::ofstream out{target, std::ios::binary | std::ios::trunc};
    z_stream stream{};
    if (inflateInit2(&stream, -MAX_WBITS) != Z_OK)
        return wrong("out of memory");
    struct Close
    {
        z_stream* stream;
        ~Close() { inflateEnd(stream); }
    } const close{&stream};

    std::vector<char> packed(1U << 18U);
    std::vector<char> plain(1U << 20U);
    std::uint64_t left = found->packed;
    std::uint64_t written = 0;
    uLong crc = crc32(0, nullptr, 0);
    auto const write = [&](char const* bytes, std::size_t size) {
        written += size;
        crc = crc32(crc, reinterpret_cast<Bytef const*>(bytes), static_cast<uInt>(size));
        return written <= found->size && out.write(bytes, static_cast<std::streamsize>(size)).good();
    };
    int state = Z_OK;
    while (left > 0 && state != Z_STREAM_END)
    {
        auto const part = static_cast<std::streamsize>(std::min<std::uint64_t>(left, packed.size()));
        if (!in.read(packed.data(), part))
            return wrong("it is damaged");
        left -= static_cast<std::uint64_t>(part);
        if (found->method == 0)
        {
            if (!write(packed.data(), static_cast<std::size_t>(part)))
                break;
            continue;
        }
        stream.next_in = reinterpret_cast<Bytef*>(packed.data());
        stream.avail_in = static_cast<uInt>(part);
        do
        {
            stream.next_out = reinterpret_cast<Bytef*>(plain.data());
            stream.avail_out = static_cast<uInt>(plain.size());
            state = inflate(&stream, Z_NO_FLUSH);
            if (state != Z_OK && state != Z_STREAM_END && state != Z_BUF_ERROR)
                return wrong("it is damaged");
            if (!write(plain.data(), plain.size() - stream.avail_out))
                break;
        } while (stream.avail_out == 0 && state != Z_STREAM_END);
        if (!out || written > found->size)
            break;
    }
    out.close();
    if (!out)
        return cm::unexpected(utf8(target) + " cannot be written: is the disk full?");
    if (written != found->size || crc != found->crc)
        return wrong("it is damaged");
    return {};
}

} // namespace cm::content
