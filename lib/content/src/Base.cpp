// SPDX-License-Identifier: MIT
#include "Base.h"

#include <openssl/evp.h>

#include <array>
#include <chrono>
#include <fstream>
#include <new>
#include <thread>
#include <vector>

namespace cm::content
{

Sha256::Sha256() : m_context{EVP_MD_CTX_new()}
{
    if (m_context == nullptr || EVP_DigestInit_ex(static_cast<EVP_MD_CTX*>(m_context), EVP_sha256(), nullptr) != 1)
        throw std::bad_alloc{};
}

Sha256::~Sha256()
{
    EVP_MD_CTX_free(static_cast<EVP_MD_CTX*>(m_context));
}

void Sha256::add(std::string_view bytes)
{
    EVP_DigestUpdate(static_cast<EVP_MD_CTX*>(m_context), bytes.data(), bytes.size());
}

std::string Sha256::hex()
{
    std::array<unsigned char, 32> digest{};
    EVP_DigestFinal_ex(static_cast<EVP_MD_CTX*>(m_context), digest.data(), nullptr);
    std::string text;
    for (auto const byte : digest)
        for (auto const half : {byte >> 4, byte & 15})
            text += "0123456789abcdef"[half];
    return text;
}

std::string sha256_of(std::string_view bytes)
{
    Sha256 hash;
    hash.add(bytes);
    return hash.hex();
}

cm::expected<std::string, std::string> sha256_of_file(std::filesystem::path const& file)
{
    std::ifstream in{file, std::ios::binary};
    std::vector<char> buffer(1U << 18U);
    Sha256 hash;
    while (in.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || in.gcount() > 0)
        hash.add({buffer.data(), static_cast<std::size_t>(in.gcount())});
    if (!in.eof())
        return cm::unexpected(utf8(file) + " cannot be read");
    return hash.hex();
}

std::string utf8(std::filesystem::path const& path)
{
    auto shown = path;
    auto const text = shown.make_preferred().u8string(); // Windows: only one kind of separator
    return {reinterpret_cast<char const*>(text.data()), text.size()};
}

cm::expected<void, std::string> move_file(std::filesystem::path const& from, std::filesystem::path const& to)
{
    std::error_code failure;
    std::filesystem::rename(from, to, failure);
#ifdef _WIN32
    for (int i = 0; failure && i < 20; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{250});
        std::filesystem::rename(from, to, failure);
    }
#endif
    if (failure)
        return cm::unexpected(utf8(from) + " cannot be renamed " + utf8(to.filename()) + ": " + failure.message() + ".");
    return {};
}

std::filesystem::path free_name(std::filesystem::path const& wanted)
{
    std::error_code ignored;
    auto name = wanted;
    for (int i = 1; std::filesystem::exists(name, ignored); ++i)
    {
        name = wanted;
        name.replace_extension("." + std::to_string(i));
        name += wanted.extension();
    }
    return name;
}

bool Base::open(std::filesystem::path const& file, int flags)
{
    close();
    if (sqlite3_open_v2(utf8(file).c_str(), &m_base, flags, nullptr) != SQLITE_OK)
        return false;
    sqlite3_busy_timeout(m_base, 5000);
    return true;
}

void Base::close()
{
    sqlite3_close(m_base);
    m_base = nullptr;
}

bool Base::run(std::string const& sql, std::initializer_list<std::string_view> values, Row const& row)
{
    sqlite3_stmt* made = nullptr;
    if (sqlite3_prepare_v2(m_base, sql.c_str(), -1, &made, nullptr) != SQLITE_OK)
        return false;
    std::unique_ptr<sqlite3_stmt, int (*)(sqlite3_stmt*)> const statement{made, sqlite3_finalize};
    int index = 0;
    for (auto const value : values)
        if (sqlite3_bind_text(made, ++index, value.data() != nullptr ? value.data() : "", static_cast<int>(value.size()), SQLITE_STATIC) != SQLITE_OK)
            return false;
    int result = SQLITE_ROW;
    while ((result = sqlite3_step(made)) == SQLITE_ROW)
        if (row)
            row(made);
    return result == SQLITE_DONE;
}

std::optional<std::string> Base::text(std::string const& sql, std::initializer_list<std::string_view> values)
{
    std::optional<std::string> found;
    if (!run(sql, values, [&](sqlite3_stmt* row) { found = text_of(row, 0); }))
        return std::nullopt;
    return found;
}

std::string text_of(sqlite3_stmt* row, int column)
{
    auto const* const text = reinterpret_cast<char const*>(sqlite3_column_text(row, column));
    return text != nullptr ? std::string(text, static_cast<std::size_t>(sqlite3_column_bytes(row, column))) : std::string{};
}

} // namespace cm::content
