// SPDX-License-Identifier: MIT
// A file of SQLite, and SHA-256.
#pragma once

#include <cm/bytes/Expected.h>

#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <sqlite3.h>

namespace cm::content
{

class Sha256
{
public:
    Sha256();
    ~Sha256();
    Sha256(Sha256 const&) = delete;
    Sha256& operator=(Sha256 const&) = delete;

    void add(std::string_view bytes);
    [[nodiscard]] std::string hex(); // once

private:
    void* m_context; // EVP_MD_CTX
};

[[nodiscard]] std::string sha256_of(std::string_view bytes);
[[nodiscard]] cm::expected<std::string, std::string> sha256_of_file(std::filesystem::path const& file);

// The path for people, and for SQLite.
[[nodiscard]] std::string utf8(std::filesystem::path const& path);

// Renames. On Windows, a file that was just written may be held by an antivirus for a moment: it is tried for some seconds.
[[nodiscard]] cm::expected<void, std::string> move_file(std::filesystem::path const& from, std::filesystem::path const& to);
// This name, or the first of name.1.db, name.2.db... that nothing has.
[[nodiscard]] std::filesystem::path free_name(std::filesystem::path const& wanted);

class Base
{
public:
    using Row = std::function<void(sqlite3_stmt*)>;

    Base() = default;
    Base(Base const&) = delete;
    Base& operator=(Base const&) = delete;
    // A transaction that is not committed is cancelled.
    ~Base() { close(); }

    [[nodiscard]] bool open(std::filesystem::path const& file, int flags);
    void close();
    [[nodiscard]] bool execute(char const* sql) { return sqlite3_exec(m_base, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }
    // One statement, its values as texts.
    [[nodiscard]] bool run(std::string const& sql, std::initializer_list<std::string_view> values = {}, Row const& row = {});
    [[nodiscard]] std::optional<std::string> text(std::string const& sql, std::initializer_list<std::string_view> values = {});

    [[nodiscard]] sqlite3* get() const noexcept { return m_base; }
    [[nodiscard]] std::string error() const { return m_base != nullptr ? sqlite3_errmsg(m_base) : "out of memory"; }

private:
    sqlite3* m_base = nullptr;
};

[[nodiscard]] std::string text_of(sqlite3_stmt* row, int column);

} // namespace cm::content
