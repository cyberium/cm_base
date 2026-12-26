// SPDX-License-Identifier: MIT
#include "Database.h"

#include <sqlite3.h>

#include <cstdint>
#include <initializer_list>
#include <memory>
#include <system_error>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace cm::config::database
{

namespace
{

constexpr int version = 1; // of the table, in PRAGMA user_version

class File
{
public:
    File() = default;
    File(File const&) = delete;
    File& operator=(File const&) = delete;
    // A transaction that is not committed is cancelled.
    ~File() { sqlite3_close(m_base); }

    bool open(std::filesystem::path const& file, int flags)
    {
        auto const name = file.u8string();
        if (sqlite3_open_v2(reinterpret_cast<char const*>(name.c_str()), &m_base, flags, nullptr) != SQLITE_OK)
            return false;
        sqlite3_busy_timeout(m_base, 5000); // a command and the server may use it together
        return true;
    }

    bool execute(char const* sql) { return sqlite3_exec(m_base, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }

    // A value without data() is NULL.
    template <typename Row>
    bool run(char const* sql, std::initializer_list<std::string_view> values, Row&& row)
    {
        sqlite3_stmt* made = nullptr;
        if (sqlite3_prepare_v2(m_base, sql, -1, &made, nullptr) != SQLITE_OK)
            return false;
        std::unique_ptr<sqlite3_stmt, int (*)(sqlite3_stmt*)> const statement{made, sqlite3_finalize};
        int index = 0;
        for (auto const value : values)
            if (++index; value.data() != nullptr && sqlite3_bind_text(made, index, value.data(), static_cast<int>(value.size()), SQLITE_STATIC) != SQLITE_OK)
                return false;
        int result = SQLITE_ROW;
        while ((result = sqlite3_step(made)) == SQLITE_ROW)
            row(made);
        return result == SQLITE_DONE;
    }

    bool put(std::string_view name, std::string_view value)
    {
        return run("INSERT INTO setting (name, value) VALUES (?, ?) ON CONFLICT (name) DO UPDATE SET value = excluded.value",
            {name, value}, [](sqlite3_stmt*) {});
    }

    // Empty when the file can be used. One made by a later program is left as it is.
    std::string wrong_version()
    {
        int found = 0;
        if (!run("PRAGMA user_version", {}, [&](sqlite3_stmt* row) { found = sqlite3_column_int(row, 0); }))
            return error();
        return found <= version ? std::string{} : "it was made by a later version of this program";
    }

    [[nodiscard]] std::string error() const { return m_base != nullptr ? sqlite3_errmsg(m_base) : "out of memory"; }

private:
    sqlite3* m_base = nullptr;
};

std::string text_of(sqlite3_stmt* row, int column)
{
    auto const* const text = reinterpret_cast<char const*>(sqlite3_column_text(row, column));
    return text != nullptr ? std::string(text, static_cast<std::size_t>(sqlite3_column_bytes(row, column))) : std::string{};
}

} // namespace

cm::expected<std::vector<Entry>, std::string> read(std::filesystem::path const& file)
{
    File base;
    if (!base.open(file, SQLITE_OPEN_READONLY))
        return cm::unexpected(base.error());
    if (auto wrong = base.wrong_version(); !wrong.empty())
        return cm::unexpected(std::move(wrong));
    std::vector<Entry> entries;
    if (!base.run("SELECT name, value FROM setting ORDER BY rowid", {},
            [&](sqlite3_stmt* row) { entries.push_back({text_of(row, 0), text_of(row, 1), false, sqlite3_column_type(row, 1) != SQLITE_NULL}); }))
        return cm::unexpected(base.error());
    return entries;
}

cm::expected<void, std::string> write(std::filesystem::path const& file, std::vector<Entry> const& entries, std::filesystem::path const& saved)
{
    // Before the file is opened: on Linux, to read it another way would drop the locks of SQLite.
    std::error_code failure;
    if (std::filesystem::exists(file, failure) && !std::filesystem::copy_file(file, saved, std::filesystem::copy_options::overwrite_existing, failure))
        return cm::unexpected("no copy could be made in " + saved.string() + ": " + failure.message());
#ifndef _WIN32
    // The settings of a server have passwords. On Windows, the file has the rights of its folder.
    if (int const made = ::open(file.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600); made >= 0)
        ::close(made);
#endif
    File base;
    if (!base.open(file, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE))
        return cm::unexpected(base.error());
    if (auto wrong = base.wrong_version(); !wrong.empty())
        return cm::unexpected(std::move(wrong));
    if (!base.execute("BEGIN IMMEDIATE;"
                      "CREATE TABLE IF NOT EXISTS setting (name TEXT NOT NULL COLLATE NOCASE UNIQUE, value TEXT);"
                      "PRAGMA user_version = 1;"
                      "DELETE FROM setting"))
        return cm::unexpected(base.error());
    for (auto const& entry : entries)
        if (!base.put(entry.name, entry.set ? std::string_view{entry.value} : std::string_view{}))
            return cm::unexpected(base.error());
    if (!base.execute("COMMIT"))
        return cm::unexpected(base.error());
    return {};
}

cm::expected<void, std::string> replace(std::filesystem::path const& file, std::vector<Entry> const& entries, std::filesystem::path const& saved)
{
    // Made whole beside it first: a failure leaves the old one.
    auto next = file;
    next += ".new";
    std::error_code failure;
    std::filesystem::remove(next, failure);
    if (auto done = write(next, entries, {}); !done)
        return done;
    if (std::filesystem::exists(file, failure))
        std::filesystem::rename(file, saved, failure);
    if (!failure)
        std::filesystem::rename(next, file, failure);
    if (failure)
        return cm::unexpected(failure.message());
    return {};
}

cm::expected<void, std::string> set(std::filesystem::path const& file, std::string_view name, std::string_view value)
{
    File base;
    if (!base.open(file, SQLITE_OPEN_READWRITE))
        return cm::unexpected(base.error());
    if (auto wrong = base.wrong_version(); !wrong.empty())
        return cm::unexpected(std::move(wrong));
    if (!base.put(name, value.empty() ? std::string_view{""} : value))
        return cm::unexpected(base.error());
    return {};
}

bool was_asked(std::filesystem::path const& file, std::string_view question)
{
    File base;
    bool found = false;
    return base.open(file, SQLITE_OPEN_READONLY) &&
           base.run("SELECT 1 FROM asked WHERE question = ?", {question}, [&](sqlite3_stmt*) { found = true; }) && found;
}

void set_asked(std::filesystem::path const& file, std::string_view question)
{
    // Not written, it is only asked another time.
    if (File base; base.open(file, SQLITE_OPEN_READWRITE) && base.wrong_version().empty() &&
                   base.execute("CREATE TABLE IF NOT EXISTS asked (question TEXT NOT NULL PRIMARY KEY)"))
        static_cast<void>(base.run("INSERT OR IGNORE INTO asked (question) VALUES (?)", {question}, [](sqlite3_stmt*) {}));
}

} // namespace cm::config::database
