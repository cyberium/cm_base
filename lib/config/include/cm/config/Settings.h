// SPDX-License-Identifier: MIT
// The settings of a server, in a database of SQLite: server.db. A configuration file that is there, server.conf, is imported when the
// server starts: its settings replace those of the database, and it is renamed server.conf.old, then .old1, .old2...
//
// Before the database is changed by itself, it is copied: in server.before-<version>.db when an update of the program adds settings,
// in server.previous.db when a file replaces them.
//
//     cm::config::Settings settings;
//     if (auto const ready = settings.start({.file = "server.conf", .documentation = server_conf_dist}, ask_in_terminal(30s)); !ready)
//         return fail(ready.error());
//     auto const port = settings.find("Port");
//
// A file is made of lines `Name = value`, or `Name = "value"`; `#` begins a comment and `[` a title, both ignored. The case of
// a name does not count. The documentation is the file given as an example with the program (cm_embed_text() of CMake puts it
// inside): its values are those of a new server, and its comments explain them:
//
//     #    Port
//     #        Port on which the server listens
//     #        Default: 8085
//     Port = 8085
//
// Everything is kept in memory: find() does not read the disk. Any thread may call find() at any time; the other functions, one
// at a time. Nothing here writes a log: a program may read its settings before it has one.
#pragma once

#include <cm/bytes/Expected.h>

#include <chrono>
#include <filesystem>
#include <functional>
#include <iosfwd>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cm::config
{

struct Options
{
    // Looked for in the current folder, then in `beside`, then from the folder of the program.
    std::filesystem::path file;
    std::filesystem::path beside{};
    // Another database, in place of the file and of its own: to try something, for example. Made when it is not there.
    std::filesystem::path database{};
    // The user named this file: when neither it nor its database is there, it is an error, and nothing is made.
    bool asked = false;
    // The variable <environment><name>, with _ for the dots, is used in place of a value. It is never written in the database.
    std::string environment{};
    // The text of the example. Without one, only the file is used: no database is read or made.
    std::string_view documentation{};
    // The setting that gives the version of the file, which its user must update by hand. The database keeps it, to know which
    // names and which meanings its settings have; but find() gives that of the documentation then: nobody has anything to do.
    std::string version_name{};
    // What show() writes in place of a value: for passwords. Without it, the value.
    std::function<std::string(std::string const& name, std::string const& value)> shown{};
};

enum class Origin : unsigned char
{
    file,
    database,
    new_database, // there was nothing: made with the values of the documentation
};

// Asks something to who started the program, and gives the number of the choice, from 0. Nothing when nobody answers: it is then as
// if the answer was `otherwise`, which is what is said to people.
using Ask = std::function<std::optional<std::size_t>(std::string const& question, std::vector<std::string> const& choices, std::size_t otherwise)>;
// In the terminal, for a program whose log and console are not started yet. Nobody answers after `limit`, nor when the program
// is a service or is given its input by another one.
[[nodiscard]] Ask ask_in_terminal(std::chrono::seconds limit);

class Settings
{
public:
    Settings();
    ~Settings();
    Settings(Settings const&) = delete;
    Settings& operator=(Settings const&) = delete;

    // Only reads, a file first: nothing is renamed. The error is for people, whole.
    [[nodiscard]] cm::expected<void, std::string> open(Options options);
    // open(), for the start of a server: the file is imported and renamed. It asks what to do about settings of a later version, or a
    // database that cannot be used, and does it. When nobody answers, the settings are kept as they are; but a database that cannot
    // be used is replaced by the copy of before the update, when there is one.
    [[nodiscard]] cm::expected<void, std::string> start(Options options, Ask const& ask);
    // Again; a file that is there now is imported. After an error, the settings are those of before.
    [[nodiscard]] cm::expected<void, std::string> reload();

    // The value; nothing when it is not set.
    [[nodiscard]] std::optional<std::string> find(std::string_view name) const;
    [[nodiscard]] bool is_set(std::string_view name) const;

    [[nodiscard]] Origin origin() const noexcept { return m_origin; }
    // Whole paths, whether they exist or not.
    [[nodiscard]] std::filesystem::path const& file() const noexcept { return m_file; }
    [[nodiscard]] std::filesystem::path const& database() const noexcept { return m_database; } // empty without one
    // Why the file could not be imported: it is used then, and must be kept.
    [[nodiscard]] std::string const& copy_error() const noexcept { return m_copy_error; }
    // The settings that the last read added in the database: this program knows them, the one that wrote it did not.
    [[nodiscard]] std::vector<std::string> const& added() const noexcept { return m_added; }
    // The copy of the database that was made before it was changed for this program. Empty when it did not have to be.
    [[nodiscard]] std::filesystem::path const& saved() const noexcept { return m_saved; }
    // What was not understood in the file, or had to be changed. That does not stop a server: it has the default values instead.
    [[nodiscard]] std::vector<std::string> const& report() const noexcept { return m_report; }
    // Where the settings come from, what may be done with the file, and what is new: lines for the log.
    [[nodiscard]] std::string describe_origin() const;

    // `name = value`, a line for each setting that has `part` in its name; with its default value and its explanation when it is
    // the only one.
    [[nodiscard]] std::string list(std::string_view part) const;
    // Where the settings come from, then those that are not the documented ones.
    [[nodiscard]] std::string show() const;
    // Writes in the database what the next reload() gives. The value, or the error, is what to say to people.
    [[nodiscard]] cm::expected<std::string, std::string> change(std::string_view name, std::string_view value);
    // Puts back the copy made before an update, for a program that is older again: the latest that this program can use.
    [[nodiscard]] cm::expected<std::string, std::string> restore();
    // The values of the documentation, as for a new server.
    [[nodiscard]] cm::expected<std::string, std::string> reset();
    // Both keep the one that was used in server.previous.db, and work after an open() that failed because of it.

    // For a command line: each change `name=value`, then the list if it is asked for. False when a change was refused.
    bool run(std::span<std::string const> changes, std::string const* listed, std::ostream& out);

private:
    struct Values;

    [[nodiscard]] cm::expected<void, std::string> read();
    [[nodiscard]] cm::expected<void, std::string> make();
    void import_file();
    [[nodiscard]] bool file_is_used() const;
    [[nodiscard]] std::filesystem::path find_copy() const; // for restore(); empty when there is none

    Options m_options;
    std::filesystem::path m_file;
    std::filesystem::path m_database;
    std::string m_copy_error;
    std::string m_done; // by start(), for the log
    std::vector<std::string> m_added;
    std::filesystem::path m_saved;
    std::vector<std::string> m_report;
    bool m_later = false;           // the settings were those of a later program
    bool m_file_is_useless = false; // nothing could be read in it
    Origin m_origin = Origin::file;
    mutable std::mutex m_mutex; // for m_values only: held for the time to copy a pointer
    std::shared_ptr<Values const> m_values;
};

} // namespace cm::config
