// SPDX-License-Identifier: MIT
// A program's settings: a `setting` table in its own database, and a default compiled into the program for each
// one, so an empty table works (no configuration file).
//
// The table comes in two shapes (SettingsTable), chosen at load() and kept by the object, so that the code that only
// holds a Settings& (lib/admin) writes to the right one:
//     setting(setting_key, value, updated_at)      (`key` is a reserved word of MySQL)
//
//     auto settings = Settings::load(db, all_settings); // checks every stored value
//     auto const port = settings->integer(login_port);
#pragma once

#include <cm/bytes/Expected.h>
#include <cm/store/Database.h>
#include <cm/store/Error.h>

#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace cm::store
{

enum class SettingType : std::uint8_t
{
    integer,
    boolean,
    text,
};

struct SettingDef
{
    std::string_view key; // lower case, dotted: "login.port"
    SettingType type = SettingType::text;
    std::string_view default_value; // as stored: "3724", "true", "0.0.0.0"
    std::string_view description;   // one line, for `setting list`
    std::int64_t min = std::numeric_limits<std::int64_t>::min(); // integers: inclusive range
    std::int64_t max = std::numeric_limits<std::int64_t>::max();
    // text: the allowed values; empty = any text. (Explicit {}: GCC wants every member initialised.)
    std::span<const std::string_view> choices{}; // NOLINT(readability-redundant-member-init)
};

[[nodiscard]] std::string_view to_string(SettingType type) noexcept;

// The table, for both engines.
inline constexpr std::string_view setting_table_sql = R"sql(CREATE TABLE setting (
    setting_key VARCHAR(128) NOT NULL,
    value       TEXT         NOT NULL,
    updated_at  BIGINT       NOT NULL,
    PRIMARY KEY (setting_key)
))sql";

// Checks a value against its definition; returns it as it is stored (booleans accept true/false, 1/0, yes/no,
// on/off, in any case, and are stored as "true" / "false"). ErrorKind::invalid_setting otherwise.
[[nodiscard]] cm::expected<std::string, Error> normalise_setting(SettingDef const& def, std::string_view value);

class Settings
{
public:
    struct Entry
    {
        SettingDef const* def = nullptr;
        std::string value; // stored or default
        bool is_default = true;
        std::optional<std::int64_t> updated_at; // when it was set; nothing for a default
    };

    // Reads the table and checks it: a stored value that does not fit its definition is an error (the program
    // should not start on a setting it cannot honour). Rows of unknown keys (a setting removed, or written by a
    // newer binary) are kept and listed by unknown_keys(). The definitions must outlive the Settings.
    [[nodiscard]] static cm::expected<Settings, Error> load(
        Database& db, std::span<const SettingDef> defs);

    // Typed access. `def` is one of the definitions given to load(); a definition of another type, or one that was
    // not given, yields its own default (a programming error, caught by the program's tests).
    [[nodiscard]] std::int64_t integer(SettingDef const& def) const;
    [[nodiscard]] bool boolean(SettingDef const& def) const;
    [[nodiscard]] std::string text(SettingDef const& def) const;

    [[nodiscard]] SettingDef const* find(std::string_view key) const noexcept;
    // Every setting, in the order of the definitions.
    [[nodiscard]] std::vector<Entry> entries() const;
    [[nodiscard]] std::vector<std::string> const& unknown_keys() const noexcept { return m_unknown; }

    // A change of one setting in two steps, for a program whose database is on another thread (AsyncDatabase): write() there
    // (it reads nothing that apply() changes), then apply() where the Settings live. The value is checked by write().
    struct Change
    {
        std::string key;
        std::optional<std::string> value; // nothing: back to the default
        std::int64_t at = 0;
    };
    [[nodiscard]] cm::expected<Change, Error> write(
        Database& db, std::string_view key, std::optional<std::string_view> value, std::int64_t now) const;
    void apply(Change change);

    // Checks and stores a value (and updates this object).
    cm::expected<void, Error> set(Database& db, std::string_view key, std::string_view value, std::int64_t now);
    // Back to the default: deletes the row.
    cm::expected<void, Error> reset(Database& db, std::string_view key);

private:
    struct Stored
    {
        std::string value;
        std::int64_t updated_at = 0;
    };

    explicit Settings(std::span<const SettingDef> defs) noexcept : m_defs(defs) {}
    [[nodiscard]] std::string_view value_of(SettingDef const& def) const noexcept;

    std::span<const SettingDef> m_defs;
    std::map<std::string, Stored, std::less<>> m_stored;
    std::vector<std::string> m_unknown;
};

} // namespace cm::store
